#include "DriversZigbeeClient.h"
#include "TestUtil.h"
#include "Zigbee2MqttJson.h"
#include "drivers/UniversalDeviceDriver.h"
#include "drivers/Zigbee2Mqtt.h"
#include "drivers/Zigbee2MqttCatalog.h"
#include "execution/CommandDispatcher.h"
#include "registry/DeviceRegistry.h"

#include <fstream>
#include <initializer_list>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {
using namespace smart_home;
using smart_home::test::ZigbeeClient;

constexpr std::string_view catalog_topic = "home/zigbee/bridge/devices";

mqtt::MqttMessage message(std::string_view topic, std::string_view payload) {
    return {std::string(topic), {payload.begin(), payload.end()}};
}

Zigbee2MqttConfig nestedConfig() {
    Zigbee2MqttConfig config;
    config.base_topic = "home/zigbee";
    return config;
}

UniversalDeviceDriver &
addDriver(Zigbee2Mqtt &adapter, DeviceRegistry &registry,
          const DeviceRecord &record,
          std::initializer_list<std::string> capabilities) {
    auto driver = adapter.creator()(record);
    require(driver != nullptr, "The Zigbee creator must return a driver");
    auto &result = dynamic_cast<UniversalDeviceDriver &>(*driver);
    for (const auto &capability : capabilities)
        result.addCapability(capability);
    registry.add(std::move(driver));
    return result;
}

void checkPublication(const ZigbeeClient &client, std::size_t index,
                      std::string_view topic, std::string_view payload) {
    require(client.publications.size() == index + 1,
            "Each accepted command must submit one MQTT publication");
    const auto &sent = client.publications[index];
    require(sent.topic == topic && sent.qos == mqtt::MqttQoS::AtLeastOnce &&
                !sent.retain,
            "Unexpected topic, QoS or retain for " + std::string(topic));

    const auto expected_message = message(topic, payload);
    const auto expected = zigbee2mqtt::parseJson(expected_message.payload,
                                                 json_type_object, 4096, 32);
    const auto actual =
        zigbee2mqtt::parseJson(sent.payload, json_type_object, 4096, 32);
    require(expected && actual &&
                json_object_equal(actual.get(), expected.get()),
            "Unexpected JSON payload on " + std::string(topic) + ": " +
                std::string(sent.payload.begin(), sent.payload.end()));
}

std::string catalogFixture() {
    std::ifstream file(ZIGBEE_FIXTURE_DIR "/bridge-devices.json");
    require(file.is_open(), "The bridge/devices fixture must be readable");
    return {std::istreambuf_iterator<char>(file),
            std::istreambuf_iterator<char>()};
}

