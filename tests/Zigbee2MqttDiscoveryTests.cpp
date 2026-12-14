#include "DeviceManagementTestSupport.h"
#include "DriversZigbeeClient.h"
#include "TestUtil.h"
#include "devices/PropertyTags.h"
#include "discovery/Zigbee2MqttDiscovery.h"
#include "drivers/UniversalDeviceDriver.h"
#include "drivers/Zigbee2MqttCatalog.h"
#include "storage/SQLiteDeviceStorage.h"

#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

void checkZigbeeDiscoverySource();
void checkZigbeeRegistration();

namespace {
using namespace smart_home;

constexpr auto lamp = "0x0000000000000001";
constexpr auto left = "0x0000000000000002/ep/l1";
constexpr auto right = "0x0000000000000002/ep/l2";
constexpr auto climate = "0x0000000000000003";

mqtt::MqttMessage message(const std::string &topic, std::string_view payload) {
    return {"zigbee2mqtt/" + topic, {payload.begin(), payload.end()}};
}

std::string fullCatalog() {
    std::ifstream file(ZIGBEE_FIXTURE_DIR "/bridge-devices.json");
    require(file.is_open(), "Cannot open bridge/devices");
    return {std::istreambuf_iterator<char>(file), {}};
}

struct System {
    device_management_test::GraphFixture fixture;
    device_management_test::ObservedGraph graph{fixture.graph};
    SQLiteDeviceStorage inventory{
        (fixture.directory.path / "devices.sqlite").string()};
    test::ZigbeeClient client;
    Zigbee2MqttCatalog catalog;
    Zigbee2Mqtt adapter{client, catalog};
    DriverFactoryRegistry factories;
    DeviceRegistry registry;
    DeviceManager manager{inventory, factories, registry, graph};

    void load(std::string_view payload) {
        require(catalog.update(message("bridge/devices", payload)),
                "Expected a valid bridge catalog");
    }

    DeviceId id(const std::string &key) const {
        const auto record = inventory.findByPhysicalId(key, "zigbee");
        require(record.has_value(), "Expected a registered channel");
        return record->local_id;
    }

    IDeviceDriver &driver(const std::string &key) {
        auto *driver = registry.find(id(key));
        require(driver != nullptr, "Missing registered driver");
        return *driver;
    }

