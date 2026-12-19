#include "RuntimeConfig.h"

#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

namespace smart_home::runtime {
namespace {
struct Option {
    std::string_view key;
    const char *environment;
};

constexpr Option runtime_options[] = {
    {"runtime-state-dir", "SMART_HOME_RUNTIME_STATE_DIR"},
    {"runtime-ram-dir", "SMART_HOME_RUNTIME_RAM_DIR"},
    {"runtime-snapshot-capacity", "SMART_HOME_RUNTIME_SNAPSHOT_CAPACITY"}};
constexpr Option zigbee_options[] = {
    {"zigbee-enabled", "SMART_HOME_ZIGBEE_ENABLED"},
    {"zigbee-base-topic", "SMART_HOME_ZIGBEE_BASE_TOPIC"},
    {"zigbee-messages-per-tick", "SMART_HOME_ZIGBEE_MESSAGES_PER_TICK"},
    {"zigbee-max-catalog-bytes", "SMART_HOME_ZIGBEE_MAX_CATALOG_BYTES"},
    {"zigbee-max-state-bytes", "SMART_HOME_ZIGBEE_MAX_STATE_BYTES"},
    {"zigbee-max-json-depth", "SMART_HOME_ZIGBEE_MAX_JSON_DEPTH"},
    {"mqtt-host", "SMART_HOME_MQTT_HOST"},
    {"mqtt-port", "SMART_HOME_MQTT_PORT"},
    {"mqtt-client-id", "SMART_HOME_MQTT_CLIENT_ID"},
    {"mqtt-ca-file", "SMART_HOME_MQTT_CA_FILE"},
    {"mqtt-cert-file", "SMART_HOME_MQTT_CERT_FILE"},
    {"mqtt-key-file", "SMART_HOME_MQTT_KEY_FILE"},
    {"mqtt-timeout-ms", "SMART_HOME_MQTT_TIMEOUT_MS"},
    {"mqtt-queue-count", "SMART_HOME_MQTT_QUEUE_COUNT"},
    {"mqtt-queue-bytes", "SMART_HOME_MQTT_QUEUE_BYTES"}};
constexpr Option voice_options[] = {
    {"actions-config", "SMART_HOME_ACTIONS_CONFIG"},
    {"oww-model", "SMART_HOME_OWW_MODEL"},
    {"oww-melspec", "SMART_HOME_OWW_MELSPEC"},
    {"oww-embedding", "SMART_HOME_OWW_EMBEDDING"},
    {"stt-model", "SMART_HOME_STT_MODEL"},
    {"stt-tokens", "SMART_HOME_STT_TOKENS"},
    {"nlu-fast-model", "SMART_HOME_NLU_FAST_MODEL"},
    {"nlu-vocab", "SMART_HOME_NLU_VOCAB"},
    {"nlu-intents", "SMART_HOME_NLU_INTENTS"},
    {"nlu-llm-model", "SMART_HOME_NLU_LLM_MODEL"},
    {"nlu-synonym-threshold", "SMART_HOME_NLU_SYNONYM_THRESHOLD"},
    {"nlu-command-pool-save-every", "SMART_HOME_NLU_COMMAND_POOL_SAVE_EVERY"},
    {"tts-model", "SMART_HOME_TTS_MODEL"},
    {"tts-tokens", "SMART_HOME_TTS_TOKENS"},
    {"tts-speaker", "SMART_HOME_TTS_SPEAKER"},
    {"capture-device", "SMART_HOME_VOICE_CAPTURE_DEVICE"},
    {"playback-device", "SMART_HOME_VOICE_PLAYBACK_DEVICE"},
    {"voice-wake-threshold", "SMART_HOME_VOICE_WAKE_THRESHOLD"}};

using Options = std::map<std::string, std::string, std::less<>>;

template <std::size_t N>
bool known(const Option (&options)[N], std::string_view key) {
    return std::any_of(std::begin(options), std::end(options),
                       [&](const Option &option) { return option.key == key; });
}

template <std::size_t N>
void readEnvironment(Options &values, const Option (&options)[N],
                     bool ignore_empty) {
    for (const auto &option : options)
        if (const auto *value = std::getenv(option.environment);
            value && (!ignore_empty || *value))
            values.emplace(option.key, value);
}

template <typename T> T number(const std::string &value, const char *key) {
    T result{};
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, result);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::invalid_argument(std::string("Invalid number for ") + key);
    return result;
}

std::optional<ZigbeeSettings>
zigbeeSettings(const Options &options,
               const std::vector<std::string> &bindings) {
    const auto enabled = options.find("zigbee-enabled");
    if (enabled == options.end() || enabled->second == "0")
        return std::nullopt;
    if (enabled->second != "1")
        throw std::invalid_argument("Expected 0 or 1 for zigbee-enabled.");
    ZigbeeSettings config;
    auto &bridge = config.bridge;
    auto &mqtt = config.mqtt;
    const auto set = [&](const char *key, auto &field) {
        if (const auto it = options.find(key); it != options.end()) {
            using T = std::decay_t<decltype(field)>;
            if constexpr (std::is_same_v<T, std::string>)
                field = it->second;
            else
                field = number<T>(it->second, key);
        }
    };
    set("zigbee-base-topic", bridge.base_topic);
    set("zigbee-messages-per-tick", bridge.messages_per_tick);
    set("zigbee-max-catalog-bytes", bridge.max_catalog_bytes);
    set("zigbee-max-state-bytes", bridge.max_state_bytes);
    set("zigbee-max-json-depth", bridge.max_json_depth);
    for (const auto &binding : bindings) {
        const auto equal = binding.rfind('=');
        if (equal == binding.npos ||
            !bridge.legacy_bindings
                 .emplace(binding.substr(0, equal), binding.substr(equal + 1))
                 .second)
            throw std::invalid_argument("Invalid or duplicate Zigbee binding.");
    }
    set("mqtt-host", mqtt.host);
    set("mqtt-port", mqtt.port);
    set("mqtt-client-id", mqtt.clientId);
    set("mqtt-queue-count", mqtt.receiveQueueCapacity);
    set("mqtt-queue-bytes", mqtt.receiveQueueBytes);
    if (const auto timeout = options.find("mqtt-timeout-ms");
        timeout != options.end())
        mqtt.connectTimeout = std::chrono::milliseconds(
            number<int>(timeout->second, "mqtt-timeout-ms"));
    if (const auto *name = std::getenv("SMART_HOME_MQTT_USERNAME"))
        mqtt.username = name;
    if (const auto *password = std::getenv("SMART_HOME_MQTT_PASSWORD"))
        mqtt.password = password;
    if (options.count("mqtt-ca-file") || options.count("mqtt-cert-file") ||
        options.count("mqtt-key-file")) {
        auto &tls = mqtt.tls.emplace();
        set("mqtt-ca-file", tls.caFile);
        set("mqtt-cert-file", tls.clientCertFile);
        set("mqtt-key-file", tls.clientKeyFile);
    }
    mqtt.validate();
    validateConfig(bridge, mqtt);
    return config;
}

#ifdef SMART_HOME_HAS_VOICE
std::string_view trimmed(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == text.npos)
        return {};
    return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

bool validUtf8(std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i++]);
        if (!lead)
            return false;
        if (lead < 0x80)
            continue;
        if (lead < 0xc2 || lead > 0xf4)
            return false;
        const unsigned count = lead < 0xe0 ? 1 : (lead < 0xf0 ? 2 : 3);
        if (text.size() - i < count)
            return false;
        const auto next = static_cast<unsigned char>(text[i]);
        if ((lead == 0xe0 && next < 0xa0) || (lead == 0xed && next >= 0xa0) ||
            (lead == 0xf0 && next < 0x90) || (lead == 0xf4 && next >= 0x90))
            return false;
        for (unsigned n = 0; n < count; ++n)
            if ((static_cast<unsigned char>(text[i++]) & 0xc0) != 0x80)
                return false;
    }
    return true;
}