void checkDynamicRoutes() {
    ZigbeeClient client;
    Zigbee2MqttCatalog catalog(nestedConfig());
    Zigbee2Mqtt adapter(client, catalog);
    DeviceRegistry registry;
    const DeviceRecord lamp{12, "0x0000000000000001", "zigbee", "My lamp"};
    const DeviceRecord relay{32, "0x0000000000000002/ep/l2", "zigbee", "Relay"};
    auto &lamp_driver = addDriver(adapter, registry, lamp, {"on_off", "color"});
    addDriver(adapter, registry, relay, {"on_off"});
    CommandDispatcher dispatcher(registry);
    const Command switch_lamp{lamp.local_id, "on_off.set", {true}};
    const Command read_brightness{lamp.local_id, "brightness.get", {}};

    expectException<std::runtime_error>(
        [&] { dispatcher.execute(switch_lamp); });
    expectException<std::runtime_error>(
        [&] { adapter.requestState(lamp_driver, "on_off"); });
    require(client.publications.empty(),
            "A driver created before the catalog must wait for a route");

    auto payload = catalogFixture();
    require(catalog.update(message(catalog_topic, payload)),
            "The catalog must install routes for existing drivers");
    expectException<std::invalid_argument>(
        [&] { adapter.requestState(lamp_driver, "brightness"); });
    require(client.publications.empty(),
            "A route cannot request an unregistered local capability");
    lamp_driver.addCapability("brightness");
    require(!dispatcher.execute(switch_lamp),
            "A Zigbee write returns no value");
    checkPublication(client, 0, "home/zigbee/living_room/lamp/set",
                     R"({"state":"ON"})");
    require(!dispatcher.execute({lamp.local_id, "brightness.set", {75}}),
            "A brightness write returns no value");
    checkPublication(client, 1, "home/zigbee/living_room/lamp/set",
                     R"({"brightness":191})");
    require(
        !dispatcher.execute({lamp.local_id, "color.set", {Color{12, 34, 56}}}),
        "An RGB write returns no value");
    checkPublication(client, 2, "home/zigbee/living_room/lamp/set",
                     R"({"color":{"r":12,"g":34,"b":56}})");
    require(!dispatcher.execute({relay.local_id, "on_off.set", {true}}),
            "A channel write returns no value");
    checkPublication(client, 3, "home/zigbee/hall/relay/set",
                     R"({"state_l2":"ON"})");
    adapter.requestState(lamp_driver, "brightness");
    checkPublication(client, 4, "home/zigbee/living_room/lamp/get",
                     R"({"brightness":""})");

    require(dispatcher.execute({lamp.local_id, "on_off.get", {}}) ==
                    Value{false} &&
                dispatcher.execute(read_brightness) == Value{50} &&
                dispatcher.execute({lamp.local_id, "color.get", {}}) ==
                    Value{Color{255, 255, 255}} &&
                dispatcher.execute({relay.local_id, "on_off.get", {}}) ==
                    Value{false},
            "Sending commands must leave the reported state unchanged");

    const std::string original_name = "living_room/lamp";
    const auto name = payload.find(original_name);
    require(name != std::string::npos,
            "The fixture must contain the lamp to rename");
    payload.replace(name, original_name.size(), "new/room/renamed_lamp");
    require(catalog.update(message(catalog_topic, payload)),
            "The updated catalog must contain the renamed lamp");
    require(!dispatcher.execute({lamp.local_id, "on_off.set", {false}}),
            "The existing driver must be usable after a rename");
    checkPublication(client, 5, "home/zigbee/new/room/renamed_lamp/set",
                     R"({"state":"OFF"})");
    adapter.requestState(lamp_driver, "brightness");
    checkPublication(client, 6, "home/zigbee/new/room/renamed_lamp/get",
                     R"({"brightness":""})");
    require(registry.find(lamp.local_id) == &lamp_driver &&
                lamp_driver.device().getName() == lamp.name,
            "Renaming the MQTT route must preserve the local driver and name");

    require(!catalog.update(message(catalog_topic, "[")),
            "An invalid snapshot must suspend the route");
    expectException<std::runtime_error>(
        [&] { dispatcher.execute(switch_lamp); });
    require(catalog.update(message(catalog_topic, "[]")),
            "An empty catalog must remove the route");
    expectException<std::runtime_error>(
        [&] { dispatcher.execute(switch_lamp); });
    expectException<std::runtime_error>(
        [&] { adapter.requestState(lamp_driver, "brightness"); });
    client.connected = false;
    require(
        dispatcher.execute(read_brightness) == Value{50} &&
            client.publications.size() == 7,
        "An absent route and an offline client must still allow local reads");
}

std::string colorCatalog(int xy_mask, int hs_mask) {
    return R"([{
        "ieee_address":"0x000000000000000a","friendly_name":"lab/panel",
        "type":"Router","supported":true,"interview_state":"SUCCESSFUL",
        "definition":{"exposes":[{"type":"light","features":[
            {"type":"composite","name":"panel","property":"panel\\root","features":[
                {"type":"binary","name":"state","property":"read_only","access":1,
                 "value_on":"ON","value_off":"OFF"},
                {"type":"numeric","name":"brightness","property":"level\"pct","access":7},
                {"type":"composite","name":"color_xy","property":"colors\"live\\","access":)" +
           std::to_string(xy_mask) + R"(,"features":[
                    {"type":"numeric","name":"x","property":"cie.x\"","access":7},
                    {"type":"numeric","name":"y","property":"cie\\y","access":7}
                ]},
                {"type":"composite","name":"color_hs","property":"colors\"live\\","access":)" +
           std::to_string(hs_mask) + R"(,"features":[
                    {"type":"numeric","name":"hue","property":"angle\"deg","access":7},
                    {"type":"numeric","name":"saturation","property":"sat\\pct","access":7}
                ]}
            ]}
        ]}]
    }}])";
}

