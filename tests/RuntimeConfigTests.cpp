#include "RuntimeConfig.h"
#include "TestUtil.h"
#include "platform/TemporaryDirectory.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <unistd.h>

namespace {
using namespace smart_home;
using namespace smart_home::runtime;

RuntimeConfig parse(const std::vector<std::string> &options) {
    std::vector<const char *> argv{"smart_home"};
    for (const auto &value : options)
        argv.push_back(value.c_str());
    std::vector<const char *> logging;
    return parseRuntimeConfig(static_cast<int>(argv.size()), argv.data(),
                              logging);
}

void configuration() {
    // Only mutate the environment of this test process.
    std::vector<std::string> clean;
    for (auto env = environ; *env; ++env) {
        const std::string_view entry(*env);
        if (entry.rfind("SMART_HOME_", 0) == 0)
            clean.emplace_back(entry.substr(0, entry.find('=')));
    }
    for (const auto &key : clean)
        unsetenv(key.c_str());
    std::vector<const char *> logging;
    parseRuntimeConfig(0, nullptr, logging);
    require(logging.size() == 1 &&
                std::string_view(logging.front()) == "smart_home",
            "empty argv must supply a usable logging program name");
    expectException<std::invalid_argument>(
        [&] { parseRuntimeConfig(2, nullptr, logging); });
    setenv("SMART_HOME_VOICE_CONFIG", "", 1);
    setenv("SMART_HOME_OWW_MODEL", "", 1);
    setenv("SMART_HOME_TTS_SPEAKER", "", 1);
    const auto defaults = parse({});
    require(defaults.persistence.capacity == 4, "wrong default capacity");
    expectException<std::invalid_argument>([] { parse({"--voice-config="}); });
    setenv("SMART_HOME_RUNTIME_STATE_DIR", "", 1);
    expectException<std::invalid_argument>([] { parse({}); });
    unsetenv("SMART_HOME_RUNTIME_STATE_DIR");
    setenv("SMART_HOME_RUNTIME_SNAPSHOT_CAPACITY", "bad", 1);
    require(parse({"--runtime-snapshot-capacity=2"}).persistence.capacity == 2,
            "CLI did not override the lower-priority environment");
    unsetenv("SMART_HOME_RUNTIME_SNAPSHOT_CAPACITY");
    expectException<std::invalid_argument>([] { parse({"--oww-model"}); });
    expectException<std::invalid_argument>(
        [] { parse({"--capture-device=default"}); });
#ifdef SMART_HOME_HAS_VOICE
    require(!defaults.voice, "console defaults activated voice");
    platform::TemporaryDirectory dir(std::filesystem::temp_directory_path(),
                                     "runtime-config-");
    const auto file = (dir.path() / "voice.conf").string();
    const auto model = (dir.path() / "model").string();
    std::ofstream(model) << "placeholder"; // Parsing checks paths without
                                           // loading a model or opening PCM.
    std::ofstream config(file);
    config << "# голосовой тракт\n\n";
    for (const char *key :
         {"oww-model", "oww-melspec", "oww-embedding", "stt-model",
          "stt-tokens", "nlu-fast-model", "nlu-vocab", "nlu-intents",
          "nlu-llm-model", "tts-model"})
        config << key << " = " << model << '\n';
    config << "tts-speaker = baya # из "
              "файла\ncapture-device=from-file\nvoice-wake-threshold=invalid\n";
    config.close();
    setenv("SMART_HOME_VOICE_CONFIG", "/missing/overridden/config", 1);
    setenv("SMART_HOME_VOICE_CAPTURE_DEVICE", "from-environment", 1);
    setenv("SMART_HOME_VOICE_WAKE_THRESHOLD", "0.6", 1);
    const auto settings =
        parse({"--voice-config", file, "--voice-wake-threshold=0.75"})
            .voice.value();
    require(settings.capture.device_name == "from-environment" &&
                settings.playback.device_name == "default" &&
                settings.pipeline.wake_threshold == 0.75f &&
                settings.tts.speaker == "baya" &&
                settings.tts.tokens_path.empty(),
            "voice configuration precedence or defaults changed");
    setenv("SMART_HOME_VOICE_CONFIG", file.c_str(), 1);
    require(parse({}).voice->pipeline.wake_threshold == 0.6f,
            "environment configuration file ignored");
    expectException<std::invalid_argument>(
        [] { parse({"--voice-wake-threshold=0.5x"}); });
    expectException<std::invalid_argument>(
        [] { parse({"--voice-wake-threshold=nan"}); });
    for (const char *flag :
         {"--oww-model", "--stt-tokens", "--nlu-vocab", "--tts-model"})
        expectException<std::invalid_argument>(
            [&] { parse({flag, "/missing/model"}); });
    const auto valid_size = std::filesystem::file_size(file);
    std::ofstream(file, std::ios::app) << "typo=yes\n";
    expectException<std::invalid_argument>([] { parse({}); });
    std::filesystem::resize_file(file, valid_size);
    std::ofstream(file, std::ios::app) << "# \xff\n";
    expectException<std::invalid_argument>([] { parse({}); });
#else
    setenv("SMART_HOME_TTS_SPEAKER", "xenia", 1);
    expectException<std::invalid_argument>([] { parse({}); });
#endif
}
} // namespace

int main() {
    try {
        configuration();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
