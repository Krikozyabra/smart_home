#include "TestUtil.h"
#include "drivers/Zigbee2MqttConfig.h"
#include "drivers/Zigbee2MqttTopics.h"
#include "mqtt/MqttConfig.h"

#include <limits>
#include <string_view>

namespace {
using namespace smart_home;
using Kind = Zigbee2MqttTopicKind;

void checkConfiguration() {
    const Zigbee2MqttConfig defaults;
    require(defaults.base_topic == "zigbee2mqtt" &&
                defaults.max_catalog_bytes == 2 * 1024 * 1024 &&
                defaults.max_state_bytes == 64 * 1024 &&
                defaults.max_json_depth == 32 &&
                defaults.messages_per_tick == 32,
            "Zigbee defaults must match the documented processing limits");
    validateConfig(defaults);

    const auto rejectLimit = [&defaults](auto member, auto value) {
        auto config = defaults;
        config.*member = value;
        expectException<std::invalid_argument>([&] { validateConfig(config); });
    };
    rejectLimit(&Zigbee2MqttConfig::max_catalog_bytes, 0);
    rejectLimit(&Zigbee2MqttConfig::max_state_bytes, 0);
    rejectLimit(&Zigbee2MqttConfig::max_state_bytes,
                static_cast<std::size_t>(std::numeric_limits<int>::max()) + 1);
    rejectLimit(&Zigbee2MqttConfig::max_json_depth, 0);
    rejectLimit(&Zigbee2MqttConfig::max_json_depth, -1);
    rejectLimit(&Zigbee2MqttConfig::max_json_depth, 33);
    rejectLimit(&Zigbee2MqttConfig::messages_per_tick, 0);

    auto config = defaults;
    config.base_topic = "home/floor/zigbee";
    mqtt::MqttConfig mqtt_config;
    validateConfig(config, mqtt_config);
    mqtt_config.maxPayloadBytes = config.max_catalog_bytes - 1;
    expectException<std::invalid_argument>(
        [&] { validateConfig(config, mqtt_config); });

    const Zigbee2MqttTopics topics(config);
    mqtt_config.maxPayloadBytes = config.max_catalog_bytes;
    mqtt_config.receiveQueueBytes =
        config.max_catalog_bytes + topics.bridgeDevicesTopic().size();
    validateConfig(config, mqtt_config);
    --mqtt_config.receiveQueueBytes;
    expectException<std::invalid_argument>(
        [&] { validateConfig(config, mqtt_config); });

    config.max_catalog_bytes = config.max_state_bytes - 1;
    mqtt_config.maxPayloadBytes = config.max_state_bytes - 1;
    expectException<std::invalid_argument>(
        [&] { validateConfig(config, mqtt_config); });
    mqtt_config.maxPayloadBytes = config.max_state_bytes;
    mqtt_config.receiveQueueBytes =
        config.max_state_bytes + Zigbee2MqttTopics::max_topic_bytes;
    validateConfig(config, mqtt_config);
    --mqtt_config.receiveQueueBytes;
    expectException<std::invalid_argument>(
        [&] { validateConfig(config, mqtt_config); });

    ++mqtt_config.receiveQueueBytes;
    mqtt_config.receiveQueueCapacity = 0;
    expectException<std::invalid_argument>(
        [&] { validateConfig(config, mqtt_config); });
}

void requireTopic(const Zigbee2MqttTopics &topics, std::string_view topic,
                  Kind expected, std::string_view friendly_name = {}) {
    const auto result = topics.classify(topic);
    require(result && result->kind == expected &&
                result->friendly_name == friendly_name,
            "Wrong Zigbee classification for topic: " + std::string(topic));
}

void checkTopicKinds() {
    auto config = Zigbee2MqttConfig{};
    const Zigbee2MqttTopics defaults(config);
    require(defaults.subscriptionFilter() == "zigbee2mqtt/#",
            "Wrong default filter");

    config.base_topic = "house/zigbee";
    const Zigbee2MqttTopics topics(config);
    config.base_topic = "other";
    require(topics.subscriptionFilter() == "house/zigbee/#",
            "Wrong nested filter");
    require(topics.bridgeDevicesTopic() == "house/zigbee/bridge/devices",
            "Wrong catalog topic");
    requireTopic(topics, topics.bridgeDevicesTopic(), Kind::BridgeDevices);
    requireTopic(topics, "house/zigbee/bridge/state", Kind::BridgeState);
    requireTopic(topics, "house/zigbee/bridge/event", Kind::BridgeEvent);

    const auto lamp = topics.deviceTopics("Living room/Торшер ");
    require(lamp.state == "house/zigbee/Living room/Торшер " &&
                lamp.availability ==
                    "house/zigbee/Living room/Торшер /availability" &&
                lamp.set == "house/zigbee/Living room/Торшер /set" &&
                lamp.get == "house/zigbee/Living room/Торшер /get",
            "Full device topics must preserve case, spaces and nested names");
    requireTopic(topics, lamp.state, Kind::DeviceState, "Living room/Торшер ");
    requireTopic(topics, lamp.availability, Kind::DeviceAvailability,
                 "Living room/Торшер ");
    requireTopic(topics, "house/zigbee/hall/bridge", Kind::DeviceState,
                 "hall/bridge");

    std::string incoming = lamp.state;
    const auto result = topics.classify(incoming);
    incoming.clear();
    require(
        result && result->friendly_name == "Living room/Торшер ",
        "Classification must own the full name after the source topic changes");

    for (const auto &topic :
         {lamp.set, lamp.get, lamp.set + "/state", lamp.get + "/brightness",
          lamp.availability + "/state"})
        require(!topics.classify(topic),
                "A reserved suffix must not become telemetry");
    for (const std::string_view topic :
         {"house/zigbee/bridge", "house/zigbee/bridge/request",
          "house/zigbee/bridge/event/extra", "house/zigbee/availability",
          "house/zigbee", "house/zigbee/", "house/zigbee-other/sensor",
          "House/zigbee/sensor", "zigbee2mqtt/sensor"})
        require(!topics.classify(topic),
                "An unknown service or another prefix must be ignored");
}

void checkTopicValidation() {
    constexpr std::string_view invalid_paths[] = {
        "",
        "/hall",
        "hall/",
        "hall//lamp",
        "hall/+",
        "hall/#",
        std::string_view("hall\0lamp", 9),
        "hall/\x01",
        "hall/\xC0\xAF",
        "hall/\xE2\x82",
        "hall/\xED\xA0\x80",
        "hall/\xEF\xBF\xBE",
    };
    auto config = Zigbee2MqttConfig{};
    const Zigbee2MqttTopics topics(config);
    for (const auto path : invalid_paths) {
        config.base_topic = path;
        expectException<std::invalid_argument>([&] { validateConfig(config); });
        require(!topics.isValidFriendlyName(path),
                "Invalid MQTT topic path accepted as device name");
        expectException<std::invalid_argument>(
            [&] { topics.deviceTopics(path); });

        std::string incoming = "zigbee2mqtt/";
        incoming += path;
        require(!topics.classify(incoming),
                "Invalid MQTT topic path classified as incoming traffic");
    }
    for (const std::string_view name :
         {"bridge", "bridge/anything", "set", "get", "availability",
          "hall/set/lamp", "hall/get/lamp", "hall/availability/lamp"}) {
        require(!topics.isValidFriendlyName(name),
                "Reserved topic level accepted as device name");
        expectException<std::invalid_argument>(
            [&] { topics.deviceTopics(name); });
    }

    constexpr auto limit = Zigbee2MqttTopics::max_topic_bytes;
    config.base_topic.assign(limit - std::string_view("/bridge/devices").size(),
                             'a');
    const Zigbee2MqttTopics longest_prefix(config);
    require(longest_prefix.bridgeDevicesTopic().size() == limit,
            "A catalog topic at the MQTT length limit must be accepted");
    config.base_topic += 'a';
    expectException<std::invalid_argument>([&] { validateConfig(config); });

    const auto name_limit =
        limit - std::string_view("zigbee2mqtt//availability").size();
    std::string name(name_limit - 2, 'a');
    name += "é";
    const auto boundary = topics.deviceTopics(name);
    require(boundary.availability.size() == limit,
            "Device topic length must be measured in UTF-8 bytes");
    requireTopic(topics, boundary.availability, Kind::DeviceAvailability, name);
    name += 'a';
    expectException<std::invalid_argument>([&] { topics.deviceTopics(name); });
    require(!topics.classify(boundary.availability + 'a'),
            "Oversized topic must be ignored");
}

} // namespace

void checkZigbeeTopics() {
    checkConfiguration();
    checkTopicKinds();
    checkTopicValidation();
}
