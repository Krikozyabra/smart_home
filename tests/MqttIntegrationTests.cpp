#include "mqtt/MosquittoClient.h"
#include "actions/MqttActions.h"
#include "DeviceManagementTestSupport.h"
#include "TestUtil.h"
#include "device_management/DeviceManager.h"
#include "devices/PropertyTags.h"
#include "drivers/UniversalDeviceDriver.h"
#include "drivers/Zigbee2Mqtt.h"
#include "drivers/Zigbee2MqttCatalog.h"
#include "execution/CommandDispatcher.h"
#include "storage/InMemoryDeviceStorage.h"

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

extern char** environ;
using namespace smart_home::mqtt;
using namespace std::chrono_literals;

namespace {
template<class F> void eventually(F&& predicate, const char* message, std::chrono::seconds timeout = 8s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return;
        std::this_thread::sleep_for(20ms);
    }
    throw std::runtime_error(message);
}

class LocalBroker {
public:
    explicit LocalBroker(std::string executable, bool anonymous = true)
        : executable_(std::move(executable)), anonymous_(anonymous) {
        const int sock = ::socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) throw std::runtime_error(std::string("Cannot create loopback socket: ") + std::strerror(errno));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(sock, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
            ::close(sock);
            throw std::runtime_error("Cannot reserve a temporary loopback port.");
        }
        socklen_t length = sizeof(address);
        if (::getsockname(sock, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
            ::close(sock);
            throw std::runtime_error("Cannot read temporary broker port.");
        }
        port_ = ntohs(address.sin_port);
        ::close(sock);
        char path[] = "/tmp/smart-home-mqtt-XXXXXX";
        const char* directory = ::mkdtemp(path);
        if (!directory) throw std::runtime_error("Cannot create broker temporary directory.");
        directory_ = directory;
        config_ = directory_ + "/mosquitto.conf";
        log_ = directory_ + "/broker.log";
        try { start(); }
        catch (...) { stop(); std::filesystem::remove_all(directory_); throw; }
    }
    ~LocalBroker() {
        stop();
        std::error_code ignored;
        std::filesystem::remove_all(directory_, ignored);
    }
    void start(int maxQoS = 2) {
        require(pid_ == -1, "Broker already running.");
        std::ofstream config(config_);
        config << "listener " << port_ << " 127.0.0.1\n"
               << "allow_anonymous " << (anonymous_ ? "true" : "false") << "\n"
               << "max_qos " << maxQoS << "\n"
               << "persistence false\n";
        config.close();
        require(static_cast<bool>(config), "Cannot write temporary MQTT broker configuration.");
        posix_spawn_file_actions_t files;
        require(posix_spawn_file_actions_init(&files) == 0, "Cannot prepare broker process.");
        const int opened = posix_spawn_file_actions_addopen(&files, STDOUT_FILENO, log_.c_str(),
                                                           O_WRONLY | O_CREAT | O_TRUNC, 0600);
        const int duplicated = posix_spawn_file_actions_adddup2(&files, STDOUT_FILENO, STDERR_FILENO);
        if (opened || duplicated) {
            posix_spawn_file_actions_destroy(&files);
            throw std::runtime_error("Cannot prepare broker log output.");
        }
        char* args[] = {executable_.data(), const_cast<char*>("-c"), config_.data(), nullptr};
        const int rc = posix_spawn(&pid_, executable_.c_str(), &files, nullptr, args, environ);
        posix_spawn_file_actions_destroy(&files);
        if (rc != 0) { pid_ = -1; throw std::runtime_error("Cannot launch test broker."); }
        eventually([&] {
            int status;
            if (waitpid(pid_, &status, WNOHANG) == pid_) {
                pid_ = -1;
                throw std::runtime_error("Temporary MQTT broker exited before startup; check socket permissions.");
            }
            const int sock = ::socket(AF_INET, SOCK_STREAM, 0);
            if (sock < 0) return false;
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.sin_port = htons(static_cast<std::uint16_t>(port_));
            const bool ready = ::connect(sock, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
            ::close(sock);
            return ready;
        }, "Temporary MQTT broker did not start.", 5s);
    }
    void stop() noexcept {
        if (pid_ == -1) return;
        ::kill(pid_, SIGTERM);
        for (int i = 0; i < 50; ++i) {
            int status;
            const auto result = waitpid(pid_, &status, WNOHANG);
            if (result == pid_ || (result == -1 && errno != EINTR)) { pid_ = -1; return; }
            std::this_thread::sleep_for(10ms);
        }
        ::kill(pid_, SIGKILL);
        int status;
        while (waitpid(pid_, &status, 0) == -1 && errno == EINTR) {}
        pid_ = -1;
    }
    MqttConfig config() const {
        MqttConfig config;
        config.host = "127.0.0.1";
        config.port = port_;
        config.connectTimeout = 2s;
        config.reconnectDelayInitial = 1;
        config.reconnectDelayMax = 1;
        return config;
    }
    int port() const noexcept { return port_; }
private:
    std::string executable_, directory_, config_, log_;
    bool anonymous_;
    int port_ = 0;
    pid_t pid_ = -1;
};

void confirmed(IMqttClient& client, MqttDeliveryToken token) {
    require(client.waitForOperation(token, 3s).status == MqttOperationStatus::Completed,
            "Broker confirmation missing.");
}

void sendUnavailableConnack(int port) {
    // Mosquitto normally signals a connection limit by closing TCP. Supply
    // MQTT 3.1.1's explicit "server unavailable" result on the same loopback port.
    struct Socket {
        int fd;
        ~Socket() { if (fd >= 0) ::close(fd); }
    } listener{::socket(AF_INET, SOCK_STREAM, 0)};
    require(listener.fd >= 0, "Cannot make the test listener for a temporary CONNACK refusal.");
    const int reuse = 1;
    require(::setsockopt(listener.fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0,
            "Cannot reuse the loopback broker address.");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    require(::bind(listener.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
                ::listen(listener.fd, 1) == 0, "Cannot listen for the reconnecting MQTT client.");
    pollfd pending{listener.fd, POLLIN, 0};
    require(::poll(&pending, 1, 5000) == 1 && (pending.revents & POLLIN),
            "MQTT client did not attempt to reconnect.");
    const Socket peer{::accept(listener.fd, nullptr, nullptr)};
    require(peer.fd >= 0, "Cannot accept the reconnecting MQTT client.");
    const timeval timeout{3, 0};
    require(::setsockopt(peer.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
            "Cannot set a deadline for the test client CONNECT packet.");
    std::uint8_t header[2];
    require(::recv(peer.fd, header, sizeof(header), MSG_WAITALL) == static_cast<ssize_t>(sizeof(header)) &&
                header[0] == 0x10 && header[1] < 128, "Expected an MQTT CONNECT with the short test client ID.");
    std::vector<std::uint8_t> body(header[1]);
    require(::recv(peer.fd, body.data(), body.size(), MSG_WAITALL) == static_cast<ssize_t>(body.size()),
            "The MQTT CONNECT body did not arrive.");
    const std::uint8_t refused[]{0x20, 0x02, 0x00, 0x03};
    require(::send(peer.fd, refused, sizeof(refused), 0) == static_cast<ssize_t>(sizeof(refused)),
            "Could not send the temporary MQTT refusal.");
}

void zigbeeRoundTrip(LocalBroker &broker) {
    using namespace smart_home;
    const std::string physical_id = "living_room/mixed_device";
    const auto topic = "zigbee2mqtt/" + physical_id;
    MosquittoClient client;
    Zigbee2Mqtt transport(client);
    DriverFactoryRegistry creators;
    creators.add("zigbee", transport.creator());
    device_management_test::GraphFixture fixture;
    InMemoryDeviceStorage storage;
    const auto record = [&] {
        DeviceRegistry discovered;
        DeviceManager manager(storage, creators, discovered, fixture.graph);
        return manager.registerDiscoveredDevice(
            physical_id, "zigbee", "Mixed device",
            {"on_off", "brightness", "color", "temperature", "humidity",
             "presence", "contact", "battery", "power"});
    }();
    const auto id = record.local_id;

    DeviceRegistry registry;
    DeviceManager manager(storage, creators, registry, fixture.graph);
    CommandDispatcher dispatcher(registry);
    require(manager.restoreStoredDevices() == 1 && !client.isConnected(),
            "Zigbee must restore capabilities without contacting the broker");
    require(dispatcher.execute({id, "brightness.get", {}}) == Value{50} &&
                dispatcher.execute({id, "presence.get", {}}) == Value{false},
            "A cold Zigbee device must provide its initial state");
    expectException<MqttException>([&] { dispatcher.execute({id, "on_off.set", {true}}); });
    expectException<std::invalid_argument>(
        [&] { dispatcher.execute({id, "presence.set", {true}}); });

    client.connect(broker.config());
    confirmed(client, client.subscribe(topic));
    MosquittoClient bridge;
    bridge.connect(broker.config());
    confirmed(bridge, bridge.subscribe(topic + "/set", MqttQoS::AtLeastOnce));

    const auto command = [&](const char *operation, Value value, const std::string &expected) {
        require(!dispatcher.execute({id, operation, {value}}), "A write must return no value");
        MqttMessage message;
        require(bridge.readFor(3s, message) && message.topic == topic + "/set" &&
                    std::string(message.payload.begin(), message.payload.end()) == expected &&
                    !message.retain,
                "A write must publish the expected Zigbee2MQTT command");
    };
    command("on_off.set", true, R"({"state":"ON"})");
    command("brightness.set", 75, R"({"brightness":191})");
    command("color.set", Color{12, 34, 56}, R"({"color":{"r":12,"g":34,"b":56}})");
    require(dispatcher.execute({id, "on_off.get", {}}) == Value{false} &&
                dispatcher.execute({id, "brightness.get", {}}) == Value{50} &&
                dispatcher.execute({id, "color.get", {}}) == Value{Color{255, 255, 255}},
            "Command publication must leave reported state until telemetry is received");

    auto &driver = *registry.find(id);
    const auto telemetry = [&](const std::string &payload) {
        confirmed(bridge, bridge.publish(topic, {payload.begin(), payload.end()},
                                         MqttQoS::AtLeastOnce));
        MqttMessage message;
        require(client.readFor(3s, message), "Zigbee telemetry did not arrive");
        return transport.applyTelemetry(driver, message);
    };
    require(telemetry(R"({"state":"ON","brightness":191,"color":{"r":12,"g":34,"b":56},"temperature":27.5,"humidity":44.5,"occupancy":true,"contact":false,"battery":80,"power":2.75})"),
            "Valid telemetry must update the device");
    require(dispatcher.execute({id, "on_off.get", {}}) == Value{true} &&
                dispatcher.execute({id, "brightness.get", {}}) == Value{75} &&
                dispatcher.execute({id, "color.get", {}}) == Value{Color{12, 34, 56}} &&
                dispatcher.execute({id, "temperature.get", {}}) == Value{27.5} &&
                dispatcher.execute({id, "humidity.get", {}}) == Value{44.5} &&
                dispatcher.execute({id, "presence.get", {}}) == Value{true} &&
                dispatcher.execute({id, "contact.get", {}}) == Value{true} &&
                dispatcher.execute({id, "battery.get", {}}) == Value{80} &&
                dispatcher.execute({id, "power.get", {}}) == Value{2.75},
            "Reads must return the decoded values of all nine capabilities");
    require(!telemetry(R"({"state":"OFF"} trailing)") &&
                !telemetry(R"({"occupancy":"false"})") &&
                telemetry(R"({"temperature":210.0,"battery":"99","contact":true})") &&
                dispatcher.execute({id, "on_off.get", {}}) == Value{true} &&
                dispatcher.execute({id, "temperature.get", {}}) == Value{27.5} &&
                dispatcher.execute({id, "battery.get", {}}) == Value{80} &&
                dispatcher.execute({id, "presence.get", {}}) == Value{true} &&
                dispatcher.execute({id, "contact.get", {}}) == Value{false},
            "Invalid data must preserve previous values and valid fields must apply");
    require(telemetry(R"({"occupancy":false})") &&
                dispatcher.execute({id, "presence.get", {}}) == Value{false},
            "A SONOFF occupancy false report must clear detected presence");
    require(telemetry(R"({"color_mode":"hs","color":{"x":0.3127,"y":0.329,"hue":120,"saturation":100}})") &&
                dispatcher.execute({id, "color.get", {}}) == Value{Color{0, 255, 0}},
            "Hue and saturation telemetry must convert to RGB");
    require(telemetry(R"({"color":{"x":0.3127,"y":0.329}})"),
            "CIE xy telemetry must convert to RGB");
    require(!transport.applyTelemetry(driver, {topic + "/set", {'{', '}'}}),
            "A command topic must not change reported state");
}

void zigbeeCatalogCommands(LocalBroker &broker) {
    using namespace smart_home;
    MosquittoClient client;
    MosquittoClient bridge;
    auto config = broker.config();
    config.maxPendingOperations = 1;
    client.connect(config);
    bridge.connect(broker.config());
    const std::string catalog_topic = "zigbee2mqtt/bridge/devices";
    const std::string relay_topic = "zigbee2mqtt/hall/relay";
    confirmed(client, client.subscribe(catalog_topic, MqttQoS::AtLeastOnce));
    confirmed(bridge, bridge.subscribe(relay_topic + "/+", MqttQoS::AtLeastOnce));

    Zigbee2MqttCatalog catalog;
    Zigbee2Mqtt adapter(client, catalog);
    auto relay = adapter.creator()({42, "0x0000000000000002/ep/l2", "zigbee", "Relay"});
    dynamic_cast<UniversalDeviceDriver &>(*relay).addCapability("on_off");
    const std::string devices = R"([{
        "ieee_address":"0x0000000000000002","friendly_name":"hall/relay",
        "type":"Router","supported":true,"interview_state":"SUCCESSFUL",
        "definition":{"exposes":[{"type":"switch","endpoint":"l2","features":[
            {"type":"binary","name":"state","property":"state_l2","access":7,
             "value_on":"ON","value_off":"OFF"}
        ]}]}
    }])";
    confirmed(bridge, bridge.publish(catalog_topic, {devices.begin(), devices.end()},
                                     MqttQoS::AtLeastOnce));
    MqttMessage message;
    require(client.readFor(3s, message) && catalog.update(message),
            "Expected a complete device list from the bridge");

    const auto verify = [&](Zigbee2MqttOperation operation, const std::string &suffix,
                            const std::string &payload) {
        require(bridge.readFor(3s, message) && message.topic == relay_topic + suffix &&
                    std::string(message.payload.begin(), message.payload.end()) == payload &&
                    message.qos == MqttQoS::AtLeastOnce && !message.retain,
                "The broker must deliver the command for the exact relay channel");
        eventually([&] {
            const auto results = adapter.pollCompletions();
            if (results.empty())
                return false;
            require(results.size() == 1 && results.front().local_id == 42 &&
                        results.front().operation == operation &&
                        results.front().status == MqttOperationStatus::Completed,
                    "Expected exactly one PUBACK for the relay operation");
            return true;
        }, "Missing Zigbee2MQTT publication completion", 3s);
    };
    relay->writeCapability("on_off", true);
    verify(Zigbee2MqttOperation::Set, "/set", R"({"state_l2":"ON"})");
    adapter.requestState(*relay, "on_off");
    verify(Zigbee2MqttOperation::RequestState, "/get", R"({"state_l2":""})");
    require(adapter.pollCompletions().empty(), "A PUBACK must be reported once");

    const auto state = props::light::State;
    require(relay->device().propertySource(state.key) == PropertySource::Initial,
            "Commands and PUBACK must not replace an initial reading");
    const auto publishState = [&](const std::string &body, bool retain) {
        confirmed(bridge, bridge.publish(relay_topic, {body.begin(), body.end()},
                                         MqttQoS::AtLeastOnce, retain));
    };
    publishState(R"({"state_l2":"OFF"})", true);
    confirmed(client, client.subscribe(relay_topic, MqttQoS::AtLeastOnce));
    require(client.readFor(3s, message) && message.retain &&
                adapter.applyTelemetry(*relay, message) &&
                relay->device().propertySource(state.key) == PropertySource::Cached,
            "An initial retained reading must be accepted");
    publishState(R"({"state_l2":"ON"})", false);
    require(client.readFor(3s, message) && !message.retain &&
                adapter.applyTelemetry(*relay, message) && relay->device().get(state) == true,
            "The live reading must update the correct relay channel");
    confirmed(client, client.unsubscribe(relay_topic));
    confirmed(client, client.subscribe(relay_topic, MqttQoS::AtLeastOnce));
    require(client.readFor(3s, message) && message.retain &&
                !adapter.applyTelemetry(*relay, message) && relay->device().get(state) == true,
            "Replayed retained data must not revert a live report");
    publishState("", true);
}

void zigbeeBridgeLifecycle(LocalBroker& broker) {
    using namespace smart_home;
    const std::string catalogTopic = "zigbee2mqtt/bridge/devices";
    const std::string bridgeTopic = "zigbee2mqtt/bridge/state";
    const std::string relayTopic = "zigbee2mqtt/session/relay";
    const std::string filter = "zigbee2mqtt/#";
    const std::string devices = R"([{
        "ieee_address":"0x0000000000000003","friendly_name":"session/relay",
        "type":"Router","supported":true,"interview_state":"SUCCESSFUL",
        "definition":{"exposes":[{"type":"switch","features":[
            {"type":"binary","name":"state","property":"state","access":7,
             "value_on":"ON","value_off":"OFF"}
        ]}]}
    }])";

    MosquittoClient bridge;
    MosquittoClient client;
    bridge.connect(broker.config());
    const auto send = [&](const std::string& topic, std::string_view payload, bool retain = true) {
        confirmed(bridge, bridge.publish(topic, {payload.begin(), payload.end()},
                                         MqttQoS::AtLeastOnce, retain));
    };
    send(bridgeTopic, R"({"state":"online"})");
    send(relayTopic, R"({"state":"OFF"})");
    client.connect(broker.config());
    const auto first = client.connectionSnapshot().connectionId;
    confirmed(client, client.subscribeInConnection(first, filter, MqttQoS::AtLeastOnce));
    const auto receive = [&](MqttConnectionId expected) {
        MqttMessage message;
        require(client.readFor(3s, message) && message.connectionId == expected,
                "Expected one Zigbee message from the current connection.");
        return message;
    };
    Zigbee2MqttCatalog catalog;
    Zigbee2Mqtt adapter(client, catalog);
    auto relay = adapter.creator()({43, "0x0000000000000003", "zigbee", "Relay"});
    dynamic_cast<UniversalDeviceDriver&>(*relay).addCapability("on_off");
    auto early = receive(first);
    auto online = receive(first);
    if (early.topic == bridgeTopic) std::swap(early, online);
    require(early.topic == relayTopic && early.retain && online.retain && catalog.online(online) == true &&
                catalog.state() == Zigbee2MqttCatalog::State::Waiting,
            "Retained telemetry and bridge state must arrive before the first catalog.");
    expectException<std::runtime_error>([&] { relay->writeCapability("on_off", true); });
    send(catalogTopic, devices);
    require(catalog.update(receive(first)) && adapter.applyTelemetry(*relay, early),
            "A current catalog must allow interpreting the earlier report.");

    const auto state = props::light::State;
    const auto expectCommand = [&](MqttConnectionId connection, bool on) {
        confirmed(bridge, bridge.subscribe(relayTopic + "/set", MqttQoS::AtLeastOnce));
        relay->writeCapability("on_off", on);
        MqttMessage command;
        const auto expected = on ? R"({"state":"ON"})" : R"({"state":"OFF"})";
        require(bridge.readFor(3s, command) && command.topic == relayTopic + "/set" &&
                    std::string(command.payload.begin(), command.payload.end()) == expected &&
                    command.qos == MqttQoS::AtLeastOnce && !command.retain,
                "The bridge must receive a nonretained command at QoS 1.");
        const auto echo = receive(connection);
        require(echo.topic == command.topic && !catalog.topics().classify(echo.topic) &&
                    !adapter.applyTelemetry(*relay, echo),
                "The wildcard subscription must not interpret command echoes as telemetry.");
        eventually([&] {
            const auto results = adapter.pollCompletions();
            return results.size() == 1 && results.front().status == MqttOperationStatus::Completed;
        }, "No PUBACK for the Zigbee command.", 3s);
    };
    expectCommand(first, true);
    require(relay->device().get(state) == false, "A command and its echo must preserve the last reading.");
    send(relayTopic, R"({"state":"ON"})", false);
    require(adapter.applyTelemetry(*relay, receive(first)) && relay->device().get(state) == true,
            "A device report must change the last reading.");
    send(relayTopic + "/availability", R"({"state":"offline"})");
    const auto availability = receive(first);
    require(catalog.online(availability) == false && !adapter.applyTelemetry(*relay, availability) &&
                relay->device().get(state) == true,
            "Device availability must be distinct from relay state.");

    send(bridgeTopic, R"({"state":"offline"})");
    bridge.disconnect();
    require(catalog.online(receive(first)) == false && client.connectionSnapshot().connectionId == first,
            "The bridge can go offline while the client remains connected to the broker.");
    catalog.reset();
    bridge.connect(broker.config());
    send(bridgeTopic, R"({"state":"online"})");
    require(catalog.online(receive(first)) == true && relay->device().get(state) == true,
            "Bridge restart must preserve the last local reading.");
    expectException<std::runtime_error>([&] { relay->writeCapability("on_off", false); });
    confirmed(client, client.subscribeInConnection(first, filter, MqttQoS::AtLeastOnce));
    bool recoveredCatalog = false;
    bool recoveredAvailability = false;
    for (int i = 0; i < 4; ++i) {
        const auto retained = receive(first);
        require(retained.retain, "Subscription refresh must replay the retained bridge data.");
        if (retained.topic == catalogTopic) recoveredCatalog = catalog.update(retained);
        if (retained.topic == relayTopic + "/availability")
            recoveredAvailability = catalog.online(retained) == false;
    }
    require(recoveredCatalog && recoveredAvailability && relay->device().get(state) == true,
            "Subscription refresh must recover the catalog and availability.");

    bridge.disconnect();
    broker.stop();
    eventually([&] { return client.state() == MqttConnectionState::Connecting; }, "Broker shutdown was not observed.");
    catalog.reset();
    broker.start();
    eventually([&] {
        const auto sub = client.subscriptionSnapshot(filter);
        return sub.connectionId > first && sub.result.status == MqttOperationStatus::Completed;
    }, "Automatic subscription did not recover on broker restart.");
    const auto second = client.connectionSnapshot().connectionId;
    bridge.connect(broker.config());
    send(catalogTopic, devices);
    require(catalog.update(receive(second)), "The new connection must provide a fresh catalog.");
    send(relayTopic + "/availability", R"({"state":"online"})");
    require(catalog.online(receive(second)) == true, "The bridge must expose current device availability.");
    send(bridgeTopic, R"({"state":"online"})");
    require(catalog.online(receive(second)) == true && relay->device().get(state) == true,
            "Reconnecting must preserve the last local reading until fresh telemetry.");
    expectCommand(second, false);
    send(relayTopic, R"({"state":"OFF"})");
    require(adapter.applyTelemetry(*relay, receive(second)) && relay->device().get(state) == false,
            "Fresh device reports must resume after broker restart.");
}

