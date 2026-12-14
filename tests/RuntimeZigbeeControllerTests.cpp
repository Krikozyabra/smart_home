#include "DeviceController.h"
#include "DriversZigbeeClient.h"
#include "PersistenceTestSupport.h"
#include "cli/StreamCliSink.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <cstdlib>
#include <iostream>
#include <sstream>

namespace {
using namespace smart_home;
using namespace smart_home::runtime;
namespace fs = std::filesystem;

constexpr auto lamp_key = "0x0000000000000001";
constexpr auto relay_key = "0x0000000000000002/ep/l2";
constexpr auto lamp_topic = "zigbee2mqtt/living_room/lamp";
constexpr auto renamed_topic = "zigbee2mqtt/living_room/renamed";
constexpr auto catalog_topic = "zigbee2mqtt/bridge/devices";

mqtt::MqttMessage message(std::string_view topic, std::string_view payload,
                          bool retained = false) {
    return {std::string(topic),
            {payload.begin(), payload.end()},
            mqtt::MqttQoS::AtLeastOnce,
            retained};
}

void replace(std::string &text, std::string_view before,
             std::string_view after) {
    const auto position = text.find(before);
    require(position != std::string::npos, "Expected catalog fixture field");
    text.replace(position, before.size(), after);
}

struct Output {
    std::ostringstream lines, errors;
    cli::StreamCliSink sink{lines, errors};
};

void collectSave(RuntimeStore &store, Output &output, bool success = true) {
    require(persistence_test::ready(store.worker()), "Save result unavailable");
    const auto results = store.worker().collectResults();
    require(results.size() == 1 && results[0].revision == store.revision() &&
                results[0].success == success,
            "Expected one save result for the current revision");
    store.acknowledge(results[0], output.sink);
}

void checkBrightness(DeviceController &controller, DeviceId lamp, int value) {
    Output output;
    controller.device(lamp, {"brightness.get", OperationType::Read, {}},
                      output.sink);
    require(output.lines.str() ==
                    "Device " + std::to_string(lamp) +
                        " brightness.get: " + std::to_string(value) + '\n' &&
                output.errors.str().empty(),
            "Unexpected local Zigbee brightness: " + output.lines.str());
}

void checkAcceptedCommands(DeviceController &controller, RuntimeStore &store,
                           DeviceId lamp, test::ZigbeeClient &client,
                           Zigbee2Mqtt &adapter, Output &output) {
    const auto revision = store.revision();
    controller.device(lamp, {"brightness.set", OperationType::Write, {75}},
                      output.sink);
    const auto &publication = client.publications.at(0);
    require(client.publications.size() == 1 &&
                publication.topic == std::string(lamp_topic) + "/set" &&
                std::string(publication.payload.begin(),
                            publication.payload.end()) ==
                    R"({"brightness":191})" &&
                output.lines.str().find(
                    "brightness.set: accepted for MQTT publication") !=
                    std::string::npos,
            "Console must distinguish a queued set from a local write");
    checkBrightness(controller, lamp, 50);
    client.operations.at(1) = mqtt::MqttOperationStatus::Completed;
    const auto completed = adapter.pollCompletions();
    require(completed.size() == 1 && completed.front().local_id == lamp &&
                completed.front().status ==
                    mqtt::MqttOperationStatus::Completed &&
                store.revision() == revision && store.worker().reserve(),
            "PUBACK must not save or change local state");
    checkBrightness(controller, lamp, 50);
    controller.requestZigbeeState(lamp, "brightness");
    require(client.publications.size() == 2 &&
                client.publications.back().topic ==
                    std::string(lamp_topic) + "/get",
            "Explicit Zigbee GET must use the active route");
}

DeviceRecord connectedSession(const persistence::PersistenceConfig &config,
                              const fs::path &control) {
    test::ZigbeeClient client;
    Zigbee2MqttCatalog catalog;
    Zigbee2Mqtt adapter(client, catalog);
    RuntimeStore store(config);
    events::EventBus bus;
    DeviceController controller(store, bus, &adapter, true);
    Output output;
    std::size_t events = 0;
    const auto subscription =
        bus.subscribe<HomeChangedEvent>([&](const auto &) { ++events; });

    controller.scan(output.sink);
    require(
        store.inventory().getAll().size() == 3 && events == 1 &&
            output.errors.str().find(
                "Zigbee2MQTT catalog is not available yet") !=
                std::string::npos,
        "Scan must report the waiting source and discover simulated devices");
    collectSave(store, output);
    auto devices = persistence_test::readFile(fs::path(ZIGBEE_FIXTURE_DIR) /
                                              "bridge-devices.json");
    require(catalog.update(message(catalog_topic, devices)),
            "Cannot load test catalog");
    const auto initial = store.revision();
    {
        auto slot = store.worker().reserve();
        require(slot && !controller.reconcileZigbee(output.sink) &&
                    store.inventory().getAll().size() == 3 &&
                    store.revision() == initial && events == 1,
                "A busy queue must defer the complete catalog reconciliation");
    }
    require(controller.reconcileZigbee(output.sink) &&
                store.inventory().getAll().size() == 10 && events == 2 &&
                store.revision() == initial + 1,
            "Expected one topology change for the complete catalog");
    const auto lamp =
        store.inventory().findByPhysicalId(lamp_key, "zigbee").value();
    const auto relay =
        store.inventory().findByPhysicalId(relay_key, "zigbee").value();
    require(store.graph().getDeviceRoom(lamp.local_id)->id == "living_room" &&
                store.graph().getDeviceRoom(relay.local_id)->id ==
                    "living_room",
            "Runtime must assign discovered lights and switches to a room");
    collectSave(store, output);
    controller.scan(output.sink);
    require(events == 2 && store.revision() == initial + 1 &&
                store.worker().reserve(),
            "A repeated explicit scan must keep the inventory and snapshot "
            "unchanged");

    Output show;
    controller.show(lamp.local_id, show.sink);
    require(show.lines.str().find("brightness.set") != std::string::npos &&
                show.lines.str().find("Operations:") != std::string::npos,
            "Show must list an active write operation");
    checkAcceptedCommands(controller, store, lamp.local_id, client, adapter,
                          output);
    require(events == 2, "Accepting a publication must not change the home");

    const std::vector<mqtt::MqttMessage> reports{
        message(lamp_topic, R"({"brightness":191})"),
        message("zigbee2mqtt/hall/relay",
                R"({"state_l1":"ON","state_l2":"ON"})")};
    std::size_t accepted = 0;
    const auto receive = [&](const Zigbee2MqttUpdate &) { ++accepted; };
    {
        auto slot = store.worker().reserve();
        require(
            slot && !controller.applyZigbee(reports, output.sink, receive) &&
                accepted == 0 && events == 2 && store.revision() == initial + 1,
            "A busy queue must defer the complete report batch");
        checkBrightness(controller, lamp.local_id, 50);
    }
    require(
        controller.applyZigbee(reports, output.sink, receive) &&
            accepted == 3 && events == 3 && store.revision() == initial + 2,
        "One telemetry batch must notify and save once across all channels");
    checkBrightness(controller, lamp.local_id, 75);
    collectSave(store, output);
    require(controller.applyZigbee(reports, output.sink, receive) &&
                accepted == 6 && events == 3 &&
                store.revision() == initial + 2 && store.worker().reserve(),
            "Repeating unchanged reports must not queue another snapshot");

    Output mixed;
    controller.group("living_room", "light",
                     {"brightness.set", OperationType::Write, {50}},
                     mixed.sink);
    require(mixed.lines.str().find("Device 1 brightness.set: applied") !=
                    std::string::npos &&
                mixed.lines.str().find(
                    "Device " + std::to_string(lamp.local_id) +
                    " brightness.set: accepted for MQTT publication") !=
                    std::string::npos &&
                mixed.errors.str().find(
                    "Device " + std::to_string(relay.local_id) + " error:") !=
                    std::string::npos &&
                events == 3 && store.worker().reserve(),
            "One console group must report local success, MQTT acceptance and "
            "a target refusal");
    checkBrightness(controller, lamp.local_id, 75);

    replace(devices, "living_room/lamp", "living_room/renamed");
    require(catalog.update(message(catalog_topic, devices)) &&
                controller.reconcileZigbee(output.sink) &&
                store.worker().reserve() && events == 3 &&
                store.revision() == initial + 2,
            "Changing only the route must not queue another snapshot");
    controller.device(lamp.local_id,
                      {"brightness.set", OperationType::Write, {75}},
                      output.sink);
    require(client.publications.size() == 4 &&
                client.publications.back().topic ==
                    std::string(renamed_topic) + "/set",
            "Existing device ID must use the new route");
    replace(devices, R"("property": "brightness", "access": 7)",
            R"("property": "brightness", "access": 5)");
    require(catalog.update(message(catalog_topic, devices)) &&
                controller.reconcileZigbee(output.sink) &&
                store.worker().reserve() && events == 3 &&
                store.revision() == initial + 2,
            "Changing only permissions must not queue another snapshot");
    Output read_only;
    controller.show(lamp.local_id, read_only.sink);
    require(read_only.lines.str().find("brightness.get") != std::string::npos &&
                read_only.lines.str().find("brightness.set") ==
                    std::string::npos &&
                read_only.lines.str().find("on_off.set") != std::string::npos,
            "Show must intersect the current permissions with registered "
            "operations");
    controller.group("living_room", "light",
                     {"brightness.set", OperationType::Write, {64}},
                     read_only.sink);
    require(read_only.lines.str().find("Device 1 brightness.set: applied") !=
                    std::string::npos &&
                read_only.errors.str().find(
                    "Device " + std::to_string(lamp.local_id) + " error:") !=
                    std::string::npos &&
                client.publications.size() == 4 && events == 4,
            "A mixed group must preserve local successes and report each "
            "immediate refusal");
    collectSave(store, output);

    const auto next = store.revision() + 1;
    const auto prepare_failure =
        control / ("prepare-" + std::to_string(next) + ".fail");
    persistence_test::writeFile(prepare_failure, "");
    require(
        controller.applyZigbee(
            {message(renamed_topic, R"({"brightness":230})")}, output.sink) &&
            output.lines.str().find("Save preparation failed") !=
                std::string::npos &&
            store.revision() == next && events == 5,
        "A failed snapshot preparation must report and retain applied "
        "telemetry");
    checkBrightness(controller, lamp.local_id, 91);
    fs::remove(prepare_failure);

    const auto commit_failure =
        control / ("before-current-" + std::to_string(next) + ".fail");
    persistence_test::writeFile(commit_failure, "");
    controller.save(output.sink);
    collectSave(store, output, false);
    require(output.lines.str().find("Save failed for revision") !=
                std::string::npos,
            "A failed commit must report the pending RAM state");
    checkBrightness(controller, lamp.local_id, 91);
    fs::remove(commit_failure);
    controller.save(output.sink);
    collectSave(store, output);
    require(
        store.inventory().findByPhysicalId(lamp_key, "zigbee") == lamp,
        "Catalog changes must preserve the stored device identity and name");
    store.worker().stop();
    require(store.close(true, output.sink),
            "Could not close the committed session");
    return lamp;
}

void offlineSession(const persistence::PersistenceConfig &config,
                    const DeviceRecord &lamp) {
    test::ZigbeeClient client;
    client.connected = false;
    Zigbee2MqttCatalog catalog;
    Zigbee2Mqtt adapter(client, catalog);
    RuntimeStore store(config);
    events::EventBus bus;
    DeviceController controller(store, bus, &adapter);
    Output output;
    controller.scan(output.sink);
    controller.show(lamp.local_id, output.sink);
    checkBrightness(controller, lamp.local_id, 91);
    controller.device(lamp.local_id,
                      {"brightness.set", OperationType::Write, {75}},
                      output.sink);
    controller.device(1, {"brightness.get", OperationType::Read, {}},
                      output.sink);
    require(
        output.lines.str().find("Scan: 3 processed, 0 errors") !=
                std::string::npos &&
            output.lines.str().find("brightness.get") != std::string::npos &&
            output.lines.str().find("brightness.set") == std::string::npos &&
            output.lines.str().find("Device 1 brightness.get: 64") !=
                std::string::npos &&
            output.errors.str().find("route unavailable") !=
                std::string::npos &&
            store.inventory().findByPhysicalId(lamp_key, "zigbee") == lamp &&
            store.graph().getDeviceRoom(lamp.local_id)->id == "living_room",
        "Offline restoration must preserve the saved identity, room, values "
        "and simulated commands");
    client.requireUnused();
}

void partialReconciliation(const persistence::PersistenceConfig &config) {
    test::ZigbeeClient client;
    Zigbee2MqttCatalog catalog;
    Zigbee2Mqtt adapter(client, catalog);
    RuntimeStore store(config);
    events::EventBus bus;
    DeviceController controller(store, bus, &adapter, true);
    Output output;
    controller.scan(output.sink);
    collectSave(store, output);

    std::string devices = R"([
      {"ieee_address":"0x0000000000000001","friendly_name":"living_room/lamp",
       "type":"Router","supported":true,"interview_state":"SUCCESSFUL",
       "definition":{"exposes":[{"type":"numeric","name":"brightness",
                         "property":"brightness","access":7}]}}
    ])";
    require(catalog.update(message(catalog_topic, devices)) &&
                controller.reconcileZigbee(output.sink),
            "Initial light registration failed");
    const auto lamp =
        store.inventory().findByPhysicalId(lamp_key, "zigbee").value();
    collectSave(store, output);

    // Simulate a graph failure between adding a property and linking it.
    require(store.graph().deleteAbility("contact"),
            "Cannot model graph failure");
    replace(devices, R"("access":7})", R"("access":7},
      {"type":"binary","name":"contact","property":"contact","access":1,
       "value_on":false,"value_off":true})");
    require(catalog.update(message(catalog_topic, devices)) &&
                catalog.candidates().at(0).capabilities.count("contact") == 1,
            "Cannot add contact capability");
    const auto revision = store.revision();
    unsigned changes = 0;
    const auto subscription =
        bus.subscribe<HomeChangedEvent>([&](const auto &) { ++changes; });
    expectException<std::runtime_error>(
        [&] { controller.reconcileZigbee(output.sink); });
    require(changes == 1 && store.revision() == revision + 1 &&
                !adapter.activeDeviceId(lamp_key) &&
                output.lines.str().find("Save preparation failed") !=
                    std::string::npos,
            "Partial topology changes must retain RAM state and suspend every "
            "route");
    checkBrightness(controller, lamp.local_id, 50);

    store.graph().addAbility({"contact", "Контакт", "security"});
    require(controller.reconcileZigbee(output.sink) && changes == 2 &&
                adapter.activeDeviceId(lamp_key) == lamp.local_id &&
                store.inventory().findByPhysicalId(lamp_key, "zigbee") ==
                    lamp &&
                store.graph().getDeviceDetails(lamp.local_id)->ability_ids ==
                    std::vector<std::string>{"brightness", "contact"},
            "A successful retry must finish the missing link and preserve the "
            "device ID");
    collectSave(store, output);
}
} // namespace

int main() {
    try {
        persistence_test::Directory disk, ram("/dev/shm"), control;
        require(::setenv("SMART_HOME_RUNTIME_TEST_CONTROL",
                         control.path.c_str(), 1) == 0,
                "Cannot configure test fault injection");
        const persistence::PersistenceConfig config{disk.path / "state",
                                                    ram.path, 1};
        const auto lamp = connectedSession(config, control.path);
        offlineSession(config, lamp);
        partialReconciliation({disk.path / "partial", ram.path, 1});
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
