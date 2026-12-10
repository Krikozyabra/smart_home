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
constexpr Option voice_options[] = {
    {"oww-model", "SMART_HOME_OWW_MODEL"},
    {"oww-melspec", "SMART_HOME_OWW_MELSPEC"},
    {"oww-embedding", "SMART_HOME_OWW_EMBEDDING"},
    {"stt-model", "SMART_HOME_STT_MODEL"},
    {"stt-tokens", "SMART_HOME_STT_TOKENS"},
    {"nlu-fast-model", "SMART_HOME_NLU_FAST_MODEL"},
    {"nlu-vocab", "SMART_HOME_NLU_VOCAB"},
    {"nlu-intents", "SMART_HOME_NLU_INTENTS"},
    {"nlu-llm-model", "SMART_HOME_NLU_LLM_MODEL"},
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

VoiceSettings voiceSettings(const Options &options) {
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
    set("tts-model", config.tts.model_path);
    set("tts-tokens", config.tts.tokens_path);
    set("tts-speaker", config.tts.speaker);
    set("capture-device", config.capture.device_name);
    set("playback-device", config.playback.device_name);
    if (const auto it = options.find("voice-wake-threshold");
        it != options.end())
        config.pipeline.wake_threshold =
            number<float>(it->second, "voice-wake-threshold");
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
    Options runtime, voice;
    readEnvironment(runtime, runtime_options, false);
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
        if (!runtime_flag && !known(voice_options, key) &&
            key != "voice-config") {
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
        (runtime_flag ? runtime : voice)[std::string(key)] =
            equal == argument.npos ? argv[++i] : argument.substr(equal + 1);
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
    if (!voice.empty()) {
        const auto path = voice.find("voice-config");
        if (path != voice.end() && path->second.empty())
            throw std::invalid_argument("--voice-config requires a file path.");
#ifdef SMART_HOME_HAS_VOICE
        if (path != voice.end()) {
            // merge only fills keys absent from CLI and environment.
            voice.merge(readVoiceFile(path->second));
        }
        config.voice = voiceSettings(voice);
#else
        throw std::invalid_argument(
            "Voice settings require SMART_HOME_BUILD_VOICE=ON.");
#endif
    }
    return config;
}
} // namespace smart_home::runtime
