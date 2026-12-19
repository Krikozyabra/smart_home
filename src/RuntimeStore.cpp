#include "RuntimeStore.h"
#include "drivers/CapabilityCatalog.h"
#include "logging/Logging.h"
#include "persistence/GenerationManager.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <type_traits>

namespace smart_home::runtime {
namespace persist = persistence;
using persist::DevicePropertiesMap;

namespace {
platform::TemporaryDirectory
loadWorkspace(const std::filesystem::path &base,
              const std::optional<persist::CommittedGeneration> &saved) {
    persist::requireRamDirectory(base);
    platform::TemporaryDirectory workspace(base, "smart-home-runtime-");
    if (saved) {
        for (const auto *file : {"state.sqlite", "ontology.lbdb"})
            std::filesystem::copy_file(saved->path / file,
                                       workspace.path() / file);
    }
    return workspace;
}

ontology::OntologyConfig graphConfig(const std::filesystem::path &workspace) {
    ontology::OntologyConfig config;
    config.database_path = workspace / "ontology.lbdb";
    config.ram_workspace_base = workspace;
    config.allow_disk_fallback = false;
    return config;
}

IDeviceDriver &driverFor(DeviceRegistry &registry, DeviceId id) {
    auto *driver = registry.find(id);
    if (!driver)
        throw std::runtime_error("Inventory driver missing.");
    return *driver;
}

Value decodeProperty(const persist::PropertyValue &saved) {
    return std::visit(
        [](const auto &value) -> Value {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, std::int64_t>) {
                if (value < std::numeric_limits<int>::min() ||
                    value > std::numeric_limits<int>::max())
                    throw std::runtime_error(
                        "Saved device integer out of range.");
                return static_cast<int>(value);
            } else {
                return value;
            }
        },
        saved);
}

persist::PropertyValue encodeProperty(const Value &property) {
    return std::visit(
        [](const auto &value) -> persist::PropertyValue {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, int>) {
                return static_cast<std::int64_t>(value);
            } else if constexpr (std::is_same_v<T, char>) {
                throw std::logic_error(
                    "Character properties are not supported by persistence.");
            } else {
                return value;
            }
        },
        property);
}

const CapabilityCatalog::Definition &requireCapability(const std::string &id) {
    const auto *entry = CapabilityCatalog::find(id);
    if (!entry)
        throw std::runtime_error("Unknown runtime capability: " + id);
    return *entry;
}

void restoreProperties(SQLiteDeviceStorage &storage, DeviceRegistry &registry,
                       const DevicePropertiesMap &restored) {
    for (const auto &record : storage.getAll()) {
        auto &driver = driverFor(registry, record.local_id);
        const auto &capabilities = driver.descriptor().getCapabilities();
        const auto device_values = restored.find(record.local_id);
        if (device_values == restored.end() && capabilities.empty())
            continue;
        if (device_values == restored.end())
            throw std::runtime_error("Incomplete saved device values.");
        const auto &saved = device_values->second;
        if (saved.size() != capabilities.size())
            throw std::runtime_error(
                "Saved values disagree with device capabilities.");
        for (const auto &capability : capabilities) {
            const auto &capability_id = capability.getId();
            const auto &entry = requireCapability(capability_id);
            const auto found = saved.find(capability_id);
            if (found == saved.end())
                throw std::runtime_error("Missing saved device property.");
            const auto value = decodeProperty(found->second);
            // Earlier snapshots can contain finite temperatures outside the
            // current range.
            const bool archived_temperature =
                capability_id == "temperature" &&
                std::holds_alternative<double>(value);
            if (!archived_temperature && !entry.accepts(value))
                throw std::runtime_error("Invalid saved device property.");
            driver.device().setProperty(entry.key(), value,
                                        PropertySource::Restored);
        }
    }
}

DevicePropertiesMap capture(SQLiteDeviceStorage &storage,
                            DeviceRegistry &registry) {
    DevicePropertiesMap result;
    for (const auto &record : storage.getAll()) {
        auto &driver = driverFor(registry, record.local_id);
        auto &values = result[record.local_id];
        for (const auto &capability : driver.descriptor().getCapabilities()) {
            const auto &id = capability.getId();
            const auto value = requireCapability(id).read(driver.device());
            if (!value)
                throw std::logic_error("Missing runtime device property: " +
                                       id);
            values.emplace(id, encodeProperty(*value));
        }
    }
    return result;
}

bool prepareGraph(ontology::IOntologyStorage &graph) {
    bool changed = false;
    for (const auto &room :
         {ontology::RoomRecord{"living_room", "Гостиная"},
          ontology::RoomRecord{"bathroom", "Ванная комната"}})
        if (!graph.getRoom(room.id)) {
            graph.addRoom(room);
            changed = true;
        }
    for (const auto &ability :
         {ontology::AbilityRecord{"on_off", "Включение", "lighting"},
          ontology::AbilityRecord{"brightness", "Яркость", "lighting"},
          ontology::AbilityRecord{"color", "Цвет", "lighting"},
          ontology::AbilityRecord{"temperature", "Температура", "climate"},
          ontology::AbilityRecord{"humidity", "Влажность", "climate"},
          ontology::AbilityRecord{"presence", "Присутствие", "security"},
          ontology::AbilityRecord{"contact", "Контакт", "security"},
          ontology::AbilityRecord{"battery", "Заряд", "power"},
          ontology::AbilityRecord{"power", "Мощность", "power"}})
        if (!graph.getAbility(ability.id)) {
            graph.addAbility(ability);
            changed = true;
        }
    return changed;
}