    void requireClosed() {
        const auto count = client.publications.size();
        auto &device = driver(lamp);
        expectException<std::runtime_error>(
            [&] { device.writeCapability("on_off", true); });
        expectException<std::runtime_error>(
            [&] { adapter.requestState(device, "on_off"); });
        const auto report = message("living_room/lamp", R"({"state":"ON"})");
        require(!adapter.activeDeviceId(lamp) &&
                    adapter.decodeTelemetry(report).empty() &&
                    !adapter.applyTelemetry(device, report) &&
                    client.publications.size() == count,
                "An unverified route must block both commands and reports");
    }
};

void checkPartialRegistration() {
    System s;
    s.factories.add("zigbee", s.adapter.creator());
    Zigbee2MqttDiscovery discovery(s.adapter, s.manager, s.inventory,
                                   s.registry);
    const auto waiting = discovery.reconcile();
    require(waiting.errors.size() == 1 &&
                waiting.errors[0].state == DiscoveryState::Scan,
            "Missing catalog must be reported by DiscoveryService");

    s.load(fullCatalog());
    // The lamp and both relay channels are complete. The climate sensor
    // already has one HAS_FEATURE link when its second write fails.
    s.graph.links_before_failure = 6;
    expectException<std::runtime_error>([&] { discovery.reconcile(); });
    auto *original = &s.driver(climate);
    const auto id = s.id(climate);
    require(
        s.registry.size() == 4 && s.graph.nodes_added == 4 &&
            s.graph.links_added == 6 &&
            s.graph.getDeviceAbilities(id).size() == 1 &&
            !s.adapter.activeDeviceId(climate),
        "Link failure must leave the partial graph and driver for recovery");
    s.requireClosed();
    s.client.requireUnused();

    s.fixture.graph.addRoom({"bedroom", "Bedroom"});
    s.fixture.graph.assignDeviceToRoom(id, "bedroom");
    original->device().set(props::climate::Temperature, 22.5);
    const auto retry = discovery.reconcile();
    require(
        retry.errors.empty() && retry.devices_processed == 7 &&
            s.inventory.getAll().size() == 7 && s.registry.size() == 7 &&
            s.graph.nodes_added == 7 && s.graph.links_added == 12 &&
            s.adapter.activeDeviceId(climate) == id &&
            &s.driver(climate) == original,
        "Retry of the same snapshot must complete only missing registrations");
    const auto details = s.graph.getDeviceDetails(id);
    require(
        details && details->room_id == "bedroom" &&
            original->device().get(props::climate::Temperature) == 22.5 &&
            details->ability_ids ==
                std::vector<std::string>{"battery", "humidity", "temperature"},
        "Recovery must keep the room and reading with one link per ability");

    const auto report = message("living_room/lamp", R"({"state":"ON"})");
    const auto updates = s.adapter.decodeTelemetry(report);
    require(updates.size() == 1 && discovery.applyTelemetry(report),
            "Recovered routes must accept telemetry");
    // Force an explicit rescan to fail with the previously successful catalog.
    s.graph.removeDeviceAbility(id, "temperature");
    s.graph.links_before_failure = 0;
    expectException<std::runtime_error>([&] { discovery.scanOnce(); });
    s.requireClosed();
    require(
        s.driver(lamp).device().get(props::light::State) == true &&
            discovery.reconcile().devices_processed == 7 &&
            s.graph.links_added == 13 &&
            s.graph.getDeviceAbilities(id).size() == 3 &&
            !s.adapter.applyUpdate(s.driver(lamp), updates.front()),
        "Failed rescan must invalidate decoded updates and force a full retry");
    s.client.requireUnused();
}

void checkRoutes() {
    System s;
    s.factories.add("zigbee", s.adapter.creator());
    auto payload = fullCatalog();
    s.load(payload);
    {
        Zigbee2MqttDiscovery discovery(s.adapter, s.manager, s.inventory,
                                       s.registry);
        require(discovery.reconcile().devices_processed == 7,
                "Expected seven channels");
        const auto id = s.id(lamp);
        auto &driver = s.driver(lamp);
        require(
            s.adapter.activeDeviceId(left) == s.id(left) &&
                s.adapter.activeDeviceId(right) == s.id(right) &&
                s.id(left) != s.id(right) &&
                discovery.applyTelemetry(message(
                    "hall/relay", R"({"state_l1":"ON","state_l2":"ON"})")) &&
                discovery.applyTelemetry(
                    message("hall/relay", R"({"state_l1":"OFF"})")) &&
                s.driver(left).device().get(props::light::State) == false &&
                s.driver(right).device().get(props::light::State) == true,
            "A shared topic must resolve both channels and preserve missing "
            "fields");

        const auto old = message("living_room/lamp", R"({"state":"ON"})");
        require(discovery.applyTelemetry(old),
                "First lamp report must be accepted");
        auto other = s.adapter.creator()({id + 100, lamp, "zigbee", "other"});
        dynamic_cast<UniversalDeviceDriver &>(*other).addCapability("on_off");
        expectException<std::runtime_error>(
            [&] { other->writeCapability("on_off", true); });
        require(!s.adapter.applyTelemetry(*other, old) &&
                    s.adapter.activeDeviceId(lamp) == id,
                "A temporary driver with another ID must neither use nor "
                "replace the route");

        const std::string initial = "living_room/lamp";
        payload.replace(payload.find(initial), initial.size(), "desk/lamp");
        s.load(payload);
        s.requireClosed();
        const auto renamed = message("desk/lamp", R"({"state":"OFF"})");
        require(!discovery.applyTelemetry(renamed) &&
                    discovery.reconcile().sources_attempted == 0 &&
                    !discovery.applyTelemetry(old) &&
                    discovery.applyTelemetry(renamed) &&
                    driver.device().get(props::light::State) == false &&
                    driver.device().getName() == initial,
                "A rename must update the topic without registering the device "
                "again");
        driver.writeCapability("on_off", true);
        require(s.client.publications.size() == 1 &&
                    s.client.publications.back().topic ==
                        "zigbee2mqtt/desk/lamp/set",
                "The new route must be used for commands");

        const std::string access = R"("access": 7)";
        payload.replace(payload.find(access), access.size(), R"("access": 1)");
        s.load(payload);
        require(discovery.reconcile().sources_attempted == 0,
                "A rights change must not trigger registration");
        expectException<std::invalid_argument>(
            [&] { driver.writeCapability("on_off", true); });
        expectException<std::invalid_argument>(
            [&] { s.adapter.requestState(driver, "on_off"); });

        require(!s.catalog.update(message("bridge/devices", "invalid")) &&
                    !discovery.applyTelemetry(renamed) &&
                    !discovery.reconcile().errors.empty(),
                "A damaged list must suspend all routes");
        s.requireClosed();
        s.load("[]");
        const auto empty = discovery.reconcile();
        require(
            empty.errors.empty() && empty.sources_succeeded == 1 &&
                empty.devices_found == 0 &&
                !discovery.applyTelemetry(renamed) &&
                !s.adapter.activeDeviceId(right) && s.registry.size() == 7 &&
                s.inventory.getAll().size() == 7 &&
                s.graph.getDeviceAbilities(id).size() == 3 &&
                driver.device().get(props::light::State) == false,
            "Departed devices must keep their records and last local value");
        s.requireClosed();
        s.load(fullCatalog());
        require(discovery.reconcile().devices_processed == 7 &&
                    s.adapter.activeDeviceId(lamp) == id &&
                    &s.driver(lamp) == &driver && s.graph.nodes_added == 7 &&
                    s.graph.links_added == 12 &&
                    !discovery.applyTelemetry(renamed) &&
                    discovery.applyTelemetry(old),
                "Returning channels must reuse their drivers and graph links");
        s.adapter.requestState(driver, "on_off");
        require(s.client.publications.size() == 2 &&
                    s.client.publications.back().topic ==
                        "zigbee2mqtt/living_room/lamp/get",
                "A restored route must use the current topic and permissions");
    }
    s.requireClosed();
}

void checkRejectedRoutes() {
    System s;
    Zigbee2Mqtt manual(s.client);
    expectException<std::invalid_argument>([&] {
        Zigbee2MqttDiscovery rejected(manual, s.manager, s.inventory,
                                      s.registry);
    });
    Zigbee2MqttDiscovery discovery(s.adapter, s.manager, s.inventory,
                                   s.registry);
    expectException<std::logic_error>([&] { s.adapter.activateRoutes({}); });
    s.load(fullCatalog());
    expectException<std::invalid_argument>(
        [&] { s.adapter.activateRoutes({}); });
    std::map<std::string, DeviceId> duplicates;
    for (const auto &candidate : s.catalog.candidates())
        duplicates.emplace(candidate.physical_id, 1);
    expectException<std::invalid_argument>(
        [&] { s.adapter.activateRoutes(duplicates); });
    const auto unsupported = discovery.reconcile();
    require(unsupported.errors.size() == 7 &&
                unsupported.errors.front().state ==
                    DiscoveryState::Registration &&
                !s.adapter.activeDeviceId(lamp) && s.registry.size() == 0,
            "A registration error in the report must leave routes disabled");
    s.factories.add("zigbee", [&](DeviceRecord record) {
        if (record.physical_id == right)
            record.physical_id = left;
        return s.adapter.creator()(record);
    });
    expectException<std::runtime_error>([&] { discovery.reconcile(); });
    require(
        s.registry.size() == 7 && !s.adapter.activeDeviceId(left) &&
            !s.adapter.activeDeviceId(right),
        "A registry key mismatch must prevent activation of the entire table");
    s.requireClosed();
    s.client.requireUnused();
}

} // namespace

int main() {
    checkZigbeeDiscoverySource();
    checkZigbeeRegistration();
    checkPartialRegistration();
    checkRoutes();
    checkRejectedRoutes();
}
