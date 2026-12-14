#include "discovery/Zigbee2MqttDiscovery.h"

#include "discovery/Zigbee2MqttDiscoverySource.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <map>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace smart_home {
namespace {

std::vector<std::unique_ptr<IDeviceDiscoverySource>>
makeSources(const Zigbee2MqttCatalog &catalog) {
    std::vector<std::unique_ptr<IDeviceDiscoverySource>> sources;
    sources.push_back(std::make_unique<Zigbee2MqttDiscoverySource>(catalog));
    return sources;
}

DeviceId resolveDevice(const Zigbee2MqttCandidate &candidate,
                       const IDeviceStorage &inventory,
                       DeviceRegistry &registry) {
    const auto record =
        inventory.findByPhysicalId(candidate.physical_id, "zigbee");
    if (!record || record->driver_id != "zigbee" ||
        record->physical_id != candidate.physical_id)
        throw std::runtime_error("Missing Zigbee2MQTT inventory entry");

    auto *driver = registry.find(record->local_id);
    if (!driver || driver->descriptor().getLocalId() != record->local_id ||
        driver->descriptor().getPhysicalId() != record->physical_id ||
        driver->device().getId() != record->local_id ||
        driver->device().getName() != record->name)
        throw std::runtime_error("Inconsistent Zigbee2MQTT driver identity");
    for (const auto &capability : candidate.capabilities)
        if (!driver->descriptor().findCapability(capability.first))
            throw std::runtime_error("Missing Zigbee2MQTT driver capability");
    return record->local_id;
}

} // namespace

Zigbee2MqttDiscovery::Zigbee2MqttDiscovery(Zigbee2Mqtt &adapter,
                                           DeviceManager &manager,
                                           const IDeviceStorage &inventory,
                                           DeviceRegistry &registry)
    : adapter_(adapter), catalog_(adapter.suspendRoutes()),
      inventory_(inventory), registry_(registry),
      service_(manager, makeSources(catalog_)) {}

Zigbee2MqttDiscovery::~Zigbee2MqttDiscovery() { adapter_.suspendRoutes(); }

DiscoveryReport Zigbee2MqttDiscovery::scanOnce() {
    registered_revision_.reset();
    return reconcile();
}

DiscoveryReport Zigbee2MqttDiscovery::reconcile() {
    adapter_.suspendRoutes();
    // Даже если ошибка произошла после последней записи в граф, повтор
    // должен заново проверить все связи через DeviceManager.
    const bool scan = catalog_.state() != Zigbee2MqttCatalog::State::Ready ||
                      registered_revision_ != catalog_.registrationRevision();
    registered_revision_.reset();
    DiscoveryReport report;
    if (scan) {
        report = service_.scanOnce();
        if (!report.errors.empty())
            return report;
    }

    std::map<std::string, DeviceId> routes;
    for (const auto &candidate : catalog_.candidates())
        routes.emplace(candidate.physical_id,
                       resolveDevice(candidate, inventory_, registry_));
    adapter_.activateRoutes(std::move(routes));
    registered_revision_ = catalog_.registrationRevision();
    return report;
}

bool Zigbee2MqttDiscovery::applyTelemetry(
    const mqtt::MqttMessage &message) const {
    bool accepted = false;
    for (const auto &update : adapter_.decodeTelemetry(message)) {
        const auto id = adapter_.activeDeviceId(update.physicalId());
        auto *driver = id ? registry_.find(*id) : nullptr;
        if (driver && adapter_.applyUpdate(*driver, update))
            accepted = true;
    }
    return accepted;
}

} // namespace smart_home
