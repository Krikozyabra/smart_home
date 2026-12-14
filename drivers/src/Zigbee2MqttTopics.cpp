#include "drivers/Zigbee2MqttTopics.h"

#include "Zigbee2MqttUtf8.h"
#include "drivers/Zigbee2MqttConfig.h"

#include <stdexcept>

namespace smart_home {
namespace {

constexpr char bridge_devices[] = "bridge/devices";
constexpr char bridge_state[] = "bridge/state";
constexpr char bridge_event[] = "bridge/event";
constexpr char availability[] = "/availability";

bool validTopicPath(std::string_view path, bool is_device_name) noexcept {
    if (path.find_first_of("+#") != std::string_view::npos ||
        !zigbee2mqtt::validUtf8(path, true))
        return false;

    bool first_level = true;
    for (;;) {
        const auto slash = path.find('/');
        const auto level = path.substr(0, slash);
        if (level.empty() ||
            (is_device_name &&
             ((first_level && level == "bridge") || level == "set" ||
              level == "get" || level == "availability")))
            return false;
        if (slash == std::string_view::npos)
            return true;
        path.remove_prefix(slash + 1);
        first_level = false;
    }
}

} // namespace

Zigbee2MqttTopics::Zigbee2MqttTopics(const Zigbee2MqttConfig &config) {
    constexpr auto longest_bridge_suffix = std::string_view("/bridge/devices");
    if (config.base_topic.size() >
            max_topic_bytes - longest_bridge_suffix.size() ||
        !validTopicPath(config.base_topic, false))
        throw std::invalid_argument("Invalid Zigbee2MQTT base topic");
    prefix_ = config.base_topic + '/';
}

std::string Zigbee2MqttTopics::subscriptionFilter() const {
    return prefix_ + '#';
}

std::string Zigbee2MqttTopics::bridgeDevicesTopic() const {
    return prefix_ + bridge_devices;
}

bool Zigbee2MqttTopics::isValidFriendlyName(
    std::string_view friendly_name) const noexcept {
    const auto max_name_bytes = max_topic_bytes - prefix_.size() -
                                std::string_view(availability).size();
    return friendly_name.size() <= max_name_bytes &&
           validTopicPath(friendly_name, true);
}

Zigbee2MqttDeviceTopics
Zigbee2MqttTopics::deviceTopics(std::string_view friendly_name) const {
    if (!isValidFriendlyName(friendly_name))
        throw std::invalid_argument("Invalid Zigbee2MQTT device topic");

    Zigbee2MqttDeviceTopics result;
    result.state = prefix_;
    result.state += friendly_name;
    result.availability = result.state + availability;
    result.set = result.state + "/set";
    result.get = result.state + "/get";
    return result;
}

std::optional<Zigbee2MqttTopic>
Zigbee2MqttTopics::classify(std::string_view topic) const {
    if (topic.size() > max_topic_bytes ||
        topic.compare(0, prefix_.size(), prefix_) != 0)
        return std::nullopt;

    topic.remove_prefix(prefix_.size());
    if (topic == bridge_devices)
        return Zigbee2MqttTopic{Zigbee2MqttTopicKind::BridgeDevices, {}};
    if (topic == bridge_state)
        return Zigbee2MqttTopic{Zigbee2MqttTopicKind::BridgeState, {}};
    if (topic == bridge_event)
        return Zigbee2MqttTopic{Zigbee2MqttTopicKind::BridgeEvent, {}};

    const auto suffix = std::string_view(availability);
    auto kind = Zigbee2MqttTopicKind::DeviceState;
    if (topic.size() >= suffix.size() &&
        topic.compare(topic.size() - suffix.size(), suffix.size(), suffix) ==
            0) {
        topic.remove_suffix(suffix.size());
        kind = Zigbee2MqttTopicKind::DeviceAvailability;
    }
    if (!isValidFriendlyName(topic))
        return std::nullopt;
    return Zigbee2MqttTopic{kind, std::string(topic)};
}

} // namespace smart_home
