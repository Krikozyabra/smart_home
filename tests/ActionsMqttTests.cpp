#include "TestUtil.h"
#include "Testing.h"

#include <deque>
#include <iostream>
#include <thread>
#include <utility>

using namespace smart_home::actions;
using namespace smart_home::mqtt;
using namespace std::chrono_literals;

namespace {

using Status = ActionResult::Status;
using Operation = MqttOperationStatus;
using State = MqttConnectionState;

struct Exchange {
    unsigned clients = 0;
    unsigned subscriptions = 0;
    unsigned publications = 0;
    unsigned waits = 0;
    unsigned reads = 0;
    MqttConfig broker;
    std::string topic;
    std::string payload;
    MqttQoS qos = MqttQoS::AtMostOnce;
    bool retain = true;
    bool refuseConnection = false;
    bool refusePublish = false;
    State state = State::Disconnected;
    MqttConnectionId connectionId = 7;
    std::deque<MqttOperationResult> acknowledgements;
    std::deque<MqttMessage> messages;
    std::function<void()> onConnect;
    std::function<void()> onWait;
};

class FakeMqttClient final : public IMqttClient {
  public:
    explicit FakeMqttClient(Exchange &exchange) : exchange_(exchange) {
        ++exchange_.clients;
    }
    ~FakeMqttClient() override { disconnect(); }

    void connect(const MqttConfig &config) override {
        require(config.cleanSession && config.clientId.empty(),
                "MQTT must use an isolated clean session.");
        require(config.connectTimeout > 0ms,
                "Connect attempted after the deadline.");
        exchange_.broker = config;
        if (exchange_.refuseConnection)
            throw MqttConnectionException(5);
        exchange_.state = State::Connected;
        if (exchange_.onConnect)
            exchange_.onConnect();
    }
    void disconnect() noexcept override {
        exchange_.state = State::Disconnected;
    }
    bool isConnected() const noexcept override {
        return state() == State::Connected;
    }
    State state() const noexcept override { return exchange_.state; }
    MqttConnectionSnapshot connectionSnapshot() const noexcept override {
        return {state(), exchange_.connectionId};
    }
    MqttDeliveryToken publish(std::string_view,
                              const std::vector<std::uint8_t> &, MqttQoS,
                              bool) override {
        throw std::logic_error("Publication must use a specific connection.");
    }
    MqttDeliveryToken
    publishInConnection(MqttConnectionId id, std::string_view topic,
                        const std::vector<std::uint8_t> &payload, MqttQoS qos,
                        bool retain) override {
        require(id == exchange_.connectionId && isConnected(),
                "Invalid publication connection.");
        ++exchange_.publications;
        if (exchange_.refusePublish)
            throw MqttException("Cannot submit MQTT operation.");
        exchange_.topic = topic;
        exchange_.payload.assign(payload.begin(), payload.end());
        exchange_.qos = qos;
        exchange_.retain = retain;
        return 19;
    }
    MqttDeliveryToken subscribe(std::string_view, MqttQoS) override {
        throw std::logic_error("Subscription must use a specific connection.");
    }
    MqttDeliveryToken subscribeInConnection(MqttConnectionId id,
                                            std::string_view topic,
                                            MqttQoS qos) override {
        require(id == exchange_.connectionId && isConnected(),
                "Invalid subscription connection.");
        ++exchange_.subscriptions;
        exchange_.topic = topic;
        exchange_.qos = qos;
        return 13;
    }
    MqttDeliveryToken unsubscribe(std::string_view) override {
        throw std::logic_error(
            "The isolated session does not need an explicit unsubscribe.");
    }
    bool tryRead(MqttMessage &message) override {
        return readFor(0ms, message);
    }
    bool readFor(std::chrono::milliseconds wait,
                 MqttMessage &message) override {
        ++exchange_.reads;
        require(wait <= 25ms, "Read must poll cancellation.");
        if (exchange_.messages.empty()) {
            std::this_thread::sleep_for(wait);
            return false;
        }
        message = std::move(exchange_.messages.front());
        exchange_.messages.pop_front();
        return true;
    }
    MqttOperationResult
    waitForOperation(MqttDeliveryToken token,
                     std::chrono::milliseconds wait) override {
        require(token == 13 || token == 19,
                "Operation must wait on the returned token.");
        require(wait > 0ms && wait <= 25ms,
                "Acknowledgement wait must poll cancellation.");
        ++exchange_.waits;
        if (exchange_.onWait)
            exchange_.onWait();
        if (exchange_.acknowledgements.empty()) {
            std::this_thread::sleep_for(wait);
            return {Operation::Pending};
        }
        const auto result = exchange_.acknowledgements.front();
        exchange_.acknowledgements.pop_front();
        return result;
    }
    bool waitForDelivery(MqttDeliveryToken,
                         std::chrono::milliseconds) override {
        throw std::logic_error(
            "Wait must distinguish absence and rejection of an ACK.");
    }
    std::uint64_t droppedMessages() const noexcept override { return 0; }

