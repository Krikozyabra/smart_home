#include "DeviceManagementTestSupport.h"
#include "DriversZigbeeClient.h"
#include "TestUtil.h"
#include "device_management/DeviceManager.h"
#include "devices/PropertyTags.h"
#include "discovery/DiscoveryService.h"
#include "discovery/Zigbee2MqttDiscovery.h"
#include "discovery/Zigbee2MqttDiscoverySource.h"
#include "drivers/Zigbee2Mqtt.h"
#include "drivers/Zigbee2MqttCatalog.h"
#include "registry/DeviceRegistry.h"
#include "registry/DriverFactoryRegistry.h"
#include "storage/SQLiteDeviceStorage.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace smart_home;

constexpr auto physical_key = "0x0000000000000010";
constexpr auto initial_name = "desk/lamp";
constexpr auto renamed = "hall/floor_lamp";
constexpr auto room_id = "office";

mqtt::MqttMessage lampCatalog(std::string_view name, bool has_switch = false) {
    std::string payload =
        R"([{"ieee_address":"0x0000000000000010","friendly_name":")";
    payload += name;
    payload +=
        R"(","type":"Router","supported":true,"interview_state":"SUCCESSFUL",
        "definition":{"exposes":[{"type":"light","features":[
            {"type":"numeric","name":"brightness","property":"brightness","access":7})";
    if (has_switch)
        payload +=
            R"(,{"type":"binary","name":"state","property":"state","access":7,
                       "value_on":"ON","value_off":"OFF"})";
    payload += "]}]}}]";
    return {"zigbee2mqtt/bridge/devices", {payload.begin(), payload.end()}};
}

void requireOneDevice(DiscoveryService &discovery) {
    const auto report = discovery.scanOnce();
    require(report.sources_attempted == 1 && report.sources_succeeded == 1 &&
                report.devices_found == 1 && report.devices_processed == 1 &&
                report.errors.empty(),
            "Each catalog scan must successfully process the same lamp");
}

void checkRegistration(const SQLiteDeviceStorage &inventory,
                       const ontology::IOntologyStorage &graph,
                       DeviceRegistry &registry, const DeviceRecord &record,
                       const std::vector<std::string> &capabilities) {
    require(inventory.getAll() == std::vector<DeviceRecord>{record} &&
                registry.size() == 1 && graph.getAllDevices().size() == 1,
            "Registration must preserve a single inventory entry, driver and "
            "graph node");
    const auto details = graph.getDeviceDetails(record.local_id);
    require(details && details->device.id == record.local_id &&
                details->device.name == initial_name &&
                details->room_id == room_id &&
                details->ability_ids == capabilities,
            "The graph must preserve the name, room and exactly one link for "
            "each capability");
    auto *driver = registry.find(record.local_id);
    require(driver && driver->device().getId() == record.local_id &&
                driver->device().getName() == initial_name &&
                driver->descriptor().getCapabilities().size() ==
                    capabilities.size(),
            "The driver must preserve the local identity and mirror the graph "
            "capabilities");
    for (const auto &id : capabilities)
        require(driver->descriptor().findCapability(id) != nullptr,
                "The driver must contain capability " + id);
}