void roundTrips(LocalBroker& broker) {
    MosquittoClient client;
    auto config = broker.config();
    client.connect(config);
    expectException<std::logic_error>([&] { client.connect(config); });
    const auto sub = client.subscribe("test/binary/#", MqttQoS::ExactlyOnce);
    const auto result = client.waitForOperation(sub, 3s);
    require(result.status == MqttOperationStatus::Completed && result.grantedQoS == 2,
            "SUBACK must report granted QoS.");
    const std::vector<std::uint8_t> binary{0, 1, 255, 0, 42};
    for (auto qos : {MqttQoS::AtMostOnce, MqttQoS::AtLeastOnce, MqttQoS::ExactlyOnce}) {
        confirmed(client, client.publish("test/binary/value", binary, qos));
        MqttMessage message;
        require(client.readFor(3s, message) && message.topic == "test/binary/value" && message.payload == binary,
                "Binary round-trip corrupted payload.");
    }
    confirmed(client, client.publish("test/binary/empty", {}, MqttQoS::AtLeastOnce));
    MqttMessage message;
    require(client.readFor(3s, message) && message.payload.empty(), "Zero-length payload must be supported.");
    confirmed(client, client.unsubscribe("test/binary/#"));
    confirmed(client, client.publish("test/binary/value", binary, MqttQoS::AtLeastOnce));
    require(!client.readFor(150ms, message), "Unsubscribe must stop message delivery.");
    client.disconnect();
    client.disconnect();
    require(client.state() == MqttConnectionState::Disconnected, "Disconnect must finish before returning.");
    client.connect(config);
    confirmed(client, client.subscribe("test/restarted"));
    confirmed(client, client.publish("test/restarted", binary));
    require(client.readFor(3s, message), "Explicit reconnect must produce a usable client.");
}