void checkNestedCommandsAndPermissions() {
    ZigbeeClient client;
    Zigbee2MqttCatalog catalog(nestedConfig());
    Zigbee2Mqtt adapter(client, catalog);
    DeviceRegistry registry;
    const DeviceRecord panel{18, "0x000000000000000a", "zigbee", "Panel"};
    auto &driver = addDriver(adapter, registry, panel, {"brightness", "color"});
    CommandDispatcher dispatcher(registry);
    const Command write_color{panel.local_id, "color.set", {Color{3, 2, 1}}};

    require(catalog.update(message(catalog_topic, colorCatalog(5, 7))),
            "Both representations must be present in the catalog");
    require(!dispatcher.execute({panel.local_id, "brightness.set", {75}}),
            "Writing through a nested numeric path must succeed");
    checkPublication(client, 0, "home/zigbee/lab/panel/set",
                     R"({"panel\\root":{"level\"pct":191}})");
    adapter.requestState(driver, "brightness");
    checkPublication(client, 1, "home/zigbee/lab/panel/get",
                     R"({"panel\\root":{"level\"pct":""}})");
    adapter.requestState(driver, "color");
    checkPublication(
        client, 2, "home/zigbee/lab/panel/get",
        R"({"panel\\root":{"colors\"live\\":{"cie.x\"":"","cie\\y":""}}})");
    require(!dispatcher.execute(write_color),
            "Writable HS must allow RGB even when preferred XY is read-only");
    checkPublication(
        client, 3, "home/zigbee/lab/panel/set",
        R"({"panel\\root":{"colors\"live\\":{"r":3,"g":2,"b":1}}})");

    require(
        catalog.update(message(catalog_topic, colorCatalog(3, 5))),
        "The catalog must allow permission changes without replacing drivers");
    adapter.requestState(driver, "color");
    checkPublication(
        client, 4, "home/zigbee/lab/panel/get",
        R"({"panel\\root":{"colors\"live\\":{"angle\"deg":"","sat\\pct":""}}})");

    require(
        catalog.update(message(catalog_topic, colorCatalog(1, 1))),
        "A color that reports state without GET or SET must remain readable");
    expectException<std::invalid_argument>(
        [&] { dispatcher.execute(write_color); });
    expectException<std::invalid_argument>(
        [&] { driver.writeCapability("color", Color{3, 2, 1}); });
    expectException<std::invalid_argument>(
        [&] { adapter.requestState(driver, "color"); });

    std::size_t handled = 0;
    driver.addCapability(
        "on_off", [&](const std::string &id, const Value &value) {
            require(id == "on_off" && value == Value{true},
                    "The explicit handler must receive the validated write");
            ++handled;
        });
    require(!dispatcher.execute({panel.local_id, "on_off.set", {true}}) &&
                handled == 1 && client.publications.size() == 5,
            "The explicit handler must take priority over Zigbee transport");
    client.connected = false;
    require(
        dispatcher.execute({panel.local_id, "color.get", {}}) ==
                Value{Color{255, 255, 255}} &&
            client.publications.size() == 5,
        "Local color reading must work with read-only rights and no broker");

    client.connected = true;
    require(catalog.update(message(catalog_topic, colorCatalog(0, 0))),
            "The bridge can remove a field while retaining the device route");
    expectException<std::runtime_error>(
        [&] { dispatcher.execute(write_color); });
    expectException<std::runtime_error>(
        [&] { adapter.requestState(driver, "color"); });
    require(client.publications.size() == 5,
            "A removed field must stop accepting writes and requests");
}

void checkManualCommands() {
    ZigbeeClient client;
    Zigbee2Mqtt adapter(client);
    DeviceRegistry registry;
    const DeviceRecord record{20, "manual/nested/lamp", "zigbee",
                              "Manual lamp"};
    auto &driver = addDriver(adapter, registry, record, {"brightness"});
    CommandDispatcher dispatcher(registry);

    require(!dispatcher.execute({record.local_id, "brightness.set", {75}}),
            "An unbound manual driver must still submit writes");
    checkPublication(client, 0, "zigbee2mqtt/manual/nested/lamp/set",
                     R"({"brightness":191})");
    const Command read{record.local_id, "brightness.get", {}};
    expectException<std::invalid_argument>(
        [&] { adapter.requestState(driver, "brightness"); });
    client.connected = false;
    require(dispatcher.execute(read) == Value{50},
            "A manual write must still leave local state untouched");
    require(
        adapter.applyTelemetry(driver, message("zigbee2mqtt/manual/nested/lamp",
                                               R"({"brightness":191})")) &&
            dispatcher.execute(read) == Value{75} &&
            client.publications.size() == 1,
        "Manual telemetry must update offline reads without publishing /get");
}
} // namespace

void checkZigbeeCommands() {
    checkDynamicRoutes();
    checkNestedCommandsAndPermissions();
    checkManualCommands();
}
