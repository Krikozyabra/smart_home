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

auto topology(RuntimeStore &store) {
    return std::make_tuple(store.inventory().getAll().size(),
                           store.graph().getAllRooms(),
                           snapshotDevices(store.graph()));
}
} // namespace

DeviceController::DeviceController(RuntimeStore &store, events::EventBus &bus)
    : store_(store), bus_(bus),
      manager_(store.inventory(), factories_, registry_, store.graph()),
      discovery_(manager_, simulatedSources()), dispatcher_(registry_) {
    factories_.add("simulated", createSimulatedDriver);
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
    assignRooms(preferred_room, previous);
    return report;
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
    cli::writeDeviceSummary(output, id, details->device.name, category(id),
                            details->room_id);
    for (const auto &ability : details->ability_ids) {
        const auto value =
            dispatcher_.execute(Command(id, ability + ".get", {}));
        cli::writeDeviceProperty(output, ability, value.value());
    }
}

bool DeviceController::prepareSave(persistence::Reservation &slot,
                                   cli::ICliOutputSink &output) {
    return store_.prepare(slot, registry_, output);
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
    std::optional<decltype(topology(store_))> before;
    if (effects.topology)
        before.emplace(topology(store_));

    std::exception_ptr error;
    try {
        execute(batch);
    } catch (...) {
        error = std::current_exception();
    }
    bool topology_changed = effects.topology;
    bool state_changed = effects.write;
    try {
        topology_changed = before && *before != topology(store_);
        state_changed = std::any_of(
            batch.original_properties.begin(), batch.original_properties.end(),
            [&](const auto &entry) {
                auto *driver = registry_.find(entry.first);
                if (!driver)
                    throw std::runtime_error("Inventory driver missing.");
                return driver->device().getProperties() != entry.second;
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

void DeviceController::save(cli::ICliOutputSink &output) {
    if (runBatch({false, false, true}, output, [](Batch &) {}) ==
        SaveStatus::Busy)
        throw std::runtime_error("Snapshot queue full; save was not queued.");
}

std::optional<Value>
DeviceController::dispatch(Batch &batch, DeviceId id,
                           const cli::DeviceOperation &operation) {
#ifdef SMART_HOME_RUNTIME_TESTING
    PERSISTENCE_TEST_POINT(("target-" + std::to_string(id)).c_str(),
                           store_.revision());
#endif
    if (operation.type == OperationType::Write) {
        if (auto *driver = registry_.find(id))
            batch.original_properties.try_emplace(
                id, driver->device().getProperties());
    }
    return dispatcher_.execute(
        Command(id, std::string(operation.id), operation.arguments));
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
                    cli::writeDeviceResult(output, id, operation.id, result);
                } catch (const std::exception &error) {
                    cli::writeDeviceError(output, id, error.what());
                    logging::log(logging::Level::Warn, "Runtime",
                                 "Device command failed.");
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