void retained(LocalBroker& broker) {
    MosquittoClient publisher;
    publisher.connect(broker.config());
    const std::vector<std::uint8_t> binary{0, 255, 2};
    confirmed(publisher, publisher.publish("test/retained", binary, MqttQoS::AtLeastOnce, true));
    MosquittoClient subscriber;
    subscriber.connect(broker.config());
    confirmed(subscriber, subscriber.subscribe("test/retained", MqttQoS::AtLeastOnce));
    MqttMessage message;
    require(subscriber.readFor(3s, message) && message.payload == binary && message.retain,
            "Retained subscription must preserve binary data and retain flag.");
    confirmed(publisher, publisher.publish("test/retained", {}, MqttQoS::AtLeastOnce, true));
}

void serviceBindings(LocalBroker& broker) {
    using namespace smart_home::actions;
    MosquittoClient peer;
    const MqttActionConfig config{broker.config(), "services/weather", "services/music"};
    peer.connect(config.broker);
    const std::string weather = R"({"temperature":-8,"description":"Снег."})";
    confirmed(peer, peer.publish(config.weather_topic, {weather.begin(), weather.end()},
                                 MqttQoS::AtLeastOnce, true));
    confirmed(peer, peer.subscribe(config.music_topic, MqttQoS::AtLeastOnce));
    ActionRegistry registry;
    registerMqttActions(registry, config);
    std::atomic_bool cancelled{false};
    const auto invoke = [&](ServiceAction request) {
        return registry.execute(request, {std::chrono::steady_clock::now() + 3s, cancelled});
    };
    const auto report = invoke({"weather.current", {}});
    require(report.status == ActionResult::Status::Success && report.reply &&
                report.reply->find("-8 °C") != std::string::npos &&
                report.reply->find("Снег.") != std::string::npos,
            "The registered handler did not read retained weather from the local broker.");
    const auto music = [&](ServiceAction request, std::string_view expected) {
        const auto result = invoke(std::move(request));
        MqttMessage message;
        require(result.status == ActionResult::Status::Accepted && !result.reply &&
                    peer.readFor(3s, message) && message.topic == config.music_topic &&
                    message.qos == MqttQoS::AtLeastOnce &&
                    std::string(message.payload.begin(), message.payload.end()) == expected,
                "Music action did not reach the external player with the expected payload.");
    };
    music({"music.play", {{"query", std::string("джаз")}}}, R"({"command":"play","query":"джаз"})");
    music({"music.stop", {}}, R"({"command":"stop"})");
    MosquittoClient replay;
    replay.connect(config.broker);
    confirmed(replay, replay.subscribe(config.music_topic));
    MqttMessage message;
    require(!replay.readFor(150ms, message), "A new player received a retained command.");
}