void validateGraph(const ontology::IOntologyStorage &graph,
                   SQLiteDeviceStorage &storage, const DeviceRegistry &registry,
                   const DeviceGraph &snapshot) {
    const auto records = storage.getAll();
    if (snapshot.size() != records.size())
        throw std::runtime_error("Graph and inventory device counts disagree.");
    for (const auto &record : records) {
        const auto found = snapshot.find(record.local_id);
        if (found == snapshot.end())
            throw std::runtime_error("Graph and inventory disagree.");
        const auto &details = found->second;
        if (details.device.name != record.name || details.room_id.empty() ||
            !graph.getRoom(details.room_id))
            throw std::runtime_error("Graph and inventory disagree.");
        std::vector<std::string> expected;
        auto *driver = registry.find(record.local_id);
        if (!driver)
            throw std::runtime_error("Inventory driver missing.");
        for (const auto &capability : driver->descriptor().getCapabilities())
            expected.push_back(capability.getId());
        std::sort(expected.begin(), expected.end());
        if (details.ability_ids != expected)
            throw std::runtime_error(
                "Graph capabilities disagree with driver.");
    }
}

} // namespace

DeviceGraph snapshotDevices(const ontology::IOntologyStorage &graph) {
    DeviceGraph snapshot;
    for (const auto &device : graph.getAllDevices())
        snapshot.emplace(device.id, graph.getDeviceDetails(device.id).value());
    return snapshot;
}

RuntimeStore::RuntimeStore(const persist::PersistenceConfig &config)
    : lock_(config.state_dir),
      saved_(persist::GenerationManager(lock_).resolveCommitted()),
      workspace_(loadWorkspace(config.ram_dir, saved_)),
      inventory_((workspace_.path() / "state.sqlite").string()),
      database_(workspace_.path() / "state.sqlite"),
      graph_(graphConfig(workspace_.path())), worker_(lock_, config.capacity),
      revision_(saved_ ? saved_->revision : 0), confirmed_(revision_) {}

bool RuntimeStore::restore(DeviceManager &manager, DeviceRegistry &registry) {
    DeviceGraph original;
    DevicePropertiesMap properties;
    if (saved_) {
        // Validate the committed graph, before DeviceManager can repair any
        // links.
        original = snapshotDevices(graph_);
        properties = database_.loadProperties(saved_->revision);
    } else {
        database_.initializeSchema();
    }
    const bool migrated =
        inventory_.replaceDriverIds(
            {"simulated.light", "simulated.temperature_sensor"}, "simulated") !=
        0;
    const bool seeded = prepareGraph(graph_);
    manager.restoreStoredDevices();
    if (saved_) {
        validateGraph(graph_, inventory_, registry, original);
        restoreProperties(inventory_, registry, properties);
    }
    return seeded || migrated;
}

void RuntimeStore::markChanged() {
    revision_ = persist::nextRevision(revision_);
    unsaved_ = true;
}

bool RuntimeStore::prepare(persist::Reservation &slot, DeviceRegistry &registry,
                           cli::ICliOutputSink &output) {
    try {
        validateGraph(graph_, inventory_, registry, snapshotDevices(graph_));
        persist::Snapshot snapshot(workspace_.path(), revision_);
        database_.storeProperties(capture(inventory_, registry), revision_);
        database_.backupTo(snapshot.directory() / "state.sqlite");
        graph_.dumpToFile((snapshot.directory() / "ontology.lbdb").string());
        slot.submit(std::move(snapshot));
        ++pending_saves_;
    } catch (...) {
        unsaved_ = true;
        output.writeLine("Save preparation failed; changes remain in RAM. Use "
                         "save to retry.");
        logging::log(logging::Level::Error, "Runtime",
                     "Snapshot preparation failed; RAM state retained.");
        return false;
    }
    output.writeLine("Save queued revision " + std::to_string(revision_));
    return true;
}

void RuntimeStore::acknowledge(const persist::SaveResult &result,
                               cli::ICliOutputSink &output) {
    if (pending_saves_)
        --pending_saves_;
    last_save_success_ = result.success;
    if (result.success) {
        confirmed_ = std::max(confirmed_, result.revision);
        if (confirmed_ == revision_)
            unsaved_ = false;
        output.writeLine("Saved revision " + std::to_string(result.revision));
    } else {
        if (result.revision == revision_)
            unsaved_ = true;
        output.writeLine("Save failed for revision " +
                         std::to_string(result.revision) +
                         "; changes remain in RAM. Use save to retry.");
        logging::log(logging::Level::Error, "Runtime",
                     "Generation commit failed; RAM state retained.");
    }
}

bool RuntimeStore::close(bool final_queued, cli::ICliOutputSink &output) {
    bool success = final_queued && last_save_success_ &&
                   confirmed_ == revision_ && !unsaved_;
    try {
        graph_.close();
    } catch (...) {
        success = false;
        logging::log(logging::Level::Error, "Runtime",
                     "Final ontology close failed.");
    }
    workspace_.setPreserve(!success);
    if (!success)
        output.writeError(
            "Final save failed; recoverable RAM files retained at " +
            workspace_.path().string());
    return success;
}
} // namespace smart_home::runtime
