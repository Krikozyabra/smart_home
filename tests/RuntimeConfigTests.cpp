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
    require(!defaults.zigbee && !parse({"--mqtt-host=localhost"}).zigbee,
            "MQTT must be explicitly enabled");
    for (const auto *argument :
         {"--zigbee-enabled=on", "--mqtt-port=65536",
          "--zigbee-base-topic=a//b", "--mqtt-queue-count=0",
          "--mqtt-queue-bytes=1000", "--mqtt-timeout-ms=0",
          "--zigbee-max-json-depth=33", "--zigbee-messages-per-tick=0",
          "--zigbee-binding=missing", "--mqtt-key-file=invalid",
          "--mqtt-password=secret"})
        expectException<std::invalid_argument>([&] {
            parse({"--zigbee-enabled=1", "--mqtt-host=test", argument});
        });
    expectException<std::invalid_argument>(
        [] { parse({"--zigbee-enabled=1"}); });
    setenv("SMART_HOME_ZIGBEE_ENABLED", "1", 1);
    setenv("SMART_HOME_MQTT_HOST", "local", 1);
    setenv("SMART_HOME_MQTT_PORT", "invalid", 1);
    setenv("SMART_HOME_MQTT_USERNAME", "user", 1);
    setenv("SMART_HOME_MQTT_PASSWORD", "password", 1);
    require(!parse({"--zigbee-enabled=0"}).zigbee, "explicit opt-out ignored");
    const auto zigbee =
        parse({"--mqtt-port", "1884", "--zigbee-base-topic=home/bridge",
               "--zigbee-binding=old/lamp=0x0000000000000001",
               "--zigbee-binding=relay=0x0000000000000002/ep/l2"})
            .zigbee.value();
    require(zigbee.mqtt.port == 1884 && zigbee.mqtt.host == "local" &&
                zigbee.mqtt.username == "user" &&
                zigbee.mqtt.password == "password" &&
                zigbee.bridge.base_topic == "home/bridge" &&
                zigbee.bridge.legacy_bindings.at("relay") ==
                    "0x0000000000000002/ep/l2",
            "wrong MQTT configuration or legacy key");
    expectException<std::invalid_argument>([] {
        parse({"--mqtt-port=1883", "--zigbee-binding=old=0x0000000000000001",
               "--zigbee-binding=old=0x0000000000000002"});
    });
    for (const auto *key : {"SMART_HOME_ZIGBEE_ENABLED", "SMART_HOME_MQTT_HOST",
                            "SMART_HOME_MQTT_PORT", "SMART_HOME_MQTT_USERNAME",
                            "SMART_HOME_MQTT_PASSWORD"})
        unsetenv(key);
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
    config << "nlu-command-pool-save-every=3\nnlu-synonym-threshold=0.8\n";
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
    require(settings.nlu.command_pool_save_every == 3 &&
                settings.nlu.synonym_threshold == 0.8f &&
                settings.nlu.command_pool_path ==
                    defaults.persistence.state_dir / "nlu-pool.bin",
            "wrong command pool defaults or file settings");
    setenv("SMART_HOME_NLU_SYNONYM_THRESHOLD", "0.95", 1);
    setenv("SMART_HOME_NLU_COMMAND_POOL_SAVE_EVERY", "9", 1);
    const auto overrides =
        parse({"--runtime-state-dir=custom", "--nlu-command-pool-save-every=2"})
            .voice.value();
    require(overrides.nlu.command_pool_path == "custom/nlu-pool.bin" &&
                overrides.nlu.synonym_threshold == 0.95f &&
                overrides.nlu.command_pool_save_every == 2,
            "command pool CLI and environment precedence");
    for (const auto *arg :
         {"--nlu-command-pool-save-every=0", "--nlu-command-pool-save-every=-1",
          "--nlu-synonym-threshold=0.5", "--nlu-synonym-threshold=nan"})
        expectException<std::invalid_argument>([&] { parse({arg}); });
    unsetenv("SMART_HOME_NLU_SYNONYM_THRESHOLD");
    unsetenv("SMART_HOME_NLU_COMMAND_POOL_SAVE_EVERY");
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
    const auto &local = settings.nlu.service_actions;
    require(local.find("assistant.greeting") && local.find("clock.time") &&
                local.find("clock.date") && !local.find("weather.current"),
            "unexpected default service catalog");
    const auto actions = (dir.path() / "commands.json").string();
    std::ofstream(file, std::ios::app) << "actions-config=/missing/from-file\n";
    setenv("SMART_HOME_ACTIONS_CONFIG", "/missing/from-env", 1);
    std::ofstream(actions) << R"({
      "mqtt":{"host":"localhost","weather_topic":"weather/current","music_topic":"music/set"},
      "replies":[{"id":"my.name","phrases":["Кто ты"],"reply":"Нафаня."}],
      "scenarios":[{"id":"my.music","phrases":["Музыку"],
        "actions":[{"action":"service","id":"music.play","arguments":{"query":"джаз"}}]}]
    })";
    const auto custom = parse({"--actions-config", actions}).voice.value();
    require(custom.nlu.service_actions.find("weather.current") &&
                custom.nlu.service_actions.find("music.play") &&
                custom.nlu.service_actions.find("music.stop") &&
                custom.nlu.service_actions.find("my.music") &&
                custom.actions.scenarios.at("my.music").size() == 1 &&
                custom.actions.registry.catalog().find("my.name") &&
                !custom.actions.registry.catalog().find("my.music"),
            "actions config did not bind handlers and scenarios");
    setenv("SMART_HOME_ACTIONS_CONFIG", actions.c_str(), 1);
    require(parse({}).voice->actions.scenarios.size() == 1,
            "voice file overrode actions environment");
    std::ofstream(actions) << R"({
      "mqtt":{"host":"localhost","weather_topic":"weather/current","music_topic":"music/set"},
      "replies":[{"id":"my.name","phrases":["Кто ты"],"reply":"Борис."}],
      "scenarios":[{"id":"my.music","phrases":["Музыку"],
        "actions":[{"action":"service","id":"music.play","arguments":{"query":"рок"}}]}]
    })";
    const auto changed = parse({}).voice->nlu.service_command_revisions;
    const auto &before = custom.nlu.service_command_revisions;
    require(changed.at("my.music") != before.at("my.music") &&
                changed.at("my.name") != before.at("my.name") &&
                changed.at("music.play") == before.at("music.play"),
            "changed scenario or reply reused an old service identity");
    expectException<std::invalid_argument>(
        [] { parse({"--actions-config="}); });
    const auto invalid = [&](std::string_view value) {
        std::ofstream(actions, std::ios::binary) << value;
        expectException<std::invalid_argument>([] { parse({}); });
    };
    for (
        const auto *value :
        {"",
         "[]",
         "null",
         "{",
         "{}{}",
         "{\"bad\":1}",
         "{\"mqtt\":null}",
         R"({"mqtt":{"host":"test","weather_topic":"home/+"}})",
         R"({"replies":[],"repl\u0069es":[]})",
         R"({"mqtt":{"host":"test","music_topic":"a","music_topic":"b"}})",
         R"({"replies":[{"id":"name.id","phrases":["Имя"],"reply":"\uD834"}]})",
         R"({"replies":[{"id":"name.id","phrases":["Имя"],"reply":"\u00a0"}]})",
         R"({"scenarios\u0000unexpected":[]})",
         R"({"mqtt":{"host":"test","port":65536,"music_topic":"music"}})",
         R"({"mqtt":{"host":"test","password":"invalid"}})",
         R"({"replies":[{"id":"clock.time","phrases":["Час"],"reply":"Нет"}]})",
         R"({"replies":[{"id":"test.name","phrases":["Привет!"],"reply":"Да"}]})",
         R"({"replies":[{"id":"test.name","phrases":[1],"reply":"Да"}]})",
         R"({"scenarios":[{"id":"my.bad","phrases":["Тест"],"actions":[]}]})",
         R"({"scenarios":[{"id":"my.bad","phrases":["Тест"],"actions":[{"action":"save"}]}]})",
         R"({"scenarios":[{"id":"my.bad","phrases":["Тест"],"actions":[{"action":"service","id":"my.bad","arguments":{}}]}]})",
         R"({"scenarios":[{"id":"my.bad","phrases":["Тест"],"actions":[{"action":"service","id":"clock.time","arguments":{"bad":1}}]}]})"}) {
        invalid(value);
    }
    invalid(std::string(65535, ' ') + "{}");
    invalid("{\"replies\":[\"\xff\"]}");
    std::string too_many =
        R"({"scenarios":[{"id":"many.steps","phrases":["Много"],"actions":[)";
    for (int i = 0; i < 17; ++i) {
        if (i)
            too_many += ",";
        too_many += R"({"action":"service","id":"clock.date","arguments":{}})";
    }
    invalid(too_many + "]}]}");
    std::ofstream(actions) << "{}";
    unsetenv("SMART_HOME_ACTIONS_CONFIG");
    expectException<std::invalid_argument>([] { parse({}); });
    std::ofstream(file, std::ios::app) << "actions-config=" << actions << "\n";
    require(parse({}).voice->actions.scenarios.empty(),
            "empty catalog file not accepted");
    const auto valid_size = std::filesystem::file_size(file);
    std::ofstream(file, std::ios::app) << "typo=yes\n";
    expectException<std::invalid_argument>([] { parse({}); });
    std::filesystem::resize_file(file, valid_size);
    std::ofstream(file, std::ios::app) << "# \xff\n";
    expectException<std::invalid_argument>([] { parse({}); });
#else
    expectException<std::invalid_argument>(
        [] { parse({"--actions-config=commands.json"}); });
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