Options readVoiceFile(const std::string &path) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
        throw std::invalid_argument("Expected a voice configuration file: " +
                                    path);
    std::ifstream file(path);
    if (!file)
        throw std::invalid_argument("Cannot open voice configuration: " + path);
    Options values;
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(file, line)) {
        ++line_number;
        if (!validUtf8(line))
            throw std::invalid_argument(
                "Invalid UTF-8 in voice configuration at line " +
                std::to_string(line_number));
        std::string_view content(line);
        if (line_number == 1 && content.substr(0, 3) == "\xef\xbb\xbf")
            content.remove_prefix(3);
        content = trimmed(content.substr(0, content.find('#')));
        if (content.empty())
            continue;
        const auto equal = content.find('=');
        const auto key = trimmed(content.substr(0, equal));
        if (equal == content.npos || !known(voice_options, key))
            throw std::invalid_argument(
                "Invalid voice configuration key at line " +
                std::to_string(line_number));
        values[std::string(key)] = trimmed(content.substr(equal + 1));
    }
    if (!file.eof() || file.bad())
        throw std::invalid_argument("Cannot read voice configuration: " + path);
    return values;
}

VoiceSettings voiceSettings(const Options &options,
                            const std::filesystem::path &state_dir) {
    VoiceSettings config;
    const auto set = [&](const char *key, std::string &field) {
        if (const auto it = options.find(key); it != options.end())
            field = it->second;
    };
    set("oww-model", config.oww.model_path);
    set("oww-melspec", config.oww.melspec_model_path);
    set("oww-embedding", config.oww.embedding_model_path);
    set("stt-model", config.stt.model_path);
    set("stt-tokens", config.stt.tokens_path);
    set("nlu-fast-model", config.nlu.fast_model_path);
    set("nlu-vocab", config.nlu.fast_vocab_path);
    set("nlu-intents", config.nlu.fast_intents_path);
    set("nlu-llm-model", config.nlu.llm_model_path);
    config.nlu.command_pool_path = state_dir / "nlu-pool.bin";
    if (const auto it = options.find("nlu-synonym-threshold");
        it != options.end())
        config.nlu.synonym_threshold =
            number<float>(it->second, "nlu-synonym-threshold");
    if (const auto it = options.find("nlu-command-pool-save-every");
        it != options.end())
        config.nlu.command_pool_save_every =
            number<std::size_t>(it->second, "nlu-command-pool-save-every");
    set("tts-model", config.tts.model_path);
    set("tts-tokens", config.tts.tokens_path);
    set("tts-speaker", config.tts.speaker);
    set("capture-device", config.capture.device_name);
    set("playback-device", config.playback.device_name);
    if (const auto it = options.find("voice-wake-threshold");
        it != options.end())
        config.pipeline.wake_threshold =
            number<float>(it->second, "voice-wake-threshold");
    std::optional<std::string> actions_path;
    if (const auto it = options.find("actions-config"); it != options.end())
        actions_path = it->second;
    config.actions = loadActions(actions_path, config.nlu);
    audio::validateConfig(config.capture);
    audio::validatePlaybackConfig(config.playback);
    const auto directory =
        std::filesystem::path(config.oww.model_path).parent_path();
    if (config.oww.melspec_model_path.empty())
        config.oww.melspec_model_path =
            (directory / "melspectrogram.onnx").string();
    if (config.oww.embedding_model_path.empty())
        config.oww.embedding_model_path =
            (directory / "embedding_model.onnx").string();
    oww::validateConfig(config.oww);
    for (const auto *path :
         {&config.oww.model_path, &config.oww.melspec_model_path,
          &config.oww.embedding_model_path})
        if (std::ifstream(*path, std::ios::binary).peek() ==
            std::char_traits<char>::eof())
            throw std::invalid_argument(
                "OWW model must be readable and nonempty: " + *path);
    stt::validateConfig(config.stt);
    nlu::validateConfig(config.nlu);
    tts::validateConfig(config.tts);
    voice::validateConfig(config.pipeline);
    return config;
}
#endif
} // namespace

