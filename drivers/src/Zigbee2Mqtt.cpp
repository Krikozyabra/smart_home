#include "drivers/Zigbee2Mqtt.h"

#include "Zigbee2MqttDecode.h"
#include "Zigbee2MqttIdentity.h"
#include "Zigbee2MqttJson.h"
#include "Zigbee2MqttPayload.h"
#include "drivers/CapabilityCatalog.h"
#include "drivers/UniversalDeviceDriver.h"
#include "drivers/Zigbee2MqttCatalog.h"
#include "mqtt/interfaces/IMqttClient.h"

#include <chrono>
#include <memory>
#include <set>
#include <stdexcept>
#include <utility>

namespace smart_home {
namespace {

std::string stateTopic(const std::string &physical_id) {
    return "zigbee2mqtt/" + physical_id;
}

} // namespace

Zigbee2Mqtt::Zigbee2Mqtt(mqtt::IMqttClient &client) noexcept
    : client_(client) {}

Zigbee2Mqtt::Zigbee2Mqtt(mqtt::IMqttClient &client,
                         const Zigbee2MqttCatalog &catalog) noexcept
    : client_(client), catalog_(&catalog) {}

Zigbee2Mqtt::Zigbee2Mqtt(mqtt::IMqttClient &client,
                         const Zigbee2MqttCatalog &catalog,
                         ConnectionFor connection_for)
    : client_(client), catalog_(&catalog),
      connection_for_(std::move(connection_for)) {
    if (!connection_for_)
        throw std::invalid_argument("Missing Zigbee2MQTT connection check");
}

DeviceCreator Zigbee2Mqtt::creator() {
    return [this](const DeviceRecord &record) {
        if (record.driver_id != "zigbee")
            throw std::invalid_argument(
                "Zigbee creator requires the zigbee protocol");
        const auto &id = record.physical_id;
        if (!zigbee2mqtt::isManualKey(id))
            throw std::invalid_argument("Invalid Zigbee2MQTT device topic");
        return std::make_unique<UniversalDeviceDriver>(
            record, [this, key = id, local_id = record.local_id](
                        const std::string &capability_id, const Value &value) {
                send(local_id, key, capability_id, &value);
            });
    };
}

const Zigbee2MqttCatalog &Zigbee2Mqtt::suspendRoutes() {
    if (!catalog_)
        throw std::invalid_argument("Zigbee2MQTT discovery requires a catalog");
    routes_.emplace();
    active_revision_.reset();
    ++route_generation_;
    return *catalog_;
}

void Zigbee2Mqtt::activateRoutes(std::map<std::string, DeviceId> routes) {
    if (!routes_ || active_revision_ ||
        catalog_->state() != Zigbee2MqttCatalog::State::Ready)
        throw std::logic_error(
            "Zigbee2MQTT routes are not awaiting activation");
    if (routes.size() != catalog_->candidates().size())
        throw std::invalid_argument("Incomplete Zigbee2MQTT routes");
    std::set<DeviceId> ids;
    for (const auto &candidate : catalog_->candidates()) {
        const auto it = routes.find(candidate.physical_id);
        if (it == routes.end() || !ids.insert(it->second).second)
            throw std::invalid_argument("Inconsistent Zigbee2MQTT routes");
    }
    routes_->swap(routes);
    active_revision_ = catalog_->revision_;
}

bool Zigbee2Mqtt::routesReady() const noexcept {
    return catalog_ && catalog_->state() == Zigbee2MqttCatalog::State::Ready &&
           (!routes_ || active_revision_ == catalog_->revision_);
}

std::optional<DeviceId>
Zigbee2Mqtt::activeDeviceId(const std::string &physical_id) const {
    if (routes_ && routesReady()) {
        const auto it = routes_->find(physical_id);
        if (it != routes_->end())
            return it->second;
    }
    return std::nullopt;
}

bool Zigbee2Mqtt::canWrite(const IDeviceDriver &driver,
                           const std::string &id) const {
    const auto &descriptor = driver.descriptor();
    const auto *entry = CapabilityCatalog::find(id);
    if (!entry || !entry->writable() || !descriptor.findCapability(id))
        return false;
    if (!catalog_)
        return true;
    const auto &key = descriptor.getPhysicalId();
    const auto *route = catalog_->find(key);
    if (!route || (routes_ && activeDeviceId(key) != descriptor.getLocalId()))
        return false;
    const auto binding = route->capabilities.find(id);
    return binding != route->capabilities.end() && binding->second.writable &&
           (!connection_for_ || connection_for_(*route) != 0);
}

void Zigbee2Mqtt::requestState(const IDeviceDriver &driver,
                               const std::string &capability_id) {
    const auto &descriptor = driver.descriptor();
    if (!descriptor.findCapability(capability_id))
        throw std::invalid_argument("Unregistered Zigbee2MQTT capability");
    send(descriptor.getLocalId(), descriptor.getPhysicalId(), capability_id,
         nullptr);
}

void Zigbee2Mqtt::send(DeviceId local_id, const std::string &physical_id,
                       const std::string &capability_id, const Value *value) {
    std::string topic;
    std::string payload;
    mqtt::MqttConnectionId connection = 0;
    if (catalog_) {
        const auto *route = catalog_->find(physical_id);
        if (!route || (routes_ && activeDeviceId(physical_id) != local_id))
            throw std::runtime_error("Zigbee2MQTT device route unavailable");
        const auto it = route->capabilities.find(capability_id);
        if (it == route->capabilities.end())
            throw std::runtime_error(
                "Zigbee2MQTT capability route unavailable");
        const auto &binding = it->second;
        if (!(value ? binding.writable : binding.requestable))
            throw std::invalid_argument("Zigbee2MQTT operation not permitted");
        if (connection_for_ && !(connection = connection_for_(*route)))
            throw std::runtime_error("Zigbee2MQTT device unavailable");
        const auto topics =
            catalog_->topics().deviceTopics(route->friendly_name);
        topic = value ? topics.set : topics.get;
        payload = value
                      ? zigbee2mqtt::setPayload(capability_id, *value, &binding)
                      : zigbee2mqtt::getPayload(binding);
    } else {
        if (!value)
            throw std::invalid_argument(
                "Zigbee2MQTT state request requires a catalog");
        // Ручные клиенты до появления pollCompletions() освобождали слоты
        // при следующей отправке. В режиме каталога результаты забирает
        // приложение.
        pollCompletions();
        topic = stateTopic(physical_id) + "/set";
        payload = zigbee2mqtt::setPayload(capability_id, *value, nullptr);
    }

    const std::vector<std::uint8_t> bytes(payload.begin(), payload.end());
    // Память под запись о токене выделяем до передачи запроса MQTT.
    pending_.push_back({{{},
                         local_id,
                         capability_id,
                         value ? Zigbee2MqttOperation::Set
                               : Zigbee2MqttOperation::RequestState,
                         mqtt::MqttOperationStatus::Pending},
                        std::chrono::steady_clock::now()});
    try {
        pending_.back().token =
            connection
                ? client_.publishInConnection(connection, topic, bytes,
                                              mqtt::MqttQoS::AtLeastOnce, false)
                : client_.publish(topic, bytes, mqtt::MqttQoS::AtLeastOnce,
                                  false);
    } catch (...) {
        pending_.pop_back();
        throw;
    }
}

std::optional<std::chrono::steady_clock::time_point>
Zigbee2Mqtt::oldestPending() const noexcept {
    if (pending_.empty())
        return std::nullopt;
    return pending_.front().submitted;
}

std::vector<Zigbee2MqttCompletion> Zigbee2Mqtt::pollCompletions() {
    using Status = mqtt::MqttOperationStatus;
    // После чтения результата клиент забывает токен. При исключении на
    // следующем токене уже прочитанные статусы сохраняются до повтора.
    std::size_t count = 0;
    for (auto &item : pending_) {
        if (item.status == Status::Pending)
            item.status = client_
                              .waitForOperation(
                                  item.token, std::chrono::milliseconds::zero())
                              .status;
        if (item.status != Status::Pending)
            ++count;
    }
    if (!count)
        return {};
    std::vector<Zigbee2MqttCompletion> completed;
    completed.reserve(count);
    auto next = pending_.begin();
    for (auto it = pending_.begin(); it != pending_.end(); ++it) {
        if (it->status != Status::Pending) {
            completed.push_back(std::move(*it));
        } else {
            if (it != next)
                *next = std::move(*it);
            ++next;
        }
    }
    pending_.erase(next, pending_.end());
    return completed;
}

std::vector<Zigbee2MqttUpdate>
Zigbee2Mqtt::decodeTelemetry(const mqtt::MqttMessage &message) const {
    if (!routesReady())
        return {};
    const auto routes = catalog_->by_topic_.find(message.topic);
    if (routes == catalog_->by_topic_.end())
        return {};
    const auto root = zigbee2mqtt::parseJson(message.payload, json_type_object,
                                             catalog_->max_state_bytes_,
                                             catalog_->max_depth_);
    if (!root)
        return {};

    std::vector<Zigbee2MqttUpdate> updates;
    for (const auto index : routes->second.channels) {
        const auto &channel = catalog_->candidates_[index];
        for (const auto &[id, binding] : channel.capabilities) {
            const auto *entry = CapabilityCatalog::find(id);
            auto value = zigbee2mqtt::decode(id, root.get(), &binding);
            if (!entry || !value || !entry->accepts(*value))
                continue;
            Zigbee2MqttUpdate update;
            update.catalog_ = catalog_;
            update.revision_ = catalog_->revision_;
            update.route_generation_ = route_generation_;
            update.physical_id_ = channel.physical_id;
            update.capability_id_ = id;
            update.value_ = std::move(*value);
            update.retained_ = message.retain;
            updates.push_back(std::move(update));
        }
    }
    return updates;
}

bool Zigbee2Mqtt::applyUpdate(IDeviceDriver &driver,
                              const Zigbee2MqttUpdate &update) const {
    if (!routesReady() || update.catalog_ != catalog_ ||
        catalog_->revision_ != update.revision_ ||
        route_generation_ != update.route_generation_ ||
        (routes_ && activeDeviceId(update.physicalId()) !=
                        driver.descriptor().getLocalId()) ||
        driver.descriptor().getPhysicalId() != update.physicalId() ||
        !driver.descriptor().findCapability(update.capabilityId()))
        return false;

    const auto *entry = CapabilityCatalog::find(update.capabilityId());
    if (!entry)
        return false;
    auto &device = driver.device();
    const auto source = device.propertySource(entry->key());
    if (update.retained() && (source == PropertySource::Restored ||
                              source == PropertySource::Current))
        return false;
    const auto next_source =
        update.retained() ? PropertySource::Cached : PropertySource::Current;
    // Даже совпавший с начальным значением живой отчёт меняет приоритет.
    if (source != next_source || entry->read(device) != update.value())
        entry->store(device, update.value(), next_source);
    return true;
}

bool Zigbee2Mqtt::applyTelemetry(IDeviceDriver &driver,
                                 const mqtt::MqttMessage &message) const {
    if (catalog_) {
        bool accepted = false;
        for (const auto &update : decodeTelemetry(message))
            if (applyUpdate(driver, update))
                accepted = true;
        return accepted;
    }
    if (message.topic != stateTopic(driver.descriptor().getPhysicalId()))
        return false;
    const auto root = zigbee2mqtt::parseManualTelemetryJson(message.payload);
    if (!root)
        return false;
    bool accepted = false;
    for (const auto &capability : driver.descriptor().getCapabilities()) {
        const auto &id = capability.getId();
        const auto *entry = CapabilityCatalog::find(id);
        if (!entry)
            continue;
        if (const auto value = zigbee2mqtt::decode(id, root.get(), nullptr);
            value && entry->accepts(*value)) {
            entry->store(driver.device(), *value);
            accepted = true;
        }
    }
    return accepted;
}

} // namespace smart_home
