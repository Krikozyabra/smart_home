#include "drivers/Zigbee2MqttCatalog.h"

#include "Zigbee2MqttExposes.h"
#include "Zigbee2MqttIdentity.h"
#include "Zigbee2MqttJson.h"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>

namespace smart_home {
namespace {
using namespace zigbee2mqtt;

struct DeviceEntry {
    std::string ieee;
    std::string_view name;
    json_object *exposes;
};

bool sameRegistration(const Zigbee2MqttCandidate &a,
                      const Zigbee2MqttCandidate &b) {
    return a.physical_id == b.physical_id &&
           std::equal(
               a.capabilities.begin(), a.capabilities.end(),
               b.capabilities.begin(), b.capabilities.end(),
               [](const auto &x, const auto &y) { return x.first == y.first; });
}

std::optional<DeviceEntry> readDevice(json_object *device,
                                      const Zigbee2MqttTopics &topics) {
    if (!json_object_is_type(device, json_type_object))
        return std::nullopt;
    const auto type = text(field(device, "type"));
    auto *supported = field(device, "supported");
    json_object *disabled = nullptr;
    if ((type != "Router" && type != "EndDevice") ||
        !json_object_is_type(supported, json_type_boolean) ||
        !json_object_get_boolean(supported) ||
        (json_object_object_get_ex(device, "disabled", &disabled) &&
         (!json_object_is_type(disabled, json_type_boolean) ||
          json_object_get_boolean(disabled))) ||
        text(field(device, "interview_state")) != "SUCCESSFUL")
        return std::nullopt;

    auto ieee = normalizeIeee(text(field(device, "ieee_address")));
    auto name = text(field(device, "friendly_name"));
    auto *definition = field(device, "definition");
    if (ieee.empty() || !topics.isValidFriendlyName(name) ||
        !json_object_is_type(definition, json_type_object))
        return std::nullopt;
    auto *exposes = field(definition, "exposes");
    if (!json_object_is_type(exposes, json_type_array))
        return std::nullopt;
    return DeviceEntry{std::move(ieee), name, exposes};
}

} // namespace

Zigbee2MqttCatalog::Zigbee2MqttCatalog(
    const Zigbee2MqttConfig &config, const std::vector<DeviceRecord> &inventory)
    : topics_(config), max_bytes_(config.max_catalog_bytes),
      max_state_bytes_(config.max_state_bytes),
      max_depth_(config.max_json_depth) {
    validateConfig(config);
    for (const auto &[old_key, target] : config.legacy_bindings)
        legacy_keys_.emplace(target, old_key);

    std::set<std::string_view> seen;
    for (const auto &record : inventory) {
        if (record.driver_id != "zigbee")
            continue;
        const auto &key = record.physical_id;
        if (!seen.insert(key).second || legacy_keys_.count(key))
            throw std::invalid_argument(
                "Conflicting Zigbee inventory bindings");
        if (!zigbee2mqtt::isCanonicalKey(key) &&
            !config.legacy_bindings.count(key))
            throw std::invalid_argument("Missing Zigbee inventory binding");
    }
}

const Zigbee2MqttCandidate *
Zigbee2MqttCatalog::find(std::string_view physical_id) const noexcept {
    if (state_ != State::Ready)
        return nullptr;
    const auto it =
        std::lower_bound(candidates_.begin(), candidates_.end(), physical_id,
                         [](const auto &candidate, std::string_view key) {
                             return candidate.physical_id < key;
                         });
    return it != candidates_.end() && it->physical_id == physical_id ? &*it
                                                                     : nullptr;
}

void Zigbee2MqttCatalog::reset() noexcept {
    state_ = State::Waiting;
    ++revision_;
}

bool Zigbee2MqttCatalog::preservesRoute(const std::string &topic) const {
    const auto found = by_topic_.find(topic);
    return state_ == State::Ready && found != by_topic_.end() &&
           found->second.preserved;
}

std::optional<bool>
Zigbee2MqttCatalog::online(const mqtt::MqttMessage &message) const {
    const auto topic = topics_.classify(message.topic);
    if (!topic || (topic->kind != Zigbee2MqttTopicKind::BridgeState &&
                   topic->kind != Zigbee2MqttTopicKind::DeviceAvailability))
        return std::nullopt;
    auto root = zigbee2mqtt::parseJson(message.payload, json_type_object,
                                       max_state_bytes_, max_depth_);
    if (!root)
        return std::nullopt;
    const auto state =
        zigbee2mqtt::text(zigbee2mqtt::field(root.get(), "state"));
    if (state == "online" || state == "offline")
        return state == "online";
    return std::nullopt;
}

std::optional<Zigbee2MqttCatalog::Leave>
Zigbee2MqttCatalog::deviceLeave(const mqtt::MqttMessage &message) const {
    using namespace zigbee2mqtt;
    const auto topic = topics_.classify(message.topic);
    if (!topic || topic->kind != Zigbee2MqttTopicKind::BridgeEvent)
        return std::nullopt;
    auto root = parseJson(message.payload, json_type_object, max_state_bytes_,
                          max_depth_);
    if (!root || text(field(root.get(), "type")) != "device_leave")
        return std::nullopt;
    auto *data = field(root.get(), "data");
    if (!json_object_is_type(data, json_type_object))
        return std::nullopt;
    auto ieee = normalizeIeee(text(field(data, "ieee_address")));
    const auto name = text(field(data, "friendly_name"));
    if (ieee.empty() && !topics_.isValidFriendlyName(name))
        return std::nullopt;
    return Leave{std::move(ieee), std::string(name)};
}

bool Zigbee2MqttCatalog::update(const mqtt::MqttMessage &message) {
    if (message.topic != topics_.bridgeDevicesTopic())
        return false;

    // При ошибке разбора или выделения памяти старый снимок остаётся доступным
    // для чтения, но маршруты по нему активировать нельзя.
    const bool replacing = state_ == State::Ready;
    state_ = State::Invalid;
    auto root = zigbee2mqtt::parseJson(message.payload, json_type_array,
                                       max_bytes_, max_depth_);
    if (!root)
        return false;

    // Сначала найдём все коллизии, чтобы результат не зависел от порядка
    // элементов. У каналов одной записи общая тема допустима.
    std::vector<DeviceEntry> devices;
    std::map<std::string, std::size_t> addresses;
    std::map<std::string_view, std::size_t> names;
    for (std::size_t i = 0; i < json_object_array_length(root.get()); ++i) {
        auto device =
            readDevice(json_object_array_get_idx(root.get(), i), topics_);
        if (!device)
            continue;
        ++addresses[device->ieee];
        ++names[device->name];
        devices.push_back(std::move(*device));
    }

    std::vector<Zigbee2MqttCandidate> next;
    for (const auto &device : devices) {
        if (addresses.at(device.ieee) != 1 || names.at(device.name) != 1)
            continue;
        auto channels = zigbee2mqtt::extractChannels(device.exposes);
        for (auto &[endpoint, capabilities] : channels) {
            auto key = zigbee2mqtt::channelKey(device.ieee, endpoint);
            const auto legacy = legacy_keys_.find(key);
            if (legacy != legacy_keys_.end())
                key = legacy->second;
            std::string name(device.name);
            if (!endpoint.empty())
                name += " " + endpoint;
            next.push_back({std::move(key), device.ieee, endpoint,
                            std::string(device.name), std::move(name),
                            std::move(capabilities)});
        }
    }
    std::sort(next.begin(), next.end(), [](const auto &a, const auto &b) {
        return a.physical_id < b.physical_id;
    });
    // Один входящий отчёт может содержать изменения нескольких каналов.
    decltype(by_topic_) by_topic;
    for (std::size_t i = 0; i < next.size(); ++i)
        by_topic[topics_.deviceTopics(next[i].friendly_name).state]
            .channels.push_back(i);
    if (replacing) {
        for (auto &[topic, route] : by_topic) {
            const auto old = by_topic_.find(topic);
            if (old == by_topic_.end())
                continue;
            const auto &previous = old->second.channels;
            route.preserved = std::equal(
                previous.begin(), previous.end(), route.channels.begin(),
                route.channels.end(), [&](std::size_t a, std::size_t b) {
                    return candidates_[a].physical_id == next[b].physical_id &&
                           candidates_[a].capabilities == next[b].capabilities;
                });
        }
    }
    if (!std::equal(candidates_.begin(), candidates_.end(), next.begin(),
                    next.end(), sameRegistration))
        ++registration_revision_;
    candidates_.swap(next);
    by_topic_.swap(by_topic);
    ++revision_;
    state_ = State::Ready;
    return true;
}

} // namespace smart_home
