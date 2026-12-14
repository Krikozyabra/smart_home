#include "drivers/Zigbee2MqttConfig.h"

#include "Zigbee2MqttIdentity.h"
#include "drivers/Zigbee2MqttTopics.h"
#include "mqtt/MqttConfig.h"

#include <limits>
#include <stdexcept>

namespace smart_home {

void validateConfig(const Zigbee2MqttConfig &config) {
    static_cast<void>(Zigbee2MqttTopics(config));
    zigbee2mqtt::validateLegacyBindings(config);
    constexpr auto max_parser_bytes =
        static_cast<std::size_t>(std::numeric_limits<int>::max());
    if (config.max_catalog_bytes == 0 ||
        config.max_catalog_bytes > max_parser_bytes ||
        config.max_state_bytes == 0 ||
        config.max_state_bytes > max_parser_bytes)
        throw std::invalid_argument(
            "Invalid Zigbee2MQTT JSON message size limit");
    if (config.max_json_depth < 1 || config.max_json_depth > 32)
        throw std::invalid_argument("Invalid Zigbee2MQTT JSON depth limit");
    if (config.messages_per_tick == 0)
        throw std::invalid_argument(
            "Invalid Zigbee2MQTT messages per tick limit");
}

void validateConfig(const Zigbee2MqttConfig &config,
                    const mqtt::MqttConfig &mqtt_config) {
    validateConfig(config);
    const Zigbee2MqttTopics topics(config);
    if (config.max_catalog_bytes > mqtt_config.maxPayloadBytes ||
        config.max_state_bytes > mqtt_config.maxPayloadBytes)
        throw std::invalid_argument(
            "MQTT payload limit cannot accommodate Zigbee2MQTT messages");

    const auto catalog_message_bytes =
        config.max_catalog_bytes + topics.bridgeDevicesTopic().size();
    const auto state_message_bytes =
        config.max_state_bytes + Zigbee2MqttTopics::max_topic_bytes;
    if (mqtt_config.receiveQueueCapacity == 0 ||
        catalog_message_bytes > mqtt_config.receiveQueueBytes ||
        state_message_bytes > mqtt_config.receiveQueueBytes)
        throw std::invalid_argument(
            "MQTT receive queue cannot accommodate Zigbee2MQTT messages");
}

} // namespace smart_home
