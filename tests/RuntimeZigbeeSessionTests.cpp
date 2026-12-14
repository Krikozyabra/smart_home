#include "DeviceController.h"
#include "DriversZigbeeClient.h"
#include "PersistenceTestSupport.h"
#include "ZigbeeRuntime.h"
#include "cli/StreamCliSink.h"
#include "logging/Logging.h"
#include <algorithm>
#include <iostream>
#include <sstream>

namespace {
using namespace smart_home;
using namespace smart_home::runtime;
using namespace smart_home::mqtt;
using namespace std::chrono_literals;
using Status = MqttOperationStatus;

constexpr auto lamp = "living_room/lamp";
constexpr auto online = R"({"state":"online"})";
constexpr auto offline = R"({"state":"offline"})";
constexpr auto brightness = R"({"brightness":191})";

struct Client final : test::ZigbeeClient {
    MqttConnectionId id = 1;
    MqttOperationResult sub;
    std::uint64_t drops = 0;
    std::size_t subscriptions = 0;
    std::deque<MqttMessage> input;
    bool waiting = false;
    bool reconnect_on_read = false;

    MqttConnectionSnapshot connectionSnapshot() const noexcept override {
        return {state(), id};
    }
    MqttSubscriptionSnapshot
    subscriptionSnapshot(std::string_view) const noexcept override {
        return {id, sub};
    }
    MqttDeliveryToken subscribeInConnection(MqttConnectionId expected,
                                            std::string_view filter,
                                            MqttQoS qos) override {
        require(!waiting && expected == id && filter == "zigbee2mqtt/#" &&
                    qos == MqttQoS::AtLeastOnce,
                "Incorrect subscription or lost SUBACK token");
        ++subscriptions;
        waiting = true;
        sub = {Status::Pending};
        return 10000;
    }
    MqttOperationResult
    waitForOperation(MqttDeliveryToken token,
                     std::chrono::milliseconds timeout) override {
        if (token != 10000)
            return ZigbeeClient::waitForOperation(token, timeout);
        require(waiting && timeout == 0ms, "Repeated or blocking SUBACK wait");
        waiting = sub.status == Status::Pending;
        return sub;
    }
    MqttDeliveryToken
    publishInConnection(MqttConnectionId expected, std::string_view topic,
                        const std::vector<std::uint8_t> &payload, MqttQoS qos,
                        bool retain) override {
        require(expected == id && sub.status == Status::Completed,
                "Stale publication");
        return publish(topic, payload, qos, retain);
    }
    void send(const std::string &suffix, std::string_view body,
              bool retained = false) {
        input.push_back({"zigbee2mqtt/" + suffix,
                         {body.begin(), body.end()},
                         MqttQoS::AtLeastOnce,
                         retained,
                         id});
    }
    bool tryRead(MqttMessage &out) override {
        if (input.empty())
            return false;
        if (reconnect_on_read) {
            ++id;
            reconnect_on_read = false;
        }
        out = std::move(input.front());
        input.pop_front();
        return true;
    }
    std::uint64_t droppedMessages() const noexcept override { return drops; }
    void disconnect() noexcept override {
        connected = false;
        if (waiting)
            sub = {Status::Cancelled};
        for (auto &[token, status] : operations)
            if (status == Status::Pending)
                status = Status::Cancelled;
    }
};

void testSession() {
    persistence_test::Directory disk, ram("/dev/shm");
    logging::Config log;
    log.file_path = (disk.path / "diagnostics.log").string();
    logging::Session session(log);
    ZigbeeSettings config;
    config.mqtt.host = "private-broker";
    config.mqtt.password = "private-password";
    config.mqtt.username = "private-user";
    config.mqtt.connectTimeout = 1s;
    config.mqtt.receiveQueueCapacity = 3;
    config.bridge.messages_per_tick = 2;
    config.mqtt.receiveQueueBytes = 140000;
    config.bridge.max_catalog_bytes = 8192;
    config.bridge.max_state_bytes = 64000;
    config.mqtt.validate();
    validateConfig(config.bridge, config.mqtt);
    Client client;
    ZigbeeRuntime runtime(client, config, {});
    events::EventBus bus;
    RuntimeStore store({disk.path / "state", ram.path, 1});
    DeviceController controller(store, bus, &runtime.adapter(), true);
    std::ostringstream out, err;
    cli::StreamCliSink output(out, err);
    const auto diagnostics = [&] {
        logging::flush();
        return err.str() + persistence_test::readFile(log.file_path);
    };
    auto now = ZigbeeRuntime::Clock::now();
    auto tick = [&](auto delta) {
        now += delta;
        runtime.tick(controller, output, now);
    };
    auto collect = [&] {
        require(persistence_test::ready(store.worker()), "Missing snapshot");
        const auto results = store.worker().collectResults();
        require(results.size() == 1 && results[0].success,
                "Expected exactly one snapshot");
        store.acknowledge(results[0], output);
    };
    const auto catalog = persistence_test::readFile(
        std::filesystem::path(ZIGBEE_FIXTURE_DIR) / "bridge-devices.json");
    client.send(lamp, R"({"brightness":127})");
    client.send(lamp, brightness);
    client.send("bridge/devices", catalog);
    client.send("bridge/state", online);
    tick(0ms);
    require(client.input.size() == 2 && client.subscriptions == 1,
            "Unbounded receive");
    tick(1500ms);
    require(store.inventory().getAll().empty() && client.publications.empty() &&
                diagnostics().find("waiting for SUBACK") != std::string::npos,
            "Missing SUBACK gate");
    client.sub = {Status::Completed, 0};
    tick(10ms);
    require(!client.waiting &&
                diagnostics().find("QoS reduced") != std::string::npos,
            "Missing downgraded QoS");
    const auto id = store.inventory()
                        .findByPhysicalId("0x0000000000000001", "zigbee")
                        ->local_id;
    auto check = [&](int level) {
        std::ostringstream lines;
        cli::StreamCliSink sink(lines, err);
        controller.device(id, {"brightness.get", OperationType::Read, {}},
                          sink);
        require(lines.str().find("brightness.get: " + std::to_string(level) +
                                 "\n") != std::string::npos,
                "Unexpected brightness " + lines.str());
    };
    auto write = [&](bool expected) {
        const auto count = client.publications.size();
        controller.device(id, {"brightness.set", OperationType::Write, {60}},
                          output);
        require(client.publications.size() == count + expected,
                "Unexpected write result");
    };
    check(50);
    collect(); // A slot was occupied by reconciliation, both reports still
               // wait.
    tick(10ms);
    collect();
    check(75);
    require(client.publications.size() == 1, "Missing first GET");
    for (int i = 0; i < 10; ++i) {
        const auto n = client.publications.size();
        tick(25ms);
        require(client.publications.size() == n + ((i + 1) % 4 == 0),
                "GET pacing violated");
    }
    for (int i = 0; i < 12; ++i)
        tick(100ms);
    require(client.publications.size() == 7,
            "GET not issued once per missing field");
    for (const auto &msg : client.publications) {
        const std::string payload(msg.payload.begin(), msg.payload.end());
        require(msg.topic.find("/get") != std::string::npos &&
                    payload.find("brightness") == payload.npos &&
                    payload.find("temperature") == payload.npos,
                "Reported field or field without GET was requested");
    }
    client.send("bridge/devices", catalog);
    tick(100ms);
    require(client.publications.size() == 7, "Duplicate catalog repeated GET");
    write(true);
    const auto last = client.publications.size();
    for (auto &[token, status] : client.operations)
        status = token == last ? Status::Cancelled : Status::Completed;
    tick(10ms);
    tick(10ms);
    require(client.operations.empty(), "Publication completion leaked");
    const auto error =
        diagnostics().find("brightness.set publication not acknowledged");
    require(
        error != std::string::npos &&
            diagnostics().find("brightness.set publication not acknowledged",
                               error + 1) == std::string::npos,
        "Late failure lost or reported twice");
    client.send("living_room/lamp/availability", offline);
    tick(10ms);
    write(false);
    client.send("living_room/lamp/availability", online);
    tick(10ms);
    write(true);
    client.send(
        "bridge/event",
        R"({"type":"device_leave","data":{"ieee_address":"0X0000000000000001"}})");
    tick(10ms);
    write(false);
    client.send("bridge/devices", catalog);
    tick(10ms);
    write(true);

    client.send(lamp, R"({"brightness":254})");
    ++client.id; // A complete reconnect between timer callbacks.
    client.sub = {Status::Rejected};
    write(false);
    client.send("bridge/state", online);
    client.send("bridge/devices", catalog);
    tick(10ms);
    tick(10ms);
    write(false);
    check(75);
    require(diagnostics().find("subscription rejected") != std::string::npos,
            "Hidden SUBACK refusal");
    ++client.id;
    client.sub = {Status::Completed, 1};
    client.send("bridge/devices", catalog);
    tick(10ms);
    write(false);
    client.send("bridge/state", online);
    tick(10ms);
    write(true);
    check(75);

    {
        auto slot = store.worker().reserve();
        client.send(lamp, R"({"brightness":254})");
        tick(10ms);
        check(75);
        auto renamed = catalog;
        renamed.replace(renamed.find(lamp), std::string(lamp).size(),
                        "new-name");
        client.send("bridge/devices", renamed);
        tick(10ms);
        require(!runtime.adapter().activeDeviceId("0x0000000000000001"),
                "Old route stayed available during backpressure");
    }
    tick(10ms);
    check(75);
    write(true);
    require(client.publications.back().topic == "zigbee2mqtt/new-name/set",
            "Old topic used");

    client.reconnect_on_read = true;
    client.send("bridge/state", online);
    client.send("bridge/devices", catalog);
    for (auto &message : client.input)
        message.connectionId = client.id + 1;
    tick(10ms);
    tick(10ms);
    write(true);
    require(client.publications.back().topic ==
                "zigbee2mqtt/living_room/lamp/set",
            "First retained message after fast reconnect was lost");

    // The same MQTT topic and path can acquire a different color codec.
    {
        auto slot = store.worker().reserve();
        client.send(lamp, R"({"brightness":254})");
        auto updated = catalog;
        const std::string oldProperty = R"("property": "x")";
        updated.replace(updated.find(oldProperty), oldProperty.size(),
                        R"("property": "other_x")");
        client.send("bridge/devices", updated);
        tick(1ms);
    }
    tick(1ms);
    check(75);
    write(true);

    ++client.drops;
    client.operations.at(client.publications.size()) = Status::Completed;
    write(false);
    tick(2s);
    require(client.subscriptions == 2 &&
                !client.operations.count(client.publications.size()),
            "Loss did not refresh subscription or blocked PUBACK");
    client.sub = {Status::Completed, 1};
    client.send("bridge/state", online);
    tick(10ms);
    write(false);
    client.send("bridge/devices", catalog);
    tick(10ms);
    write(true);
    client.send("bridge/state", offline);
    client.send("bridge/state", online);
    tick(10ms);
    write(false);
    tick(2s);
    tick(1ms);
    require(client.subscriptions == 3,
            "Missing catalog did not trigger resubscription");
    client.sub = {Status::Completed, 1};
    client.send("bridge/devices", catalog);
    tick(10ms);
    write(true);

    for (int i = 0; i < 4; ++i)
        client.send("bridge/devices", "invalid private-payload");
    tick(1ms);
    tick(1ms);
    write(false);
    const auto invalid = diagnostics().find("invalid catalog");
    require(invalid != std::string::npos &&
                diagnostics().find("invalid catalog", invalid + 1) ==
                    std::string::npos,
            "Repeated warning was not limited");
    for (int i = 0; i < 4; ++i)
        client.send(lamp, brightness);
    tick(1ms);
    tick(1ms);
    tick(2s);
    require(client.subscriptions == 4, "Count limit did not suspend delivery");
    client.sub = {Status::Completed, 1};
    for (int i = 0; i < 3; ++i)
        client.send(lamp, std::string(60000, ' '));
    tick(1ms);
    tick(1ms);
    tick(2s);
    require(client.subscriptions == 5, "Byte limit did not suspend delivery");
    client.send(lamp, brightness);
    tick(1ms);
    client.send(lamp, brightness);
    require(runtime.stop(output) == 2 && runtime.stop(output) == 0 &&
                !client.waiting && client.operations.empty() &&
                !client.connected,
            "Shutdown did not account for pending messages and operations");
    logging::flush();
    const auto records = persistence_test::readFile(log.file_path);
    for (auto text : {"0x0000000000000001", "zigbee2mqtt/", "living_room/lamp",
                      "private-payload", "private-broker", "private-password",
                      "private-user"})
        require(records.find(text) == records.npos,
                "Sensitive data leaked to diagnostics");
    const auto warning = records.find("invalid catalog");
    require(warning != records.npos &&
                records.find("invalid catalog", warning + 1) == records.npos,
            "Unexpected number of log records");
    store.worker().stop();
    require(store.close(true, output), "Cannot close test store");
}
} // namespace

int main() {
    try {
        testSession();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
