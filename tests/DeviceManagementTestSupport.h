#pragma once

#include "ontology/LadybugOntologyStorage.h"

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace device_management_test {
namespace fs = std::filesystem;
using namespace smart_home::ontology;
using smart_home::DeviceId;

// Uses only the public C++17 API; consumers do not need Ladybug SDK headers.
struct TemporaryDirectory {
    fs::path path;
    TemporaryDirectory() {
        auto pattern = (fs::temp_directory_path() / "smart-home-device-manager-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        const auto *directory = ::mkdtemp(buffer.data());
        if (!directory)
            throw std::runtime_error("Cannot create device manager test directory");
        path = directory;
        fs::create_directory(path / "ram");
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

inline OntologyConfig config(const fs::path &root) {
    OntologyConfig result;
    result.database_path = (root / "ontology.lbdb").string();
    result.ram_workspace_base = (root / "ram").string();
    return result;
}

inline void seedCatalog(IOntologyStorage &graph) {
    for (const auto &ability : {
             AbilityRecord{"on_off", "Power", "lighting"},
             AbilityRecord{"brightness", "Brightness", "lighting"},
             AbilityRecord{"color", "Color", "lighting"},
             AbilityRecord{"temperature", "Temperature", "climate"},
             AbilityRecord{"humidity", "Humidity", "climate"},
             AbilityRecord{"presence", "Presence", "security"},
             AbilityRecord{"contact", "Contact", "security"},
             AbilityRecord{"battery", "Battery", "power"},
             AbilityRecord{"power", "Power", "power"}})
        graph.addAbility(ability);
}

// Forward to the real graph, counting writes and injecting a single link failure.
class ObservedGraph final : public IOntologyStorage {
    IOntologyStorage &graph;
public:
    int nodes_added = 0, links_added = 0, dump_calls = 0, close_calls = 0;
    int links_before_failure = -1;
    explicit ObservedGraph(IOntologyStorage &value) : graph(value) {}
    void addRoom(const RoomRecord &r) override { graph.addRoom(r); }
    std::optional<RoomRecord> getRoom(const std::string &id) const override { return graph.getRoom(id); }
    std::vector<RoomRecord> getAllRooms() const override { return graph.getAllRooms(); }
    bool deleteRoom(const std::string &id) override { return graph.deleteRoom(id); }
    void addDevice(const OntologyDeviceRecord &r) override { ++nodes_added; graph.addDevice(r); }
    std::optional<OntologyDeviceRecord> getDevice(DeviceId id) const override { return graph.getDevice(id); }
    std::vector<OntologyDeviceRecord> getAllDevices() const override { return graph.getAllDevices(); }
    bool deleteDevice(DeviceId id) override { return graph.deleteDevice(id); }
    void addAbility(const AbilityRecord &r) override { graph.addAbility(r); }
    std::optional<AbilityRecord> getAbility(const std::string &id) const override { return graph.getAbility(id); }
    std::vector<AbilityRecord> getAllAbilities() const override { return graph.getAllAbilities(); }
    bool deleteAbility(const std::string &id) override { return graph.deleteAbility(id); }
    void assignDeviceToRoom(DeviceId, const std::string &) override { throw std::logic_error("Manager must not assign rooms"); }
    void removeDeviceFromRoom(DeviceId) override { throw std::logic_error("Manager must not remove rooms"); }
    std::optional<RoomRecord> getDeviceRoom(DeviceId id) const override { return graph.getDeviceRoom(id); }
    std::vector<OntologyDeviceRecord> getDevicesInRoom(const std::string &id) const override { return graph.getDevicesInRoom(id); }
    void addDeviceAbility(DeviceId id, const std::string &ability) override {
        if (links_before_failure == 0) {
            links_before_failure = -1;
            throw std::runtime_error("Injected link failure");
        }
        if (links_before_failure > 0) --links_before_failure;
        graph.addDeviceAbility(id, ability);
        ++links_added;
    }
    void removeDeviceAbility(DeviceId id, const std::string &ability) override { graph.removeDeviceAbility(id, ability); }
    std::vector<AbilityRecord> getDeviceAbilities(DeviceId id) const override { return graph.getDeviceAbilities(id); }
    std::vector<OntologyDeviceRecord> getDevicesWithAbility(const std::string &id) const override { return graph.getDevicesWithAbility(id); }
    std::optional<DeviceOntologyDetails> getDeviceDetails(DeviceId id) const override { return graph.getDeviceDetails(id); }
    void dumpToFile(const std::string&) override { ++dump_calls; throw std::logic_error("Manager must not dump"); }
    void close() override { ++close_calls; throw std::logic_error("Manager must not close"); }
};

struct GraphFixture {
    TemporaryDirectory directory;
    LadybugOntologyStorage graph{config(directory.path)};
    GraphFixture() { seedCatalog(graph); }
};
} // namespace device_management_test