void limitsAndConcurrency(LocalBroker& broker) {
    auto config = broker.config();
    config.receiveQueueCapacity = 1;
    config.receiveQueueBytes = 64;
    MosquittoClient reader;
    reader.connect(config);
    confirmed(reader, reader.subscribe("test/overflow", MqttQoS::AtLeastOnce));
    MosquittoClient writer;
    writer.connect(broker.config());
    for (std::uint8_t i = 0; i < 6; ++i)
        confirmed(writer, writer.publish("test/overflow", {i}, MqttQoS::AtLeastOnce));
    eventually([&] { return reader.droppedMessages() == 5; }, "Receive queue overflow was not observable.");
    MqttMessage first;
    require(reader.tryRead(first) && first.payload == std::vector<std::uint8_t>({0}),
            "Drop-incoming policy must preserve queued messages.");

    std::vector<std::future<void>> producers;
    for (int i = 0; i < 4; ++i) producers.push_back(std::async(std::launch::async, [&] {
        for (int j = 0; j < 50; ++j)
            require(writer.waitForDelivery(writer.publish("test/concurrent", {0, 255}), 3s),
                    "Concurrent QoS 0 ACK registration lost a completion.");
    }));
    for (auto& producer : producers) producer.get();

    config = broker.config();
    config.maxPendingOperations = 1;
    config.maxPendingPublishBytes = 4;
    config.maxPayloadBytes = 4;
    MosquittoClient bounded;
    bounded.connect(config);
    const auto token = bounded.publish("test/limits", {0, 1, 2, 3}, MqttQoS::AtLeastOnce);
    expectException<MqttException>([&] { bounded.publish("test/limits", {}); });
    confirmed(bounded, token);
    expectException<std::invalid_argument>([&] { bounded.publish("test/limits", {0, 1, 2, 3, 4}); });
    confirmed(bounded, bounded.publish("test/limits", {}));

    auto waiting = std::async(std::launch::async, [&] {
        MqttMessage message;
        return bounded.readFor(10s, message);
    });
    bounded.disconnect();
    require(waiting.wait_for(1s) == std::future_status::ready && !waiting.get(),
            "Client shutdown must wake application readers.");

    // Leave completions unread while shutting down during a continuous send loop.
    std::promise<void> submitted;
    auto started = submitted.get_future();
    auto publishing = std::async(std::launch::async, [&] {
        std::vector<MqttDeliveryToken> sent;
        sent.push_back(writer.publish("test/shutdown", {1}, MqttQoS::AtLeastOnce));
        submitted.set_value();
        for (int i = 0; i < 100; ++i) {
            try { sent.push_back(writer.publish("test/shutdown", {1}, MqttQoS::AtLeastOnce)); }
            catch (const MqttException&) { break; }
        }
        return sent;
    });
    require(started.wait_for(3s) == std::future_status::ready, "The publisher did not start in time.");
    const auto stopping = std::chrono::steady_clock::now();
    writer.disconnect();
    require(std::chrono::steady_clock::now() - stopping < 3s &&
                publishing.wait_for(3s) == std::future_status::ready,
            "Shutdown under concurrent sends must complete in time.");
    for (const auto publication : publishing.get()) {
        const auto status = writer.waitForOperation(publication, 0ms).status;
        require(status == MqttOperationStatus::Completed || status == MqttOperationStatus::Cancelled,
                "Every accepted publication must have a final result after shutdown.");
    }
}

