#include "discovery/Zigbee2MqttDiscoverySource.h"

#include "discovery/entities/DiscoveryError.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <utility>

namespace smart_home {

Zigbee2MqttDiscoverySource::Zigbee2MqttDiscoverySource(
    const Zigbee2MqttCatalog &catalog) noexcept
    : catalog_(catalog) {}

std::vector<DiscoveredDevice> Zigbee2MqttDiscoverySource::scan() {
    switch (catalog_.state()) {
    case Zigbee2MqttCatalog::State::Waiting:
        throw DiscoveryScanError{"Zigbee2MQTT catalog is not available yet."};
    case Zigbee2MqttCatalog::State::Invalid:
        throw DiscoveryScanError{"Zigbee2MQTT catalog is invalid."};
    case Zigbee2MqttCatalog::State::Ready:
        break;
    }

    const auto &candidates = catalog_.candidates();
    std::vector<DiscoveredDevice> devices;
    devices.reserve(candidates.size());
    for (const auto &candidate : candidates) {
        DiscoveredDevice device{candidate.physical_id, "zigbee",
                                candidate.default_name};
        device.capability_ids.reserve(candidate.capabilities.size());
        for (const auto &capability : candidate.capabilities)
            device.capability_ids.push_back(capability.first);
        devices.push_back(std::move(device));
    }
    return devices;
}

std::string_view Zigbee2MqttDiscoverySource::get_class_name() const noexcept {
    return "Zigbee2MqttDiscoverySource";
}

} // namespace smart_home
