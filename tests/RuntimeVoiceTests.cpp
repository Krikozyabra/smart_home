#include "DriversZigbeeClient.h"
#include "PersistenceTestSupport.h"
#include "RussianReplyFormatter.h"
#include "VoiceOrchestrator.h"
#include "VoiceTestSupport.h"
#include "cli/StreamCliSink.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <iostream>
#include <limits>
#include <sstream>
#include <thread>

namespace {
using namespace voice_test;
using namespace smart_home::runtime;
using namespace smart_home::nlu;

class ScriptedNlu final : public INluEngine {
  public:
    struct Request {
        HomeContextSnapshot home;
        std::optional<PendingClarification> pending;
        AmbiguityPolicy policy;
    };
    void next(std::vector<NluAction> actions) {
        std::lock_guard<std::mutex> lock(mutex_);
        actions_ = std::move(actions);
    }
    NluResult
    interpret(std::string_view, const HomeContextSnapshot &home,
              const std::optional<PendingClarification> &pending) override {
        requests.add({home, pending, policy_});
        std::lock_guard<std::mutex> lock(mutex_);
        return {std::move(actions_), NluStage::FastRouter, 0};
    }
    void setAmbiguityPolicy(AmbiguityPolicy policy) noexcept override {
        policy_ = policy;
    }
    AmbiguityPolicy ambiguityPolicy() const noexcept override {
        return policy_;
    }
    Observations<Request> requests;