  private:
    Exchange &exchange_;
};

MqttActionConfig config() {
    MqttActionConfig cfg;
    cfg.broker.host = "broker.invalid";
    cfg.weather_topic = "home/weather/current";
    cfg.music_topic = "home/music/command";
    return cfg;
}

struct Fixture {
    MqttActionConfig config;
    Exchange exchange;
    ActionRegistry registry;
    std::atomic_bool cancelled{false};

    explicit Fixture(MqttActionConfig input = ::config())
        : config(std::move(input)) {
        detail::registerMqttActions(registry, config, [this] {
            return std::make_unique<FakeMqttClient>(exchange);
        });
    }

    ActionResult
    execute(const char *id,
            std::map<std::string, smart_home::Value> arguments = {},
            std::chrono::milliseconds timeout = 10s) {
        return registry.execute(
            {id, std::move(arguments)},
            {std::chrono::steady_clock::now() + timeout, cancelled});
    }
    void receive(std::string_view json,
                 std::string topic = "home/weather/current",
                 MqttConnectionId connection = 7) {
        exchange.messages.push_back({std::move(topic),
                                     {json.begin(), json.end()},
                                     MqttQoS::AtLeastOnce,
                                     true,
                                     connection});
    }
};

void configuration() {
    const auto invalid = [&](auto change) {
        auto cfg = config();
        change(cfg);
        expectException<std::invalid_argument>([&] { validateConfig(cfg); });
    };
    invalid([](auto &cfg) { cfg.broker.host.clear(); });
    invalid([](auto &cfg) { cfg.broker.port = -1; });
    invalid([](auto &cfg) { cfg.broker.password = "secret"; });
    invalid([](auto &cfg) {
        cfg.music_topic.clear();
        cfg.weather_topic.clear();
    });
    invalid([](auto &cfg) { cfg.music_topic = cfg.weather_topic; });
    invalid([](auto &cfg) { cfg.music_topic = "home/+"; });
    invalid([](auto &cfg) { cfg.weather_topic = "home/#"; });
    invalid([](auto &cfg) {
        cfg.weather_topic = std::string("home\0weather", 12);
    });
    invalid([](auto &cfg) { cfg.weather_topic = "\xc0\x80"; });
    invalid([](auto &cfg) { cfg.music_topic = std::string(65536, 'x'); });

    auto cfg = config();
    cfg.weather_topic.clear();
    Fixture musicOnly(cfg);
    require(musicOnly.registry.catalog().entries().size() == 2 &&
                !musicOnly.registry.catalog().find("weather.current"),
            "An empty weather topic must disable weather only.");
    cfg = config();
    cfg.music_topic.clear();
    Fixture weatherOnly(cfg);
    require(weatherOnly.registry.catalog().entries().size() == 1 &&
                weatherOnly.registry.catalog().find("weather.current") &&
                weatherOnly.exchange.clients == 0 &&
                musicOnly.exchange.clients == 0,
            "Registering an isolated weather binding must avoid creating a "
            "client.");
}

void weather() {
    Fixture fixture;
    fixture.exchange.acknowledgements = {{Operation::Pending},
                                         {Operation::Completed, 0}};
    fixture.receive(R"({"temperature":0})", "unrelated");
    fixture.receive(R"({"temperature":0})", "home/weather/current", 6);
    fixture.receive(R"({"temperature":-12.5,"description":"Снег"})"
                    "\r\n");
    fixture.config.weather_topic = "unused";
    auto result = fixture.execute("weather.current");
    require(result.status == Status::Success && result.reply &&
                result.reply->find("-12.5 °C") != std::string::npos &&
                result.reply->find("Снег") != std::string::npos,
            "Weather must use exact topic and session, preserve a minus sign "
            "and describe conditions.");
    require(fixture.exchange.clients == 1 &&
                fixture.exchange.subscriptions == 1 &&
                fixture.exchange.waits == 2 && fixture.exchange.reads == 3 &&
                fixture.exchange.topic == "home/weather/current" &&
                fixture.exchange.broker.maxPayloadBytes == 16384 &&
                fixture.exchange.state == State::Disconnected,
            "Weather must use a bounded fresh client, retained settings and a "
            "validated SUBACK.");

    fixture.exchange.acknowledgements = {{Operation::Completed, 1}};
    fixture.receive(R"({"temperature":-2})");
    result = fixture.execute("weather.current");
    require(result.status == Status::Success && result.reply &&
                result.reply->find("-2 °C") != std::string::npos &&
                fixture.exchange.clients == 2,
            "The description is optional and each weather request must create "
            "its own client.");
}

void failedWeather() {
    Fixture fixture;
    fixture.exchange.acknowledgements = {{Operation::Rejected}};
    fixture.receive(R"({"temperature":42})");
    require(fixture.execute("weather.current").status == Status::Failed &&
                fixture.exchange.reads == 0,
            "A refused SUBACK must reject even a queued message.");
    fixture.exchange.messages.clear();
    const auto assertMalformed = [&](std::string_view text) {
        fixture.exchange.acknowledgements = {{Operation::Completed, 1}};
        fixture.receive(text);
        const auto result = fixture.execute("weather.current");
        require(result.status == Status::Failed && !result.reply,
                "Malformed weather must fail silently.");
    };
    for (const auto *text :
         {"{}", "[]", "{", R"({"temperature":"2"})", R"({"temperature":true})",
          R"({"temperature":1,"temperature":2})", R"({"temperature":1e9999})",
          R"({"temperature":NaN})", R"({"temperature":-01})",
          R"({"temperature":1.})", R"({"temperature\u0000x":12})",
          R"({"temperature":1} true)",
          R"({"temperature":1,"description":null})",
          R"({"temperature":1,"description":"bad\u0000text"})",
          "{\"temperature\":1,\"description\":\"\xc0\xaf\"}"})
        assertMalformed(text);
    assertMalformed(std::string("{\"temperature\":1}\0", 18));
    assertMalformed(std::string(16385, ' '));
    assertMalformed("{\"temperature\":1,\"description\":\"" +
                    std::string(257, 'x') + "\"}");

    fixture.exchange.acknowledgements = {{Operation::Completed, 1}};
    require(fixture.execute("weather.current", {}, 60ms).status ==
                    Status::Failed &&
                fixture.exchange.broker.connectTimeout <= 60ms,
            "Missing weather data must time out within the action budget.");
    fixture.exchange.refuseConnection = true;
    require(fixture.execute("weather.current").status == Status::Failed,
            "A connection refusal must produce a failed service result.");
}

void music() {
    Fixture fixture;
    fixture.exchange.acknowledgements = {{Operation::Pending},
                                         {Operation::Completed}};
    const auto result = fixture.execute(
        "music.play", {{"query", std::string("джаз \"live\"\\set\n2")}});
    require(
        result.status == Status::Accepted && !result.reply &&
            fixture.exchange.waits == 2 && fixture.exchange.publications == 1 &&
            fixture.exchange.topic == fixture.config.music_topic &&
            fixture.exchange.payload ==
                R"({"command":"play","query":"джаз \"live\"\\set\n2"})" &&
            fixture.exchange.qos == MqttQoS::AtLeastOnce &&
            !fixture.exchange.retain,
        "Only PUBACK means accepted, and query must be encoded as JSON text.");

    fixture.exchange.acknowledgements = {{Operation::Completed}};
    require(fixture.execute("music.play").status == Status::Accepted &&
                fixture.exchange.payload == R"({"command":"play"})",
            "Optional query must be omitted from the wire format.");
    fixture.exchange.acknowledgements = {{Operation::Completed}};
    require(fixture.execute("music.stop").status == Status::Accepted &&
                fixture.exchange.payload == R"({"command":"stop"})" &&
                fixture.exchange.clients == 3,
            "Stop uses its own client and carries only the command.");

    fixture.exchange.acknowledgements = {{Operation::Cancelled}};
    require(fixture.execute("music.stop").status == Status::Failed &&
                fixture.exchange.publications == 4,
            "A cancelled publication must fail with no application retry.");
    fixture.exchange.refusePublish = true;
    require(
        fixture.execute("music.stop").status == Status::Failed &&
            fixture.exchange.publications == 5,
        "A locally rejected publication must fail with no application retry.");
    fixture.exchange.refusePublish = false;
    require(fixture.execute("music.stop", {}, 60ms).status == Status::Failed &&
                fixture.exchange.publications == 6,
            "A missing PUBACK must time out without retrying the command.");
}

void cancellation() {
    Fixture fixture;
    fixture.cancelled = true;
    require(fixture.execute("music.stop").status == Status::Failed &&
                fixture.exchange.clients == 0,
            "Cancellation before invocation must avoid creating a client.");
    fixture.cancelled = false;
    fixture.exchange.onConnect = [&] { fixture.cancelled = true; };
    require(fixture.execute("music.stop").status == Status::Failed &&
                fixture.exchange.publications == 0,
            "Cancellation during connect must prevent an external effect.");
    fixture.cancelled = false;
    fixture.exchange.onConnect = {};
    fixture.exchange.acknowledgements = {{Operation::Completed}};
    fixture.exchange.onWait = [&] { fixture.cancelled = true; };
    require(fixture.execute("music.stop").status == Status::Failed &&
                fixture.exchange.publications == 1 &&
                fixture.exchange.waits == 1,
            "Cancellation while awaiting PUBACK must terminate without another "
            "publication.");
}

} // namespace

int main() {
    try {
        configuration();
        weather();
        failedWeather();
        music();
        cancellation();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