void reconnection(LocalBroker& broker) {
    auto config = broker.config();
    config.cleanSession = false;
    config.clientId = "reconnect-test";
    config.receiveQueueCapacity = 1;
    MosquittoClient reader;
    reader.connect(config);
    const auto before = reader.connectionSnapshot();
    confirmed(reader, reader.subscribe("test/reconnect", MqttQoS::AtLeastOnce));
    confirmed(reader, reader.subscribe("test/removed", MqttQoS::AtLeastOnce));
    confirmed(reader, reader.unsubscribe("test/removed"));
    confirmed(reader, reader.publish("test/reconnect", {8}, MqttQoS::AtLeastOnce));
    confirmed(reader, reader.publish("test/reconnect", {9}, MqttQoS::AtLeastOnce));
    eventually([&] { return reader.droppedMessages() == 1; }, "Old message was not queued before reconnect.");
    broker.stop();
    eventually([&] { return reader.state() == MqttConnectionState::Connecting; }, "Connection loss was not reported.");
    require(reader.subscriptionSnapshot("test/reconnect").result.status == MqttOperationStatus::Cancelled,
            "The old SUBACK must stop being valid as soon as the connection is lost.");
    expectException<MqttException>([&] { reader.publish("test/reconnect", {1}); });
    MosquittoClient failed;
    try {
        failed.connect(config);
        throw std::runtime_error("Unexpectedly connected to the stopped broker.");
    } catch (const MqttConnectionException& error) {
        require(error.failure() == MqttConnectionFailure::Temporary &&
                    failed.connectionSnapshot().failure == MqttConnectionFailure::Temporary,
                "An unavailable broker must allow retrying connect.");
    }
    broker.start();
    eventually([&] { return reader.isConnected(); }, "Automatic MQTT reconnect failed.");
    const auto after = reader.connectionSnapshot();
    require(before.state == after.state && after.connectionId > before.connectionId &&
                after.failure == MqttConnectionFailure::None,
            "Two connected snapshots must reveal a completed reconnect between them.");
    eventually([&] {
        const auto sub = reader.subscriptionSnapshot("test/reconnect");
        return sub.connectionId == after.connectionId && sub.result.status == MqttOperationStatus::Completed &&
               sub.result.grantedQoS == 1;
    }, "Repeat SUBACK was not exposed for the new connection.");
    expectException<MqttException>([&] { reader.publishInConnection(before.connectionId, "test/reconnect", {1}); });
    expectException<MqttException>([&] { reader.subscribeInConnection(before.connectionId, "test/removed"); });
    MqttMessage message;
    require(reader.readFor(3s, message) && message.connectionId == before.connectionId &&
                message.payload == std::vector<std::uint8_t>({8}),
            "Queued input must retain the connection on which it arrived.");
    confirmed(reader, reader.publishInConnection(after.connectionId, "test/reconnect", {7, 0, 255},
                                                 MqttQoS::AtLeastOnce));
    require(reader.readFor(3s, message) && message.connectionId == after.connectionId &&
                message.payload == std::vector<std::uint8_t>({7, 0, 255}),
            "Reconnect did not restore the subscription for the new connection.");
    confirmed(reader, reader.publish("test/removed", {1}, MqttQoS::AtLeastOnce));
    require(!reader.readFor(150ms, message), "Reconnect resurrected an unsubscribed filter.");
    broker.stop();
    eventually([&] { return !reader.isConnected(); }, "Second disconnect was not detected.");
    sendUnavailableConnack(broker.port());
    broker.start(0);
    eventually([&] {
        const auto sub = reader.subscriptionSnapshot("test/reconnect");
        return sub.connectionId > after.connectionId && sub.result.status == MqttOperationStatus::Completed &&
               sub.result.grantedQoS == 0;
    }, "A temporary CONNACK refusal must allow restoration, including a lower granted QoS.");
    broker.stop();
    eventually([&] { return !reader.isConnected(); }, "Third disconnect was not detected.");
    const auto start = std::chrono::steady_clock::now();
    reader.disconnect();
    require(std::chrono::steady_clock::now() - start < 3s, "Shutdown while reconnecting took too long.");
    broker.start();
}