RuntimeConfig parseRuntimeConfig(int argc, const char *const argv[],
                                 std::vector<const char *> &logging_arguments) {
    Options runtime, voice, zigbee;
    std::vector<std::string> bindings;
    readEnvironment(runtime, runtime_options, false);
    readEnvironment(zigbee, zigbee_options, false);
    readEnvironment(voice, voice_options, true);
    if (const auto *path = std::getenv("SMART_HOME_VOICE_CONFIG");
        path && *path)
        voice.emplace("voice-config", path);
    for (auto env = environ; env && *env; ++env)
        if (std::string_view(*env).rfind("SMART_HOME_ONTOLOGY_", 0) == 0)
            throw std::invalid_argument(
                "Standalone ontology settings conflict with runtime.");

    if (argc < 0 || (argc > 0 && !argv))
        throw std::invalid_argument("Invalid runtime argument list.");
    for (int i = 1; i < argc; ++i)
        if (!argv[i])
            throw std::invalid_argument("Missing runtime argument.");
    logging_arguments = {argc > 0 && argv[0] ? argv[0] : "smart_home"};
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument(argv[i]);
        const auto equal = argument.find('=');
        const auto flag = argument.substr(0, equal);
        if (flag.rfind("--ontology-", 0) == 0)
            throw std::invalid_argument(
                "Standalone ontology settings conflict with runtime.");
        if (flag.rfind("--", 0) != 0) {
            logging_arguments.push_back(argv[i]);
            continue;
        }
        const auto key = flag.substr(2);
        const bool runtime_flag = known(runtime_options, key);
        const bool zigbee_flag =
            known(zigbee_options, key) || key == "zigbee-binding";
        if (!runtime_flag && !zigbee_flag && !known(voice_options, key) &&
            key != "voice-config") {
            if (key.rfind("zigbee-", 0) == 0 || key.rfind("mqtt-", 0) == 0)
                throw std::invalid_argument("Unknown Zigbee or MQTT option.");
            if (key.rfind("runtime-", 0) == 0)
                throw std::invalid_argument("Unknown runtime option: " +
                                            std::string(flag));
            logging_arguments.push_back(argv[i]);
            continue;
        }
        if (equal == argument.npos &&
            (i + 1 == argc ||
             std::string_view(argv[i + 1]).rfind("--", 0) == 0))
            throw std::invalid_argument("Missing value for " +
                                        std::string(flag));
        const auto value =
            equal == argument.npos ? argv[++i] : argument.substr(equal + 1);
        if (key == "zigbee-binding")
            bindings.emplace_back(value);
        else
            (runtime_flag  ? runtime
             : zigbee_flag ? zigbee
                           : voice)[std::string(key)] = value;
    }

    RuntimeConfig config;
    if (runtime.count("runtime-state-dir"))
        config.persistence.state_dir = runtime.at("runtime-state-dir");
    if (runtime.count("runtime-ram-dir"))
        config.persistence.ram_dir = runtime.at("runtime-ram-dir");
    if (runtime.count("runtime-snapshot-capacity"))
        config.persistence.capacity =
            number<std::size_t>(runtime.at("runtime-snapshot-capacity"),
                                "runtime-snapshot-capacity");
    persistence::validateConfig(config.persistence);
    config.zigbee = zigbeeSettings(zigbee, bindings);
    if (!voice.empty()) {
        const auto path = voice.find("voice-config");
        if (path != voice.end() && path->second.empty())
            throw std::invalid_argument("--voice-config requires a file path.");
#ifdef SMART_HOME_HAS_VOICE
        if (path != voice.end()) {
            // merge only fills keys absent from CLI and environment.
            voice.merge(readVoiceFile(path->second));
        }
        config.voice = voiceSettings(voice, config.persistence.state_dir);
#else
        throw std::invalid_argument(
            "Voice settings require SMART_HOME_BUILD_VOICE=ON.");
#endif
    }
    return config;
}
} // namespace smart_home::runtime
