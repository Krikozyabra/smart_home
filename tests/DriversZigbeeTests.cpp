#include "DriversZigbeeClient.h"
#include "TestUtil.h"
#include "devices/PropertyTags.h"
#include "drivers/UniversalDeviceDriver.h"
#include "drivers/Zigbee2Mqtt.h"
#include "drivers/Zigbee2MqttCatalog.h"
#include "execution/CommandDispatcher.h"
#include "mqtt/interfaces/IMqttClient.h"
#include "registry/DeviceRegistry.h"

#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

void checkZigbeeTopics();
void checkZigbeeJson();
void checkZigbeeIdentity();
void checkZigbeeExposes();
void checkZigbeeCommands();
void checkZigbeeTelemetry();
void checkZigbeeReports(const smart_home::mqtt::MqttMessage &bridge);

namespace {
using namespace smart_home;
using namespace smart_home::mqtt;

void checkLocalRead(IMqttClient &client) {
    Zigbee2Mqtt adapter(client);
    const auto creator = adapter.creator();
    const DeviceRecord record{42, "living_room/lamp", "zigbee", "Lamp"};
    auto driver = creator(record);
    require(driver != nullptr, "The Zigbee creator must return a driver");
    auto &lamp = dynamic_cast<UniversalDeviceDriver &>(*driver);
    lamp.addCapability("brightness");

    DeviceRegistry registry;
    registry.add(std::move(driver));
    CommandDispatcher dispatcher(registry);
    const Command read_brightness(record.local_id, "brightness.get", {});

    require(dispatcher.execute(read_brightness) == Value{50},
            "A cold Zigbee driver must return the initial brightness");
    lamp.device().set(props::light::Brightness, 73);
    require(dispatcher.execute(read_brightness) == Value{73},
            "A Zigbee read must return the current local brightness");
}

MqttMessage bridgeMessage() {
    std::ifstream file(ZIGBEE_FIXTURE_DIR "/bridge-devices.json",
                       std::ios::binary);
    require(file.is_open(), "Cannot open the bridge/devices fixture");
    return {"zigbee2mqtt/bridge/devices",
            {std::istreambuf_iterator<char>(file), {}}};
}

void checkBridgeFixture() {
    Zigbee2MqttCatalog catalog;
    require(catalog.update(bridgeMessage()) && catalog.update(bridgeMessage()),
            "The bridge catalog must accept a repeated snapshot");
    const auto &devices = catalog.candidates();
    require(devices.size() == 7,
            "Six devices including two relay channels expected");
    const auto check = [&](std::size_t index, std::string_view key,
                           std::string_view topic_name,
                           std::initializer_list<std::string> ids) {
        const auto &entry = devices[index];
        require(entry.physical_id == key && entry.friendly_name == topic_name &&
                    entry.capabilities.size() == ids.size(),
                "Unexpected candidate for " + std::string(topic_name));
        for (const auto &id : ids)
            require(entry.capabilities.count(id) == 1,
                    "Missing capability " + id);
    };
    check(0, "0x0000000000000001", "living_room/lamp",
          {"on_off", "brightness", "color"});
    check(1, "0x0000000000000002/ep/l1", "hall/relay", {"on_off"});
    check(2, "0x0000000000000002/ep/l2", "hall/relay", {"on_off"});
    check(3, "0x0000000000000003", "bedroom/climate",
          {"temperature", "humidity", "battery"});
    check(4, "0x0000000000000004", "hall/presence", {"presence"});
    check(5, "0x0000000000000005", "hall/door", {"contact"});
    check(6, "0x0000000000000006", "kitchen/plug", {"on_off", "power"});

    const auto &color = devices[0].capabilities.at("color");
    require(color.writable && color.requestable &&
                color.color_modes.size() == 2,
            "The lamp must retain both color representations");
    for (const auto index : {1, 2}) {
        const auto &relay = devices[index].capabilities.at("on_off");
        require(
            relay.writable && relay.requestable &&
                relay.path ==
                    std::vector<std::string>{"state_l" + std::to_string(index)},
            "Each relay channel must retain its exact property");
    }
    const auto &presence = devices[4].capabilities.at("presence");
    require(
        !presence.writable && presence.requestable &&
            presence.path == std::vector<std::string>{"occupancy"} &&
            !devices[5].capabilities.at("contact").requestable,
        "Only presence allows an explicit state request among these sensors");
}

void checkPublicationResults() {
    using Status = MqttOperationStatus;
    using Op = Zigbee2MqttOperation;
    test::ZigbeeClient client;
    Zigbee2MqttCatalog catalog;
    require(catalog.update(bridgeMessage()), "Expected a usable catalog");
    Zigbee2Mqtt adapter(client, catalog);
    auto lamp = adapter.creator()({17, "0x0000000000000001", "zigbee", "Lamp"});
    dynamic_cast<UniversalDeviceDriver &>(*lamp).addCapability("brightness");
    auto relay =
        adapter.creator()({42, "0x0000000000000002/ep/l2", "zigbee", "Relay"});
    dynamic_cast<UniversalDeviceDriver &>(*relay).addCapability("on_off");

    const auto failure = [](int code, auto action) {
        try {
            action();
        } catch (const MqttException &error) {
            require(error.errorCode() == code,
                    "Driver replaced the MQTT error");
            return;
        }
        throw std::runtime_error("MQTT publication should have failed");
    };
    client.connected = false;
    failure(1, [&] { lamp->writeCapability("brightness", 75); });
    require(adapter.pollCompletions().empty() && client.waits.empty(),
            "An immediate failure must leave no token behind");
    client.connected = true;
    client.limit = 1;
    lamp->writeCapability("brightness", 75);
    failure(2, [&] { adapter.requestState(*relay, "on_off"); });
    require(adapter.pollCompletions().empty() &&
                client.waits == std::vector<MqttDeliveryToken>{1},
            "A full client must leave only the real pending operation");
    client.operations.at(1) = Status::Completed;
    const auto first = adapter.pollCompletions();
    require(first.size() == 1 && first.front().token == 1 &&
                first.front().local_id == 17 &&
                first.front().capability_id == "brightness" &&
                first.front().operation == Op::Set &&
                first.front().status == Status::Completed &&
                client.operations.empty() &&
                lamp->device().get(props::light::Brightness) == 50,
            "Final PUBACK must release its slot without a new command or a RAM "
            "write");
    adapter.requestState(*relay, "on_off");
    client.limit = 4;
    lamp->writeCapability("brightness", 42);
    relay->writeCapability("on_off", true);
    adapter.requestState(*lamp, "brightness");
    client.operations.at(2) = Status::Cancelled;
    client.operations.at(4) = Status::Rejected;
    client.operations.erase(5);
    lamp.reset();
    relay.reset();
    client.fail_wait = 3;
    failure(3, [&] { adapter.pollCompletions(); });
    client.fail_wait.reset();
    client.waits.clear();
    const auto results = adapter.pollCompletions();
    require(
        client.waits == std::vector<MqttDeliveryToken>{3, 4, 5} &&
            results.size() == 3 && results[0].token == 2 &&
            results[0].local_id == 42 && results[0].capability_id == "on_off" &&
            results[0].operation == Op::RequestState &&
            results[0].status == Status::Cancelled && results[1].token == 4 &&
            results[1].status == Status::Rejected && results[2].token == 5 &&
            results[2].status == Status::Unknown && results[2].local_id == 17,
        "Terminal failures must retain publication identity after driver "
        "destruction");
    client.waits.clear();
    client.operations.at(3) = Status::Completed;
    const auto last = adapter.pollCompletions();
    require(last.size() == 1 && last.front().token == 3 &&
                last.front().status == Status::Completed &&
                adapter.pollCompletions().empty() &&
                client.waits == std::vector<MqttDeliveryToken>{3},
            "Only the pending token may be polled again");
}
} // namespace

int main() {
    test::ZigbeeClient client;
    client.connected = false;
    checkLocalRead(client);
    client.requireUnused();
    checkZigbeeTopics();
    checkZigbeeJson();
    checkZigbeeIdentity();
    checkZigbeeExposes();
    checkBridgeFixture();
    checkZigbeeCommands();
    checkZigbeeTelemetry();
    checkZigbeeReports(bridgeMessage());
    checkPublicationResults();
}