void refused(const std::string& executable) {
    LocalBroker restricted(executable, false);
    MosquittoClient client;
    bool rejected = false;
    try { client.connect(restricted.config()); }
    catch (const MqttConnectionException& error) {
        rejected = true;
        require(error.errorCode() == 5 || error.errorCode() == 4, "Unexpected CONNACK rejection code.");
        require(error.failure() == MqttConnectionFailure::Fatal, "Authorization failure must stop automatic retry.");
    }
    require(rejected && client.state() == MqttConnectionState::ConnectionFailed &&
                client.connectionSnapshot().failure == MqttConnectionFailure::Fatal,
            "Anonymous rejection must be exposed, with automatic retry stopped.");
    client.disconnect();
}

void demonstration(std::string executable, int port) {
    std::string number = std::to_string(port);
    char* args[] = {executable.data(), const_cast<char*>("--host"), const_cast<char*>("127.0.0.1"),
        const_cast<char*>("--port"), number.data(), const_cast<char*>("--topic"),
        const_cast<char*>("test/demo"), const_cast<char*>("--timeout"), const_cast<char*>("2"), nullptr};
    posix_spawn_file_actions_t files;
    require(posix_spawn_file_actions_init(&files) == 0, "Cannot prepare demo process.");
    posix_spawn_file_actions_addopen(&files, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_adddup2(&files, STDOUT_FILENO, STDERR_FILENO);
    pid_t pid;
    const int rc = posix_spawn(&pid, executable.c_str(), &files, nullptr, args, environ);
    posix_spawn_file_actions_destroy(&files);
    require(rc == 0, "Cannot launch MQTT demo.");
    for (int i = 0; i < 500; ++i) {
        int status;
        if (waitpid(pid, &status, WNOHANG) == pid) {
            require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "MQTT demo round-trip failed.");
            return;
        }
        std::this_thread::sleep_for(20ms);
    }
    ::kill(pid, SIGKILL);
    int status;
    while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
    throw std::runtime_error("MQTT demo did not terminate within its test deadline.");
}
}

int main(int argc, char* argv[]) {
    try {
        require(argc == 2 || argc == 3, "Pass the Mosquitto broker executable and optionally the demo.");
        LocalBroker broker(argv[1]);
        roundTrips(broker);
        zigbeeRoundTrip(broker);
        zigbeeCatalogCommands(broker);
        zigbeeBridgeLifecycle(broker);
        retained(broker);
        serviceBindings(broker);
        limitsAndConcurrency(broker);
        reconnection(broker);
        refused(argv[1]);
        if (argc == 3) demonstration(argv[2], broker.port());
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