DeviceRecord registerAndRescan(test::ZigbeeClient &client,
                               const std::string &inventory_path,
                               const ontology::OntologyConfig &graph_config) {
    SQLiteDeviceStorage inventory(inventory_path);
    ontology::LadybugOntologyStorage graph(graph_config);
    device_management_test::seedCatalog(graph);
    graph.addRoom({room_id, "User room"});

    Zigbee2MqttCatalog catalog;
    Zigbee2Mqtt adapter(client, catalog);
    DriverFactoryRegistry factories;
    factories.add("zigbee", adapter.creator());
    DeviceRegistry registry;
    DeviceManager manager(inventory, factories, registry, graph);
    std::vector<std::unique_ptr<IDeviceDiscoverySource>> sources;
    sources.push_back(std::make_unique<Zigbee2MqttDiscoverySource>(catalog));
    DiscoveryService discovery(manager, std::move(sources));

    require(catalog.update(lampCatalog(initial_name)),
            "The initial catalog must parse");
    requireOneDevice(discovery);
    const auto record = inventory.findByPhysicalId(physical_key, "zigbee");
    require(record && record->name == initial_name,
            "The first scan must store the canonical key and initial name");
    graph.assignDeviceToRoom(record->local_id, room_id);
    checkRegistration(inventory, graph, registry, *record, {"brightness"});
    auto *const original = registry.find(record->local_id);
    original->device().set(props::light::Brightness, 73);

    requireOneDevice(discovery);
    checkRegistration(inventory, graph, registry, *record, {"brightness"});
    require(catalog.update(lampCatalog(renamed)),
            "A rename must update the catalog");
    requireOneDevice(discovery);
    checkRegistration(inventory, graph, registry, *record, {"brightness"});
    require(registry.find(record->local_id) == original &&
                original->device().get(props::light::Brightness) == 73,
            "A repeat and a bridge rename must preserve the driver and "
            "reported brightness");

    require(catalog.update(lampCatalog(renamed, true)),
            "The catalog must accept the additional switch capability");
    requireOneDevice(discovery);
    checkRegistration(inventory, graph, registry, *record,
                      {"brightness", "on_off"});
    require(registry.find(record->local_id) == original &&
                original->device().get(props::light::Brightness) == 73 &&
                original->device().get(props::light::State) == false,
            "Adding a capability must initialize its property and preserve the "
            "old one");
    requireOneDevice(discovery);
    checkRegistration(inventory, graph, registry, *record,
                      {"brightness", "on_off"});
    graph.dumpToFile(graph_config.database_path);
    return *record;
}
} // namespace

void checkZigbeeRegistration() {
    device_management_test::TemporaryDirectory directory;
    const auto graph_config = device_management_test::config(directory.path);
    const auto inventory_path = (directory.path / "inventory.sqlite").string();
    test::ZigbeeClient client;
    client.connected = false;
    const auto record = registerAndRescan(client, inventory_path, graph_config);

    SQLiteDeviceStorage inventory(inventory_path);
    ontology::LadybugOntologyStorage graph(graph_config);
    Zigbee2MqttCatalog catalog;
    Zigbee2Mqtt adapter(client, catalog);
    DriverFactoryRegistry factories;
    factories.add("zigbee", adapter.creator());
    DeviceRegistry registry;
    DeviceManager manager(inventory, factories, registry, graph);

    Zigbee2MqttDiscovery discovery(adapter, manager, inventory, registry);
    require(manager.restoreStoredDevices() == 1 &&
                manager.restoreStoredDevices() == 0,
            "Cold restore must rebuild the driver without a bridge catalog");
    checkRegistration(inventory, graph, registry, record,
                      {"brightness", "on_off"});
    auto &driver = *registry.find(record.local_id);
    expectException<std::runtime_error>(
        [&] { driver.writeCapability("on_off", true); });
    const std::string state = R"({"state":"ON"})";
    const mqtt::MqttMessage report{std::string("zigbee2mqtt/") + renamed,
                                   {state.begin(), state.end()}};
    require(catalog.update(lampCatalog(renamed, true)) &&
                discovery.reconcile().devices_processed == 1 &&
                adapter.activeDeviceId(physical_key) == record.local_id &&
                discovery.applyTelemetry(report),
            "A restored driver must accept its new topic after registration");
    require(catalog.update(lampCatalog(renamed)) &&
                discovery.reconcile().devices_processed == 1 &&
                !discovery.applyTelemetry(report) &&
                driver.device().get(props::light::State) == true,
            "A removed field must preserve the last local value");
    expectException<std::runtime_error>(
        [&] { driver.writeCapability("on_off", false); });
    expectException<std::runtime_error>(
        [&] { adapter.requestState(driver, "on_off"); });
    checkRegistration(inventory, graph, registry, record,
                      {"brightness", "on_off"});
    client.requireUnused();
}