  private:
    std::mutex mutex_;
    std::vector<NluAction> actions_;
    AmbiguityPolicy policy_ = AmbiguityPolicy::Clarify;
};

class Home {
  public:
    explicit Home(const persistence::PersistenceConfig &config,
                  Zigbee2Mqtt *zigbee = nullptr)
        : store(config), devices(store, bus, zigbee, zigbee != nullptr),
          pipeline(voiceConfig(), capture, playback, wake, recognizer, nlu, tts,
                   reactor, bus),
          orchestrator(pipeline, devices, bus, output),
          turns(bus.subscribe<VoiceTurnCompletedEvent>([this](const auto &) {
              require(std::this_thread::get_id() == owner,
                      "turn executed off reactor thread");
              ++completed;
          })) {
        orchestrator.start();
    }
    static VoiceConfig voiceConfig() {
        auto config = testConfig();
        config.clarify_listen_timeout_ms = 500;
        return config;
    }
    template <class F> void waitFor(F predicate) {
        const auto end = std::chrono::steady_clock::now() + 4s;
        while (!predicate() && std::chrono::steady_clock::now() < end)
            reactor.step(40);
        require(predicate(), "timed out waiting for runtime event");
    }
    std::string turn(std::vector<NluAction> actions, bool answering = false,
                     bool question = false) {
        const auto next = completed + 1;
        nlu.next(std::move(actions));
        if (answering)
            capture.add({3200, 3200, 0, 0});
        else
            capture.add({Wake, 3200, 3200, 0, 0});
        waitFor([&] { return completed == next; });
        playback.finished.await(next);
        const auto expected = question ? VoiceState::WaitingClarifyOnset
                                       : VoiceState::ListeningWakeWord;
        require(capture.await([&] { return pipeline.state() == expected; }),
                "reply did not finish playback");
        return tts.phrases.copy().back();
    }
    void committed() {
        require(persistence_test::ready(store.worker()),
                "save result unavailable");
        const auto results = store.worker().collectResults();
        require(results.size() == 1 && results[0].success &&
                    results[0].revision == store.revision(),
                "expected a single complete generation for the turn");
        store.acknowledge(results[0], output);
    }
    events::EventBus bus;
    events::Reactor reactor;
    RuntimeStore store;
    DeviceController devices;
    std::ostringstream lines, errors;
    cli::StreamCliSink output{lines, errors};
    Capture capture;
    Playback playback;
    WakeWord wake;
    Recognizer recognizer;
    ScriptedNlu nlu;
    Synthesizer tts;
    VoicePipeline pipeline;
    VoiceOrchestrator orchestrator;
    const std::thread::id owner = std::this_thread::get_id();
    std::size_t completed = 0;
    events::Subscription turns;
};

void checkFormatter() {
    require(
        formatRussianReply("Light1 / Light2 = -23.5 (75)") ==
            "лайт один лайт два минус двадцать три и пять семьдесят пять",
        "name, fraction, sign or punctuation did not match the TTS contract");
    require(formatRussianReply("1001, 2012, 12000, 0.05!") ==
                "одна тысяча один, две тысячи двенадцать, двенадцать тысяч, "
                "ноль и ноль пять!",
            "Russian scale or fractional leading zero was lost");
    require(formatRussianReply("Какой Light2?") == "Какой лайт два?",
            "Russian clarification text was lost");
    require(formatRussianReply("Temperature: -21°C, 23 °С, 11°C, 0.5°C") ==
                "температура минус двадцать один градус Цельсия, двадцать три "
                "градуса Цельсия, "
                "одиннадцать градусов Цельсия, ноль и пять градуса Цельсия",
            "incorrect Celsius unit or inflection");
    const cli::DeviceOperation read{"temperature.get", OperationType::Read, {}};
    for (const auto value : {std::numeric_limits<double>::infinity(),
                             std::numeric_limits<double>::quiet_NaN()})
        require(describeDeviceResult("Датчик", read, Value{value}) ==
                    "Датчик температура показание недоступно.",
                "non-finite sensor reading was spoken");
    require(describeDeviceResult("Датчик", read, {}) ==
                "Датчик температура показание недоступно.",
            "absent measurement was announced as a successful write");
    cli::DeviceOperation write{"color.set", OperationType::Write, {}};
    require(describeDeviceResult("Лампа", write, {}) ==
                "Лампа. Команда выполнена.",
            "empty write acknowledgement lost");
    write.arguments = {10, 20, 30};
    require(describeDeviceResult("Лампа", write, {}) ==
                "Лампа. Команда выполнена.",
            "a single component was announced as a complete result");
    require(describeDeviceResult("Лампа", write, Value{Color{1, 2, 3}}) ==
                "Лампа цвет 1, 2, 3.",
            "returned RGB value should take precedence");
}

void applyAndRestore(const persistence::PersistenceConfig &config) {
    {
        Home h(config);
        const auto initial = h.devices.homeContext();
        const auto reply =
            h.turn({AddOrUpdateRoomAction{"office", "Кабинет"},
                    AddDeviceRequestAction{"office", "Пожелание"},
                    GroupOperationAction{
                        "office", "brightness", "brightness.set", {75}},
                    DeviceOperationAction{1, "on_off.set", {true}},
                    DeviceOperationAction{1, "color.set", {Color{10, 20, 30}}},
                    DeviceOperationAction{3, "brightness.set", {10}},
                    ReadStatusAction{3, "", "temperature"},
                    AssignDeviceRoomAction{2, "living_room"},
                    SetAmbiguityPolicyAction{AmbiguityPolicy::ApplyToGroup},
                    SystemAction{SystemAction::Kind::Save}});
        require(
            reply.find("лайт один яркость семьдесят пять") != reply.npos &&
                reply.find("лайт два яркость семьдесят пять") != reply.npos &&
                reply.find("температура двадцать три") != reply.npos &&
                reply.find("цвет десять, двадцать, тридцать") != reply.npos &&
                reply.find("Назначена комната Гостиная.") != reply.npos &&
                reply.find("Ошибка выполнения") != reply.npos &&
                reply.find("Сохранение запрошено") != reply.npos,
            "voice reply lost a value, a partial failure, or the save "
            "status: " +
                reply);
        require(h.nlu.requests.copy().front().home.rooms.size() ==
                        initial.rooms.size() &&
                    h.nlu.requests.copy().front().home.devices.empty(),
                "missing initial home context");
        h.committed(); // Capacity one, despite multiple writes, topology edits
                       // and explicit save.
        const auto changed = h.devices.homeContext();
        require(changed.devices.size() == 3 &&
                    changed.devices[0].room_id == "office" &&
                    changed.devices[1].room_id == "living_room" &&
                    changed.devices[0].name == "Light1" &&
                    std::get<int>(changed.devices[1].properties.at(
                        "brightness.level")) == 75 &&
                    changed.topology_revision ==
                        initial.topology_revision + 1 &&
                    changed.state_revision == initial.state_revision + 1,
                "inconsistent result of voice plan");
        h.devices.device(2, {"brightness.set", OperationType::Write, {63}},
                         h.output);
        h.committed();
        h.turn({SystemAction{SystemAction::Kind::Scan},
                GroupOperationAction{"", "brightness", "brightness.get", {}},
                ReadStatusAction{{}, "office", ""}});
        const auto request = h.nlu.requests.copy().back();
        require(request.policy == AmbiguityPolicy::ApplyToGroup &&
                    request.home.topology_revision ==
                        changed.topology_revision &&
                    request.home.state_revision == changed.state_revision + 1 &&
                    std::get<int>(request.home.devices[1].properties.at(
                        "brightness.level")) == 63,
                "console change or ambiguity policy did not reach the next "
                "inference");
        require(static_cast<bool>(h.store.worker().reserve()),
                "read or repeated scan queued an extra save");
        require(h.turn({ReadStatusAction{{}, "unknown_room", "brightness"}}) ==
                    "Нет подходящих устройств.",
                "unknown room read did not report an empty selection");
        h.turn({DeviceOperationAction{2, "brightness.set", {10}},
                DeviceOperationAction{2, "brightness.set", {63}}});
        require(static_cast<bool>(h.store.worker().reserve()),
                "unchanged net state queued an extra save");
    }
    RuntimeStore reopened(config);
    events::EventBus bus;
    DeviceController restored(reopened, bus);
    const auto home = restored.homeContext();
    require(home.devices.size() == 3 && home.rooms.size() == 3 &&
                home.devices[2].room_id == "office" &&
                std::get<bool>(home.devices[0].properties.at("on_off.state")) &&
                std::get<int>(
                    home.devices[1].properties.at("brightness.level")) == 63,
            "voice topology and properties were not restored together");
}

void clarificationAndFailure(const persistence::PersistenceConfig &config) {
    Home h(config);
    h.devices.scan(h.output);
    h.committed();
    PendingClarification pending;
    pending.clarification_id = 19;
    pending.candidate_device_ids = {1, 2};
    const ClarifyAction ask{"Light1 или Light2?", pending};
    const auto revision = h.store.revision();
    {
        auto held = h.store.worker().reserve();
        require(static_cast<bool>(held), "could not occupy the only save slot");
        const auto refused =
            h.turn({SetAmbiguityPolicyAction{AmbiguityPolicy::Reject},
                    AddOrUpdateRoomAction{"new", "Новая"},
                    DeviceOperationAction{1, "brightness.set", {70}}});
        require(refused.find("Очередь сохранения заполнена") != refused.npos &&
                    !h.store.graph().getRoom("new") &&
                    h.store.revision() == revision,
                "full queue failed to reject the whole turn");
        require(h.turn({ask}, false, true) == "лайт один или лайт два?",
                "unspoken clarification");
        require(
            h.turn({ReadStatusAction{1, "", "brightness"}}, true) ==
                "лайт один яркость пятьдесят.",
            "clarification answer did not complete without another wake word");
        const auto request = h.nlu.requests.copy().back();
        require(request.pending && request.pending->clarification_id == 19 &&
                    request.policy == AmbiguityPolicy::Clarify,
                "incorrect pending context or rejected policy applied");
        require(h.turn({RejectAction{"Light2 (75) недоступен."}}) ==
                    "лайт два семьдесят пять недоступен.",
                "unformatted rejection");
        bool expired = false;
        const auto timeout = h.bus.subscribe<VoiceClarifyTimedOutEvent>(
            [&](const auto &) { expired = true; });
        h.turn({ask}, false, true);
        h.waitFor([&] { return expired; });
        h.turn({ReadStatusAction{{}, "", "temperature"}});
        require(!h.nlu.requests.copy().back().pending &&
                    h.store.revision() == revision,
                "expired context or read-only turn mutated state");
    }
    h.wake.failed = true;
    h.capture.add({Wake});
    h.waitFor([&] { return h.pipeline.state() == VoiceState::Stopped; });
    require(h.errors.str().find("OWW failed") != std::string::npos &&
                h.capture.stops == 1,
            "voice failure did not stop capture or report its cause");
    h.reactor.post(h.bus,
                   VoiceTurnCompletedEvent{
                       1000,
                       "",
                       {{DeviceOperationAction{1, "brightness.set", {5}}}},
                       false});
    h.reactor.step(0);
    require(h.store.revision() == revision,
            "queued turn ran after voice stopped");
    h.devices.device(1, {"brightness.set", OperationType::Write, {72}},
                     h.output);
    h.committed();
    require(h.store.revision() == revision + 1,
            "console could not save after voice failure");
}
void contextFailureDuringTurn(const persistence::PersistenceConfig &config) {
    Home h(config);
    h.devices.scan(h.output);
    h.committed();
    // Model a partial graph change: the next context contains a device without
    // a driver.
    h.store.graph().addDevice({99, "Неполное устройство"});
    h.nlu.next({DeviceOperationAction{1, "brightness.set", {72}}});
    h.capture.add({Wake, 3200, 3200, 0, 0});
    h.waitFor([&] { return h.completed == 1; });
    require(h.pipeline.state() == VoiceState::Stopped &&
                h.errors.str().find("home context") != std::string::npos &&
                h.playback.finished.copy().empty(),
            "nested context failure must stop voice without speaking a success "
            "reply");
    h.store.graph().deleteDevice(99);
    h.devices.device(1, {"brightness.get", OperationType::Read, {}}, h.output);
    require(h.lines.str().find("brightness.get: 72") != std::string::npos,
            "console lost the change applied before voice stopped");
    h.devices.save(h.output);
    h.committed();
}

void zigbeeTurn(const persistence::PersistenceConfig &config) {
    test::ZigbeeClient client;
    Zigbee2MqttCatalog catalog;
    Zigbee2Mqtt adapter(client, catalog);
    Home h(config, &adapter);
    h.devices.scan(h.output);
    h.committed();

    const std::string devices = R"([
      {"ieee_address":"0x0000000000000001","friendly_name":"Лампа",
       "type":"Router","supported":true,"interview_state":"SUCCESSFUL",
       "definition":{"exposes":[{"type":"numeric","name":"brightness",
                        "property":"brightness","access":7}]}},
      {"ieee_address":"0x0000000000000002","friendly_name":"Светильник",
       "type":"Router","supported":true,"interview_state":"SUCCESSFUL",
       "definition":{"exposes":[{"type":"numeric","name":"brightness",
                        "property":"brightness","access":5}]}}
    ])";
    const mqtt::MqttMessage catalog_message{"zigbee2mqtt/bridge/devices",
                                            {devices.begin(), devices.end()}};
    require(catalog.update(catalog_message),
            "Cannot load the catalog for a voice turn");
    const auto before = h.devices.homeContext();
    unsigned changes = 0;
    const auto subscription =
        h.bus.subscribe<HomeChangedEvent>([&](const auto &) { ++changes; });
    const auto reply = h.turn(
        {AddOrUpdateRoomAction{"office", "Кабинет"},
         AddDeviceRequestAction{"office", "Пожелание"},
         GroupOperationAction{"", "brightness", "brightness.set", {75}}});
    const auto after = h.devices.homeContext();
    require(
        reply.find("лайт один яркость семьдесят пять.") != reply.npos &&
            reply.find("Лампа. Команда принята к отправке.") != reply.npos &&
            reply.find("Светильник. Ошибка выполнения команды.") !=
                reply.npos &&
            client.publications.size() == 1 && changes == 1 &&
            after.topology_revision == before.topology_revision + 1 &&
            after.state_revision == before.state_revision + 1 &&
            after.devices.size() == 5 && after.devices[3].room_id == "office" &&
            after.devices[3].name == "Лампа" &&
            std::get<int>(after.devices[3].properties.at("brightness.level")) ==
                50,
        "A mixed voice turn must distinguish per-target results and save once");
    h.committed();

    const std::string report = R"({"brightness":191})";
    const auto lamp_id = after.devices[3].id;
    const std::vector<mqtt::MqttMessage> reports{
        {"zigbee2mqtt/Лампа", {report.begin(), report.end()}}};
    require(h.devices.applyZigbee(reports, h.output) && changes == 2,
            "Accepted telemetry must publish one home change");
    h.committed();
    require(h.turn({ReadStatusAction{lamp_id, "office", "brightness"}}) ==
                "Лампа яркость семьдесят пять.",
            "Voice read must speak the live reported value");
    const auto request = h.nlu.requests.copy().back();
    require(request.home.topology_revision == after.topology_revision &&
                request.home.state_revision == after.state_revision + 1 &&
                std::get<int>(request.home.devices[3].properties.at(
                    "brightness.level")) == 75 &&
                client.publications.size() == 1,
            "Telemetry must refresh the voice context and local read must not "
            "publish");
}
} // namespace

int main() {
    try {
        checkFormatter();
        persistence_test::Directory disk, ram("/dev/shm");
        applyAndRestore({disk.path / "turns", ram.path, 1});
        clarificationAndFailure({disk.path / "dialogue", ram.path, 1});
        contextFailureDuringTurn({disk.path / "context", ram.path, 1});
        zigbeeTurn({disk.path / "zigbee", ram.path, 1});
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
