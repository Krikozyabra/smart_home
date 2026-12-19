#include "DeviceController.h"

#include "cli/DeviceOutput.h"
#include "discovery/SimulatedDiscoverySource.h"
#include "drivers/DeviceCreator.h"
#include "logging/Logging.h"

#ifdef SMART_HOME_RUNTIME_TESTING
#include "Testing.h"
#endif

#include <algorithm>
#include <exception>
#include <tuple>

namespace smart_home::runtime {
namespace {
std::vector<std::unique_ptr<IDeviceDiscoverySource>> simulatedSources() {
    std::vector<std::unique_ptr<IDeviceDiscoverySource>> sources;
    sources.push_back(std::make_unique<SimulatedDiscoverySource>(
        std::vector<DiscoveredDevice>{{"SIM-LIGHT-001",
                                       "simulated",
                                       "Light1",
                                       {"on_off", "brightness", "color"}},
                                      {"SIM-LIGHT-002",
                                       "simulated",
                                       "Light2",
                                       {"on_off", "brightness", "color"}},
                                      {"SIM-TEMP-001",
                                       "simulated",
                                       "TemperatureSensor in bath",
                                       {"temperature"}}},
        false));
    return sources;
}

auto topology(RuntimeStore &store, const DeviceRegistry &registry) {
    const auto records = store.inventory().getAll();
    // A driver can acquire a capability before graph registration fails.
    std::map<DeviceId, std::vector<std::string>> capabilities;
    for (const auto &record : records) {
        if (const auto *driver = registry.find(record.local_id)) {
            auto &ids = capabilities[record.local_id];
            for (const auto &capability :
                 driver->descriptor().getCapabilities())
                ids.push_back(capability.getId());
        }
    }
    return std::make_tuple(records.size(), std::move(capabilities),
                           store.graph().getAllRooms(),
                           snapshotDevices(store.graph()));
}
} // namespace

DeviceController::DeviceController(RuntimeStore &store, events::EventBus &bus,
                                   Zigbee2Mqtt *adapter, bool discover_zigbee)
    : store_(store), bus_(bus),
      manager_(store.inventory(), factories_, registry_, store.graph()),
      discovery_(manager_, simulatedSources()), dispatcher_(registry_),
      zigbee_(adapter) {
    factories_.add("simulated", createSimulatedDriver);
    if (zigbee_)
        factories_.add("zigbee", zigbee_->creator());
    if (discover_zigbee) {
        if (!zigbee_)
            throw std::invalid_argument(
                "Zigbee2MQTT discovery needs an adapter.");
        zigbee_discovery_.emplace(*zigbee_, manager_, store_.inventory(),
                                  registry_);
    }
    initial_save_pending_ = store_.restore(manager_, registry_);
    initial_save_pending_ =
        assignRooms(std::nullopt, {}) || initial_save_pending_;
    if (initial_save_pending_) {
        store_.markChanged();
        ++topology_revision_;
    }
}

std::string_view DeviceController::category(DeviceId id) const {
    const auto *driver = registry_.find(id);
    if (!driver)
        throw std::runtime_error("Inventory driver missing.");
    return cli::deviceCategory(driver->descriptor());
}

bool DeviceController::isZigbee(const IDeviceDriver &driver) {
    if (!zigbee_)
        return false;
    const auto &descriptor = driver.descriptor();
    const auto record = store_.inventory().findByPhysicalId(
        descriptor.getPhysicalId(), "zigbee");
    return record && record->local_id == descriptor.getLocalId();
}

bool DeviceController::assignRooms(
    const std::optional<std::string> &preferred_room,
    const std::vector<DeviceRecord> &previous) {
    bool changed = false;
    for (const auto &record : store_.inventory().getAll()) {
        if (store_.graph().getDeviceRoom(record.local_id))
            continue;
        const bool new_device =
            preferred_room &&
            std::none_of(previous.begin(), previous.end(),
                         [&](const DeviceRecord &old) {
                             return old.local_id == record.local_id;
                         });
        const auto room =
            new_device ? *preferred_room
                       : (category(record.local_id) == "light" ? "living_room"
                                                               : "bathroom");
        store_.graph().assignDeviceToRoom(record.local_id, room);
        changed = true;
    }
    return changed;
}

DiscoveryReport
DeviceController::discover(const std::optional<std::string> &preferred_room) {
    if (preferred_room && !store_.graph().getRoom(*preferred_room))
        throw std::invalid_argument("Unknown preferred room.");
    const auto previous = preferred_room ? store_.inventory().getAll()
                                         : std::vector<DeviceRecord>{};
    auto report = discovery_.scanOnce();
    if (!zigbee_discovery_) {
        assignRooms(preferred_room, previous);
        return report;
    }

    auto zigbee_report = discoverZigbee(true, preferred_room, previous);
    for (auto &error : zigbee_report.errors) {
        error.source_index += report.sources_attempted;
        report.errors.push_back(std::move(error));
    }
    report.sources_attempted += zigbee_report.sources_attempted;
    report.sources_succeeded += zigbee_report.sources_succeeded;
    report.devices_found += zigbee_report.devices_found;
    report.devices_processed += zigbee_report.devices_processed;
    return report;
}

DiscoveryReport DeviceController::discoverZigbee(
    bool force, const std::optional<std::string> &preferred_room,
    const std::vector<DeviceRecord> &previous) {
    if (!zigbee_discovery_)
        throw std::logic_error("Zigbee2MQTT discovery is disabled.");
    try {
        auto report = force ? zigbee_discovery_->scanOnce()
                            : zigbee_discovery_->reconcile();
        assignRooms(preferred_room, previous);
        return report;
    } catch (...) {
        zigbee_->suspendRoutes();
        throw;
    }
}

void DeviceController::list(cli::ICliOutputSink &output) {
    for (const auto &device : store_.graph().getAllDevices()) {
        const auto room = store_.graph().getDeviceRoom(device.id);
        cli::writeDeviceSummary(
            output, device.id, device.name, category(device.id),
            room ? std::string_view(room->id) : std::string_view{});
    }
}

void DeviceController::show(DeviceId id, cli::ICliOutputSink &output) {
    const auto details = store_.graph().getDeviceDetails(id);
    if (!details)
        throw std::invalid_argument("Unknown device ID.");
    const auto *driver = registry_.find(id);
    if (!driver)
        throw std::runtime_error("Inventory driver missing.");
    const bool zigbee = isZigbee(*driver);
    cli::writeDeviceSummary(output, id, details->device.name, category(id),
                            details->room_id);
    std::string operations = "Operations:";
    for (const auto &ability : details->ability_ids) {
        const auto *descriptor = driver->descriptor().findCapability(ability);
        if (!descriptor)
            throw std::runtime_error(
                "Graph capability missing from device driver.");
        const auto value =
            dispatcher_.execute(Command(id, ability + ".get", {}));
        cli::writeDeviceProperty(output, ability, value.value());
        for (const auto &operation : descriptor->getOperations()) {
            if (operation.getType() == OperationType::Read || !zigbee ||
                (zigbee_discovery_ && zigbee_->canWrite(*driver, ability)))
                operations += " " + operation.getId();
        }
    }
    output.writeLine(operations);
}

bool DeviceController::prepareSave(persistence::Reservation &slot,
                                   cli::ICliOutputSink &output) {
    return store_.prepare(slot, registry_, output);
}

void DeviceController::Batch::rememberProperties(IDeviceDriver &driver) {
    const auto id = driver.descriptor().getLocalId();
    if (original_properties.find(id) == original_properties.end())
        original_properties.emplace(id, driver.device().getProperties());
}

DeviceController::SaveStatus
DeviceController::runBatch(Effects effects, cli::ICliOutputSink &output,
                           const std::function<void(Batch &)> &execute) {
    Batch batch;
    if (!effects.write && !effects.topology && !effects.save) {
        execute(batch);
        return SaveStatus::None;
    }
    auto slot = store_.worker().reserve();
    if (!slot)
        return SaveStatus::Busy;
    if (effects.write || effects.topology)
        persistence::nextRevision(
            store_.revision()); // Check before the first mutation.
    std::optional<decltype(topology(store_, registry_))> before;
    if (effects.topology)
        before.emplace(topology(store_, registry_));

    std::exception_ptr error;
    try {
        execute(batch);
    } catch (...) {
        error = std::current_exception();
    }
    bool topology_changed = effects.topology;
    bool state_changed = effects.write;
    try {
        topology_changed = before && *before != topology(store_, registry_);
        state_changed = std::any_of(
            batch.original_properties.begin(), batch.original_properties.end(),
            [&](const auto &entry) {
                auto *driver = registry_.find(entry.first);
                if (!driver)
                    throw std::runtime_error("Inventory driver missing.");
                const auto &current = driver->device().getProperties();
                // Newly discovered properties belong to the topology change.
                return std::any_of(entry.second.begin(), entry.second.end(),
                                   [&](const auto &property) {
                                       const auto found =
                                           current.find(property.first);
                                       return found == current.end() ||
                                              found->second != property.second;
                                   });
            });
    } catch (...) {
        // A partial change whose extent cannot be read must still go through
        // snapshot validation and remain recoverable in RAM.
        if (!error)
            error = std::current_exception();
    }
    const bool changed = topology_changed || state_changed;
    if (changed) {
        store_.markChanged();
        if (topology_changed)
            ++topology_revision_;
        if (state_changed) {
            ++state_revision_;
            output.writeLine("Changes applied; save pending revision " +
                             std::to_string(store_.revision()));
        }
    }
    SaveStatus status = SaveStatus::None;
    if (effects.save || changed || initial_save_pending_) {
        initial_save_pending_ = false;
        status =
            prepareSave(slot, output) ? SaveStatus::Queued : SaveStatus::Failed;
    }
    if (changed)
        bus_.publish(HomeChangedEvent{});
    if (error)
        std::rethrow_exception(error);
    return status;
}

void DeviceController::scan(cli::ICliOutputSink &output) {
    const auto status = runBatch({false, true, false}, output, [&](Batch &) {
        try {
            const auto report = discover(std::nullopt);
            output.writeLine(
                "Scan: " + std::to_string(report.devices_processed) +
                " processed, " + std::to_string(report.errors.size()) +
                " errors");
            for (const auto &error : report.errors)
                output.writeError("Scan error: " + error.message);
        } catch (const std::exception &) {
            output.writeError(
                "Error: scan incomplete; changes remain in RAM. Retry scan.");
            logging::log(logging::Level::Error, "Runtime",
                         "Discovery/graph operation incomplete.");
        }
    });
    if (status == SaveStatus::Busy)
        output.writeError(
            "Error: snapshot queue full; scan rejected before execution.");
}

bool DeviceController::reconcileZigbee(cli::ICliOutputSink &output) {
    const auto status = runBatch({false, true, false}, output, [&](Batch &) {
        const auto report = discoverZigbee(false, std::nullopt, {});
        if (!report.errors.empty())
            throw std::runtime_error(report.errors.front().message);
    });
    return status != SaveStatus::Busy;
}

bool DeviceController::applyZigbee(
    const std::vector<mqtt::MqttMessage> &messages, cli::ICliOutputSink &output,
    const std::function<void(const Zigbee2MqttUpdate &)> &on_report) {
    if (!zigbee_discovery_)
        throw std::logic_error("Zigbee2MQTT discovery is disabled.");
    if (messages.empty())
        return true;
#ifdef SMART_HOME_HAS_VOICE
    PropertyReportBatch reports;
    const auto publish = [&] {
        if (!reports.reports.empty())
            bus_.publish(reports);
    };
#endif
    SaveStatus status;
    try {
        status = runBatch({true, false, false}, output, [&](Batch &batch) {
            for (const auto &message : messages) {
                for (const auto &update : zigbee_->decodeTelemetry(message)) {
                    const auto id =
                        zigbee_->activeDeviceId(update.physicalId());
                    if (!id)
                        continue;
                    auto *driver = registry_.find(*id);
                    if (!driver)
                        throw std::runtime_error("Inventory driver missing.");
                    batch.rememberProperties(*driver);
                    if (!zigbee_->applyUpdate(*driver, update))
                        continue;
#ifdef SMART_HOME_HAS_VOICE
                    if (!update.retained())
                        reports.reports.push_back({*id, update.capabilityId(),
                                                   update.value(),
                                                   message.received_at});
#endif
                    if (on_report)
                        on_report(update);
                }
            }
        });
    } catch (...) {
#ifdef SMART_HOME_HAS_VOICE
        reports.succeeded = false;
        publish();
#endif
        throw;
    }
#ifdef SMART_HOME_HAS_VOICE
    reports.succeeded = status != SaveStatus::Failed;
    if (status == SaveStatus::Queued)
        reports.save_position = store_.pendingSaves();
    publish();
#endif
    return status != SaveStatus::Busy;
}

void DeviceController::requestZigbeeState(DeviceId id,
                                          const std::string &capability_id) {
    const auto *driver = registry_.find(id);
    if (!driver || !isZigbee(*driver))
        throw std::invalid_argument("Unknown Zigbee2MQTT device.");
    if (!zigbee_discovery_)
        throw std::runtime_error(
            "Zigbee2MQTT route unavailable: integration disabled.");
    zigbee_->requestState(*driver, capability_id);
}

void DeviceController::save(cli::ICliOutputSink &output) {
    if (runBatch({false, false, true}, output, [](Batch &) {}) ==
        SaveStatus::Busy)
        throw std::runtime_error("Snapshot queue full; save was not queued.");
}

DeviceController::CommandResult
DeviceController::dispatch(Batch &batch, DeviceId id,
                           const cli::DeviceOperation &operation) {
#ifdef SMART_HOME_RUNTIME_TESTING
    PERSISTENCE_TEST_POINT(("target-" + std::to_string(id)).c_str(),
                           store_.revision());
#endif
    auto *driver =
        operation.type == OperationType::Write ? registry_.find(id) : nullptr;
    const bool zigbee_write = driver && isZigbee(*driver);
    if (zigbee_write && !zigbee_discovery_)
        throw std::runtime_error(
            "Zigbee2MQTT route unavailable: integration disabled.");
    if (driver && !zigbee_write)
        batch.rememberProperties(*driver);
    auto result = dispatcher_.execute(
        Command(id, std::string(operation.id), operation.arguments));
    CommandResult completed{std::move(result), zigbee_write};
#ifdef SMART_HOME_HAS_VOICE
    // Отсчёт после принятия публикации исключает сообщения, уже поступившие
    // к моменту отправки, даже если их доставят из очереди позже.
    if (zigbee_write)
        completed.sent_at = std::chrono::steady_clock::now();
#endif
    return completed;
}

void DeviceController::executeDevices(const std::vector<DeviceId> &targets,
                                      const cli::DeviceOperation &operation,
                                      cli::ICliOutputSink &output) {
    const auto status = runBatch(
        {operation.type == OperationType::Write, false, false}, output,
        [&](Batch &batch) {
            for (const auto id : targets) {
                try {
                    const auto result = dispatch(batch, id, operation);
#ifdef SMART_HOME_HAS_VOICE
                    if (operation.type == OperationType::Write)
                        bus_.publish(
                            PropertyWriteEvent{id,
                                               std::string(operation.id.substr(
                                                   0, operation.id.find('.'))),
                                               std::nullopt});
#endif
                    if (result.accepted_for_mqtt) {
                        output.writeLine("Device " + std::to_string(id) + " " +
                                         std::string(operation.id) +
                                         ": accepted for MQTT publication");
                    } else {
                        cli::writeDeviceResult(output, id, operation.id,
                                               result.value);
                    }
                } catch (const std::exception &error) {
                    cli::writeDeviceError(output, id, error.what());
                    logging::log(logging::Level::Warn, "Runtime",
                                 "Device command failed.", {id, operation.id});
                }
            }
        });
    if (status == SaveStatus::Busy)
        throw std::runtime_error(
            "Snapshot queue full; change rejected before execution.");
}

void DeviceController::device(DeviceId id,
                              const cli::DeviceOperation &operation,
                              cli::ICliOutputSink &output) {
    executeDevices({id}, operation, output);
}

void DeviceController::group(std::string_view room, std::string_view type,
                             const cli::DeviceOperation &operation,
                             cli::ICliOutputSink &output) {
    std::vector<DeviceId> targets;
    const std::string room_id(room);
    if (store_.graph().getRoom(room_id))
        for (const auto &device : store_.graph().getDevicesInRoom(room_id))
            if (category(device.id) == type)
                targets.push_back(device.id);
    if (targets.empty())
        throw std::invalid_argument("No matching devices.");
    executeDevices(targets, operation, output);
}
} // namespace smart_home::runtime
