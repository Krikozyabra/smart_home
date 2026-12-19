#include "../nlu/src/Testing.h"
#include "DriversZigbeeClient.h"
#include "PersistenceTestSupport.h"
#include "RussianReplyFormatter.h"
#include "VoiceOrchestrator.h"
#include "VoiceTestSupport.h"
#include "cli/StreamCliSink.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <cstdlib>
#include <future>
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
    void next(std::vector<NluAction> actions,
              std::optional<SynonymGuess> guess = {}) {
        std::lock_guard<std::mutex> lock(mutex_);
        actions_ = std::move(actions);
        guess_ = guess;
    }
    NluResult
    interpret(std::string_view, const HomeContextSnapshot &home,
              const std::optional<PendingClarification> &pending) override {
        requests.add({home, pending, policy_});
        std::lock_guard<std::mutex> lock(mutex_);
        return {std::move(actions_),
                guess_ ? NluStage::LlamaFallback : NluStage::FastRouter, 0,
                std::exchange(guess_, std::nullopt)};
    }
    void resolveGuess(std::uint64_t id, bool confirmed) override {
        decisions.add({id, confirmed});
    }
    void setAmbiguityPolicy(AmbiguityPolicy policy) noexcept override {
        policy_ = policy;
    }
    AmbiguityPolicy ambiguityPolicy() const noexcept override {
        return policy_;
    }
    Observations<Request> requests;
    Observations<std::pair<std::uint64_t, bool>> decisions;

  private:
    std::mutex mutex_;
    std::vector<NluAction> actions_;
    std::optional<SynonymGuess> guess_;
    AmbiguityPolicy policy_ = AmbiguityPolicy::Clarify;
};

class Home {
  public:
    explicit Home(const persistence::PersistenceConfig &config,
                  Zigbee2Mqtt *zigbee = nullptr, ActionSettings settings = {},
                  VoiceConfig config_voice = voiceConfig(),
                  std::function<std::unique_ptr<INluEngine>()> make_engine = {})
        : services(std::move(settings)), store(config),
          devices(store, bus, zigbee, zigbee != nullptr),
          engine(make_engine ? make_engine() : nullptr),
          pipeline(config_voice, capture, playback, wake, recognizer,
                   engine ? *engine : nlu, tts, reactor, bus),
          orchestrator(pipeline, devices, bus, output, reactor, services),
          turns(
              bus.subscribe<VoiceTurnCompletedEvent>([this](const auto &event) {
                  require(std::this_thread::get_id() == owner,
                          "turn executed off reactor thread");
                  last_turn = event.turn_id;
                  last_stage = event.nlu_result.used_stage;
                  last_guess = event.nlu_result.guess;
                  ++completed;
              })),
          outcomes(bus.subscribe<VoiceCancelEvent>(
              [this](const auto &event) { last_outcome = event; })) {
        clock.attach(pipeline);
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
        waitFor([&] { return playback.finished.copy().size() == next; });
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
        bus.publish(results[0]);
    }
    bool guess(std::vector<NluAction> actions,
               std::optional<bool> expect_window = true) {
        const auto next = completed + 1;
        last_outcome.reset();
        nlu.next(std::move(actions), SynonymGuess{next + 100, 0.95f});
        capture.add({Wake, 3200, 3200, 0, 0});
        waitFor([&] { return completed == next; });
        waitFor([&] {
            const auto state = pipeline.state();
            if (expect_window)
                return state == (*expect_window
                                     ? VoiceState::WaitingCancelOnset
                                     : VoiceState::ListeningWakeWord);
            return state == VoiceState::WaitingCancelOnset ||
                   state == VoiceState::ListeningWakeWord;
        });
        return pipeline.state() == VoiceState::WaitingCancelOnset;
    }
    void expire() {
        last_outcome.reset();
        clock.ms += 5000;
        capture.addAt(clock.at(clock.ms), {0});
        waitFor([&] { return last_outcome.has_value(); });
        require(last_outcome->turn_id == last_turn &&
                    last_outcome->outcome == CancelOutcome::Elapsed,
                "unexpected window outcome");
    }
    void cancel() {
        const auto replies = playback.finished.copy().size();
        recognizer.script = {"Отмени!"};
        capture.add({3200, 3200, 0, 0});
        waitFor([&] {
            return last_outcome && playback.finished.copy().size() > replies &&
                   pipeline.state() == VoiceState::ListeningWakeWord;
        });
        require(last_outcome->outcome == CancelOutcome::Cancelled &&
                    last_outcome->turn_id == last_turn,
                "cancellation did not refer to its own turn");
    }
    void decision(std::size_t count, bool success) {
        waitFor([&] { return nlu.decisions.copy().size() >= count; });
        const auto items = nlu.decisions.copy();
        require(items.size() == count &&
                    items.back().first == completed + 100 &&
                    items.back().second == success,
                "incorrect decision or guess id");
        waitFor(
            [&] { return pipeline.state() == VoiceState::ListeningWakeWord; });
    }
    int brightness(std::size_t index) {
        return std::get<int>(
            devices.homeContext().devices.at(index).properties.at(
                "brightness.level"));
    }
    ActionSettings services;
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
    std::unique_ptr<INluEngine> engine;
    Synthesizer tts;
    WindowClock clock;
    VoicePipeline pipeline;
    VoiceOrchestrator orchestrator;
    const std::thread::id owner = std::this_thread::get_id();
    std::size_t completed = 0;
    std::uint64_t last_turn = 0;
    NluStage last_stage = NluStage::None;
    std::optional<SynonymGuess> last_guess;
    std::optional<VoiceCancelEvent> last_outcome;
    events::Subscription turns, outcomes;
};

void learnAndRestart(const persistence::PersistenceConfig &storage,
                     const std::string &encoder) {
    persistence_test::Directory models;
    NluConfig config;
    config.fast_model_path = encoder;
    config.fast_vocab_path = (models.path / "vocab.txt").string();
    config.fast_intents_path = (models.path / "intents.tsv").string();
    config.command_pool_path = storage.state_dir / "nlu-pool.bin";
    config.fast_path_threshold = .97F;
    persistence_test::writeFile(
        config.fast_vocab_path,
        "[PAD]\n[UNK]\n[CLS]\n[SEP]\nгостиной\nсвет\n##а\nлампу\nярче\n");
    persistence_test::writeFile(config.fast_intents_path,
                                "increase_brightness\tсделай лампу в гостиной "
                                "ярче\nturn_off\tвыключи свет\n");
    std::atomic<int> choices{0};
    const auto make_engine = [&] {
        nlu::detail::FallbackTestHooks hooks;
        hooks.score = [&](auto, const auto &candidates) {
            ++choices;
            std::vector<float> logits(candidates.size() + 1, 0.F);
            for (std::size_t i = 0; i < candidates.size(); ++i)
                if (candidates[i].phrase == "сделай лампу в гостиной ярче")
                    logits[i] = 10.F;
            return logits;
        };
        return std::make_unique<CascadeNluEngine>(
            nlu::detail::NluTestAccess::createWithEncoder(config,
                                                          std::move(hooks)));
    };
    const auto say = [](Home &h, bool expect_guess) {
        const auto next = h.completed + 1;
        h.recognizer.script = {"Добавь света в гостиной"};
        h.capture.add({Wake, 3200, 3200, 0, 0});
        h.waitFor([&] {
            return h.completed == next &&
                   h.pipeline.state() == (expect_guess
                                              ? VoiceState::WaitingCancelOnset
                                              : VoiceState::ListeningWakeWord);
        });
        require(h.last_guess.has_value() == expect_guess &&
                    h.last_stage == (expect_guess ? NluStage::LlamaFallback
                                                  : NluStage::FastRouter),
                "wrong stage in speech-to-device integration");
        h.committed();
    };
    {
        Home h(storage, nullptr, {}, Home::voiceConfig(), make_engine);
        h.devices.scan(h.output);
        h.committed();
        const std::vector<NluAction> move{
            AssignDeviceRoomAction{2, "bathroom"}};
        const auto moved = h.devices.runVoiceBatch(
            move, h.output, [&](const auto &apply) { apply(move.front()); });
        require(moved.succeeded,
                "failed to isolate the lamp in the living room");
        h.committed();
        h.devices.device(1, {"brightness.set", OperationType::Write, {30}},
                         h.output);
        h.committed();
        say(h, true);
        require(h.brightness(0) == 40 && choices == 1,
                "guess did not apply 30 → 40");
        h.cancel();
        h.committed();
        require(h.brightness(0) == 30, "cancel did not restore 30");
        say(h, true);
        require(h.brightness(0) == 40 && choices == 2,
                "cancelled phrase was learned");
        h.expire();
        h.waitFor([&] {
            return h.pipeline.state() == VoiceState::ListeningWakeWord;
        });
        require(!std::filesystem::exists(config.command_pool_path),
                "single confirmation bypassed the save batch");
        h.orchestrator.stop();
        h.engine->flushCommandPool();
    }
    {
        Home h(storage, nullptr, {}, Home::voiceConfig(), make_engine);
        require(h.brightness(0) == 40,
                "restart did not recover the executed command");
        h.devices.device(1, {"brightness.set", OperationType::Write, {58}},
                         h.output);
        h.committed();
        say(h, false);
        require(
            h.brightness(0) == 68 && choices == 2,
            "learned command did not resolve 58 → 68 without a new LLM call");
    }
}

void cancelAndConfirm(const persistence::PersistenceConfig &config) {
    Home h(config);
    h.devices.scan(h.output);
    h.committed();
    h.devices.device(1, {"brightness.set", OperationType::Write, {30}},
                     h.output);
    h.committed();
    const GroupOperationAction both{
        "living_room", "brightness", "brightness.set", {40}};
    h.guess({both, DeviceOperationAction{1, "brightness.set", {75}}});
    h.committed();
    require(h.brightness(0) == 75 && h.brightness(1) == 40 &&
                h.nlu.decisions.copy().empty(),
            "execution must precede the window");
    h.cancel();
    h.decision(1, false);
    h.committed();
    require(h.brightness(0) == 30 && h.brightness(1) == 50 &&
                h.nlu.requests.copy().size() == 1,
            "wrong reverse order or group state");
    const auto old = *h.last_outcome;
    h.guess({both});
    h.committed();
    h.bus.publish(old);
    h.devices.device(2, {"brightness.set", OperationType::Write, {87}},
                     h.output);
    h.committed();
    h.cancel();
    h.decision(2, false);
    h.committed();
    require(h.brightness(0) == 30 && h.brightness(1) == 87 &&
                h.tts.phrases.copy().back().find("пропускаю") !=
                    std::string::npos,
            "later command was overwritten");
    h.guess({both});
    h.committed();
    h.bus.publish(old);
    h.expire();
    h.decision(3, true);
    h.bus.publish(*h.last_outcome);
    h.bus.publish(VoiceCancelEvent{h.last_turn, CancelOutcome::Cancelled});
    require(h.brightness(0) == 40 && h.brightness(1) == 40 &&
                h.nlu.decisions.copy().size() == 3,
            "duplicate or stale outcome applied");
    {
        auto held = h.store.worker().reserve();
        h.guess({DeviceOperationAction{1, "brightness.set", {10}}}, false);
        h.decision(4, false);
        require(held && h.brightness(0) == 40, "busy queue applied a guess");
    }
    h.guess({DeviceOperationAction{1, "brightness.set", {20}},
             DeviceOperationAction{3, "brightness.set", {70}}});
    h.committed();
    h.expire();
    h.decision(5, false);
    require(h.brightness(0) == 20,
            "partial successful action reverted automatically");
    h.guess({DeviceOperationAction{1, "brightness.set", {25}},
             DeviceOperationAction{3, "brightness.set", {70}}});
    h.committed();
    require(h.brightness(0) == 25, "partial success was not applied");
    h.cancel();
    h.decision(6, false);
    h.committed();
    require(h.brightness(0) == 20, "partial success could not be undone");
    h.guess({both});
    h.committed();
    auto held = h.store.worker().reserve();
    h.cancel();
    h.decision(7, false);
    require(held && h.brightness(0) == 40 &&
                h.tts.phrases.copy().back().find("заполнена") !=
                    std::string::npos,
            "undo failed without reporting busy queue");
}

void cancelScenario(const persistence::PersistenceConfig &config) {
    ActionSettings settings;
    std::atomic<int> calls{0};
    settings.registry.add({"test.play", "Плеер", {"Играй"}, {}},
                          [&](const auto &, const auto &) {
                              ++calls;
                              return actions::ActionResult{
                                  actions::ActionResult::Status::Accepted, {}};
                          });
    const ServiceAction play{"test.play", {}};
    settings.scenarios.emplace(
        "day", std::vector<NluAction>{
                   DeviceOperationAction{1, "brightness.set", {32}}, play});
    Home h(config, nullptr, std::move(settings));
    h.devices.scan(h.output);
    h.committed();
    h.guess({ServiceAction{"day", {}}});
    h.committed();
    require(h.brightness(0) == 32 && calls == 1,
            "scenario not executed before window");
    h.cancel();
    h.decision(1, false);
    h.committed();
    require(h.brightness(0) == 50 && calls == 1 &&
                h.tts.phrases.copy().back().find("Не все действия") !=
                    std::string::npos,
            "irreversible step replayed or hidden");
    h.guess({play});
    h.expire();
    h.decision(2, false);
    require(calls == 2, "accepted service was repeated");
}

void cancelRoomCreation(const persistence::PersistenceConfig &config) {
    {
        Home h(config);
        h.devices.scan(h.output);
        h.committed();
        const AddOrUpdateRoomAction create{"study", "Кабинет"};
        const AssignDeviceRoomAction move{1, "study"};
        h.guess({create, move});
        h.committed();
        auto current = h.store.graph().getDeviceRoom(1);
        require(current && current->id == "study",
                "guess did not assign the room");
        h.cancel();
        h.decision(1, false);
        h.committed();
        current = h.store.graph().getDeviceRoom(1);
        require(!h.store.graph().getRoom("study") && current &&
                    current->id == "living_room",
                "assignment must be undone before removing the new room");

        // Пользователь меняет состояние после ответа, пока окно открыто.
        const auto edit = [&](NluAction action) {
            const auto result = h.devices.runVoiceBatch(
                {action}, h.output, [&](const auto &apply) { apply(action); });
            require(result.succeeded, "later room edit failed");
            h.committed();
        };
        h.guess({create});
        h.committed();
        edit(move);
        h.cancel();
        h.decision(2, false);
        current = h.store.graph().getDeviceRoom(1);
        require(current && current->id == "study" &&
                    h.store.pendingSaves() == 0,
                "undo detached a new occupant");

        h.guess({AddOrUpdateRoomAction{"hall", "Холл"},
                 AddOrUpdateRoomAction{"hall", "Зал"}});
        h.committed();
        edit(AddOrUpdateRoomAction{"hall", "Холл"});
        h.cancel();
        h.decision(3, false);
        require(h.store.pendingSaves() == 0,
                "undo modified a room that had been renamed");
    }
    Home restarted(config);
    const auto hall = restarted.store.graph().getRoom("hall");
    const auto assigned = restarted.store.graph().getDeviceRoom(1);
    require(hall && hall->name == "Холл" && assigned && assigned->id == "study",
            "room conflict resolution did not survive restart");
}

void rejectAssignmentWithoutOriginalRoom(
    const persistence::PersistenceConfig &config) {
    {
        Home h(config);
        h.devices.scan(h.output);
        h.committed();
        h.store.graph().removeDeviceFromRoom(1);
        require(!h.store.graph().getDeviceRoom(1),
                "expected an unassigned device");
        const auto revision = h.store.revision();
        const bool window =
            h.guess({AssignDeviceRoomAction{1, "bathroom"}}, std::nullopt);
        require(!h.store.graph().getDeviceRoom(1) &&
                    h.store.revision() == revision &&
                    h.store.pendingSaves() == 0,
                "guess changed the graph without an original room to restore");
        if (window)
            h.expire();
        h.decision(1, false);
    }
    Home restarted(config);
    const auto room = restarted.store.graph().getDeviceRoom(1);
    require(room && room->id == "living_room",
            "rejected assignment changed the committed room");
}

void waitForSave(const persistence::PersistenceConfig &config) {
    Home h(config);
    h.devices.scan(h.output);
    h.committed();
    h.devices.save(h.output);
    h.guess({SystemAction{SystemAction::Kind::Save}});
    h.expire();
    require(h.nlu.decisions.copy().empty(),
            "explicit save was not yet confirmed");
    std::vector<persistence::SaveResult> results;
    while (results.size() < 2) {
        require(persistence_test::ready(h.store.worker()),
                "save result missing");
        for (const auto &result : h.store.worker().collectResults())
            results.push_back(result);
    }
    require(results.size() == 2 &&
                results.front().revision == results.back().revision,
            "expected two save attempts of the same revision");
    h.store.acknowledge(results.front(), h.output);
    h.bus.publish(results.front());
    require(h.nlu.decisions.copy().empty(),
            "an unrelated save completed the guess");
    results.back().success = false; // Доставляем ошибку именно второго снимка.
    h.store.acknowledge(results.back(), h.output);
    h.bus.publish(results.back());
    h.decision(1, false);
}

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

void zigbeeTurn(const persistence::PersistenceConfig &config,
                const std::filesystem::path &faults) {
    test::ZigbeeClient client;
    Zigbee2MqttCatalog catalog;
    Zigbee2Mqtt adapter(client, catalog);
    auto voice_config = Home::voiceConfig();
    voice_config.turn_response_timeout_ms = 800;
    Home h(config, &adapter, {}, voice_config);
    h.devices.scan(h.output);
    h.committed();
    const auto brightnessReport = [](int raw) {
        const auto payload = "{\"brightness\":" + std::to_string(raw) + "}";
        mqtt::MqttMessage message{"zigbee2mqtt/Лампа",
                                  {payload.begin(), payload.end()}};
        message.received_at = std::chrono::steady_clock::now();
        return message;
    };
    const auto reportBrightness = [&](int raw) {
        return h.devices.applyZigbee({brightnessReport(raw)}, h.output);
    };
    const auto isBrightnessWrite = [](const mqtt::MqttMessage &message,
                                      std::string_view payload) {
        return message.topic == "zigbee2mqtt/Лампа/set" &&
               std::string(message.payload.begin(), message.payload.end()) ==
                   payload;
    };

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

    const auto lamp_id = after.devices[3].id;
    std::size_t decisions = 0;
    const bool window = h.guess(
        {DeviceOperationAction{lamp_id, "brightness.set", {25}}}, std::nullopt);
    require(
        client.publications.size() == 1 && h.brightness(3) == 50 &&
            h.store.pendingSaves() == 0,
        "guess sent a Zigbee write without a current brightness to restore");
    if (window)
        h.expire();
    h.decision(++decisions, false);

    require(reportBrightness(191) && changes == 2,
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

    const DeviceOperationAction dim{lamp_id, "brightness.set", {50}};
    h.guess({dim});
    require(client.publications.size() == 2 &&
                isBrightnessWrite(client.publications.back(),
                                  R"({"brightness":127})"),
            "the brightness guess did not send the expected write");
    client.operations.at(2) = mqtt::MqttOperationStatus::Completed;
    adapter.pollCompletions();
    require(client.operations.count(2) == 0,
            "the adapter did not consume the PUBACK");
    h.expire();
    h.decision(++decisions, false);
    require(h.brightness(3) == 75, "PUBACK changed local brightness");
    h.guess({dim});
    h.expire();
    require(h.nlu.decisions.copy().size() == decisions,
            "silence alone confirmed a publication");
    require(reportBrightness(127), "live report rejected");
    require(h.brightness(3) == 50 && h.store.pendingSaves() == 1 &&
                h.pipeline.state() == VoiceState::ProcessingTurn,
            "late live report did not wait for its snapshot");
    h.committed();
    h.decision(++decisions, true);
    h.guess({DeviceOperationAction{lamp_id, "brightness.set", {75}}});
    require(reportBrightness(191), "live report rejected");
    h.committed();
    require(h.nlu.decisions.copy().size() == decisions,
            "telemetry alone confirmed a guess");
    h.expire();
    h.decision(++decisions, true);
    const auto before_undo = client.publications.size();
    h.guess({dim});
    require(
        reportBrightness(191) && h.store.pendingSaves() == 0,
        "repeat of the original brightness was rejected or changed the state");
    require(reportBrightness(127), "live report rejected before undo");
    h.committed();
    h.cancel();
    h.decision(++decisions, false);
    require(
        client.publications.size() == before_undo + 2 &&
            isBrightnessWrite(client.publications.back(),
                              R"({"brightness":191})") &&
            h.brightness(3) == 50,
        "old brightness reported before confirmation prevented Zigbee undo");
    require(reportBrightness(191), "undo report rejected");
    h.committed();

    const auto queued_before_write = brightnessReport(127);
    h.guess({dim});
    h.expire();
    require(h.devices.applyZigbee({queued_before_write}, h.output),
            "queued Zigbee report rejected");
    h.committed();
    h.decision(++decisions, false);
    require(reportBrightness(191),
            "baseline report after queued telemetry rejected");
    h.committed();

    const auto before_cancel = client.publications.size();
    h.guess({dim});
    h.cancel();
    h.decision(++decisions, false);
    require(client.publications.size() == before_cancel + 1 &&
                h.brightness(3) == 75,
            "undo was sent before the device reported applying the guess");
    const auto replies_before_undo = h.playback.finished.copy().size();
    const auto resets_before_undo = h.wake.resets.load();
    require(reportBrightness(127), "live report after cancellation rejected");
    h.committed();
    h.waitFor([&] {
        return h.playback.finished.copy().size() > replies_before_undo &&
               h.wake.resets > resets_before_undo &&
               h.pipeline.state() == VoiceState::ListeningWakeWord;
    });
    require(client.publications.size() == before_cancel + 2 &&
                isBrightnessWrite(client.publications.back(),
                                  R"({"brightness":191})") &&
                h.brightness(3) == 50 &&
                h.tts.phrases.copy().back().find(
                    "Восстановление принято к отправке.") !=
                    std::string::npos &&
                h.nlu.decisions.copy().size() == decisions,
            "late application after cancellation did not restore the original "
            "brightness");
    require(reportBrightness(191), "late undo report rejected");
    h.committed();

    const auto before_superseded = client.publications.size();
    h.guess({dim});
    h.cancel();
    h.decision(++decisions, false);
    h.devices.device(lamp_id, {"brightness.set", OperationType::Write, {80}},
                     h.output);
    require(client.publications.size() == before_superseded + 2 &&
                isBrightnessWrite(client.publications.back(),
                                  R"({"brightness":203})") &&
                h.brightness(3) == 75,
            "the newer command was not sent for the cancelled target");
    require(reportBrightness(127), "report from the cancelled write rejected");
    h.committed();
    require(client.publications.size() == before_superseded + 2 &&
                h.brightness(3) == 50,
            "the cancelled write sent an undo over the newer command");
    require(reportBrightness(203), "report from the newer write rejected");
    h.committed();
    require(client.publications.size() == before_superseded + 2 &&
                h.brightness(3) == 80 &&
                h.nlu.decisions.copy().size() == decisions,
            "the cancelled guess affected the newer write");

    h.guess({dim});
    h.expire();
    require(h.devices.applyZigbee(
                {brightnessReport(127), brightnessReport(178)}, h.output),
            "Zigbee report batch rejected");
    h.committed();
    h.decision(++decisions, false);
    require(h.brightness(3) == 70, "the batch's final report did not prevail");

    h.guess({dim});
    h.expire();
    const auto failed_revision = h.store.revision() + 1;
    const auto prepare_failure =
        faults / ("prepare-" + std::to_string(failed_revision) + ".fail");
    persistence_test::writeFile(prepare_failure, "");
    require(
        reportBrightness(127) && h.brightness(3) == 50 &&
            h.store.revision() == failed_revision &&
            h.store.pendingSaves() == 0 &&
            h.lines.str().find("Save preparation failed") != std::string::npos,
        "late report did not reach the injected snapshot preparation failure");
    h.decision(++decisions, false);
    require(std::filesystem::remove(prepare_failure),
            "could not clear the snapshot preparation fault");
    require(reportBrightness(178),
            "baseline report after preparation failure rejected");
    h.committed();

    h.guess({dim});
    h.expire();
    require(std::filesystem::create_directory(config.state_dir / "CURRENT.tmp"),
            "could not block publication of the late report snapshot");
    require(reportBrightness(127), "late live report rejected");
    require(h.brightness(3) == 50 && h.store.pendingSaves() == 1 &&
                h.nlu.decisions.copy().size() == decisions &&
                h.pipeline.state() == VoiceState::ProcessingTurn,
            "late Zigbee confirmation bypassed the pending save result");
    require(persistence_test::ready(h.store.worker()),
            "late report save result unavailable");
    const auto results = h.store.worker().collectResults();
    require(results.size() == 1 &&
                results.front().revision == h.store.revision() &&
                !results.front().success,
            "expected the failed snapshot queued by the late report");
    h.store.acknowledge(results.front(), h.output);
    h.bus.publish(results.front());
    h.decision(++decisions, false);
}
using Result = actions::ActionResult;

void configuredCommands(const persistence::PersistenceConfig &config) {
    persistence_test::Directory input;
    const auto path = input.path / "actions.json";
    persistence_test::writeFile(path, R"({
      "replies":[{"id":"local.name","phrases":["Как тебя зовут"],"reply":"Нафаня."}],
      "scenarios":[
        {"id":"local.day","phrases":["Доброе утро"],"actions":[
          {"action":"service","id":"assistant.greeting","arguments":{}},
          {"action":"group","room_id":"living_room","ability_id":"brightness","operation_id":"brightness.set","arguments":[60]},
          {"action":"service","id":"local.name","arguments":{}}
        ]},
        {"id":"local.missing","phrases":["Вечер"],"actions":[
          {"action":"device","device_id":1,"operation_id":"brightness.set","arguments":[12]},
          {"action":"device","device_id":999,"operation_id":"brightness.set","arguments":[12]}
        ]}
      ]
    })");
    NluConfig nlu_config;
    auto settings = loadActions(path.string(), nlu_config);
    auto engine = nlu::detail::NluTestAccess::create(nlu_config, {}, {});
    Home h(config, nullptr, std::move(settings));
    const auto say = [&](std::string_view phrase) {
        const auto plan = engine.interpret(phrase, h.devices.homeContext());
        require(plan.used_stage == NluStage::FastRouter,
                "Unexpected model inference");
        return h.turn(plan.actions);
    };
    require(say("Нафаня, как тебя зовут?") == "Нафаня." &&
                say("Привет!") == "Привет!" &&
                say("Который час?").find("Сейчас") == 0,
            "Configured or local reply failed in an empty home");
    h.devices.scan(h.output);
    h.committed();
    const auto revision = h.store.revision();
    require(say("Вечер") == "Не удалось выполнить запрос." &&
                h.store.revision() == revision,
            "A missing target did not reject the entire scenario");
    const auto reply = say("Доброе утро");
    require(reply == "Привет! лайт один яркость шестьдесят. лайт два яркость "
                     "шестьдесят. Нафаня. Сохранение запрошено.",
            "Unexpected scenario reply or order: " + reply);
    h.committed();
    require(h.store.revision() == revision + 1 &&
                h.playback.finished.copy().size() == 5,
            "Scenario did not use one save and one reply");
}

void serviceResults(const persistence::PersistenceConfig &config) {
    ActionSettings settings;
    std::atomic<int> calls{0};
    const auto main_thread = std::this_thread::get_id();
    settings.registry.add({"test.data", "Показание", {"Сводка"}, {}},
                          [&](const auto &, const auto &) {
                              ++calls;
                              if (std::this_thread::get_id() == main_thread)
                                  throw std::logic_error("Executed in reactor");
                              return Result{Result::Status::Success,
                                            "На улице -2 °C."};
                          });
    settings.registry.add({"test.fail", "Сбой", {"Проверка"}, {}},
                          [](const auto &, const auto &) -> Result {
                              throw std::runtime_error("PRIVATE");
                          });
    settings.registry.add({"test.silent", "Плеер", {"Музыка"}, {}},
                          [](const auto &, const auto &) {
                              return Result{Result::Status::Accepted,
                                            std::nullopt};
                          });
    settings.registry.add({"test.empty", "Ошибка", {"Ошибка"}, {}},
                          [](const auto &, const auto &) {
                              return Result{Result::Status::Failed,
                                            std::nullopt};
                          });
    Home h(config, nullptr, std::move(settings));
    h.devices.scan(h.output);
    h.committed();
    const auto revision = h.store.revision();
    const ServiceAction data{"test.data", {}}, silent{"test.silent", {}};
    const DeviceOperationAction write{1, "brightness.set", {65}};
    require(h.turn({write, ServiceAction{"test.unknown", {}}}) ==
                    "Не удалось выполнить запрос." &&
                h.store.revision() == revision,
            "Missing service admitted a preceding device change");
    require(h.turn(std::vector<NluAction>(33, data)) ==
                "Не удалось выполнить запрос.",
            "Oversized plan was accepted");
    {
        auto held = h.store.worker().reserve();
        require(
            held &&
                h.turn({data, write}).find("Очередь сохранения заполнена") == 0,
            "A full save queue must reject the complete mixed turn");
        const auto text = h.turn({data, silent, ServiceAction{"test.fail", {}},
                                  ServiceAction{"test.empty", {}}});
        require(text == "На улице минус два градуса Цельсия. Не удалось "
                        "выполнить действие. Не удалось выполнить действие." &&
                    h.errors.str().find("PRIVATE") == std::string::npos &&
                    h.store.revision() == revision && calls == 1,
                "Failure isolation or reservation failed: " + text);
    }
    const auto before = h.tts.phrases.copy();
    const auto finished = h.playback.finished.copy();
    const auto next = h.completed + 1;
    h.nlu.next({silent});
    h.capture.add({Wake, 3200, 3200, 0, 0});
    h.waitFor([&] {
        return h.completed == next &&
               h.pipeline.state() == VoiceState::ListeningWakeWord;
    });
    require(h.tts.phrases.copy() == before &&
                h.playback.finished.copy() == finished,
            "Intentional silence was converted into rejection");
}

void delayedService(const persistence::PersistenceConfig &config) {
    std::promise<void> release;
    auto gate = release.get_future();
    Observations<int> entered;
    std::atomic<int> calls{0};
    ActionSettings settings;
    settings.registry.add({"test.wait", "Ожидание", {"Подожди"}, {}},
                          [&](const auto &, const auto &) {
                              entered.add(1);
                              gate.wait_for(3s);
                              return Result{Result::Status::Success,
                                            "Старый ответ."};
                          });
    settings.registry.add({"test.done", "Ответ", {"Ответь"}, {}},
                          [&](const auto &, const auto &) {
                              ++calls;
                              return Result{Result::Status::Success,
                                            "Свежий ответ."};
                          });
    auto voice = Home::voiceConfig();
    voice.turn_response_timeout_ms = 600;
    Home h(config, nullptr, std::move(settings), voice);
    const ServiceAction done{"test.done", {}};
    h.nlu.next({done, ServiceAction{"test.wait", {}}, done});
    h.capture.add({Wake, 3200, 3200, 0, 0});
    h.waitFor([&] { return h.completed == 1; });
    entered.await(1);
    bool served = false;
    h.reactor.post([&] {
        h.devices.list(h.output);
        served = true;
    });
    h.waitFor([&] { return served; });
    require(h.pipeline.state() == VoiceState::ProcessingTurn,
            "Reactor was blocked waiting for a service");
    h.waitFor(
        [&] { return h.pipeline.state() == VoiceState::ListeningWakeWord; });
    require(h.tts.phrases.copy().back() ==
                "Свежий ответ. Не удалось дождаться ответа сервиса.",
            "Deadline lost partial results or failed to report timeout");
    h.nlu.next({done});
    h.capture.add({Wake, 3200, 3200, 0, 0});
    h.waitFor([&] { return h.completed == 2; });
    release.set_value();
    h.waitFor(
        [&] { return h.pipeline.state() == VoiceState::ListeningWakeWord; });
    require(calls == 2 && h.playback.finished.copy().size() == 2 &&
                h.tts.phrases.copy().back() == "Свежий ответ.",
            "Cancelled action ran or stale completion reached a new turn");
}

void stopService(const persistence::PersistenceConfig &config) {
    Observations<int> entered;
    std::atomic_bool cancelled{false};
    ActionSettings settings;
    settings.registry.add(
        {"test.wait", "Ожидание", {"Жди"}, {}},
        [&](const auto &, const actions::ActionContext &context) {
            entered.add(1);
            while (!context.expired())
                std::this_thread::yield();
            cancelled = context.cancelled.load();
            return Result{Result::Status::Failed, {}};
        });
    Home h(config, nullptr, std::move(settings));
    const ServiceAction wait{"test.wait", {}};
    h.nlu.next({wait, wait});
    h.capture.add({Wake, 3200, 3200, 0, 0});
    h.waitFor([&] { return h.completed == 1; });
    entered.await(1);
    h.orchestrator.stop();
    h.reactor.step(0);
    require(cancelled && entered.copy().size() == 1 &&
                h.playback.finished.copy().empty(),
            "Stop did not cancel and join the running handler");
}
} // namespace

int main(int argc, char **argv) {
    try {
        checkFormatter();
        persistence_test::Directory disk, ram("/dev/shm"), faults;
        require(::setenv("SMART_HOME_RUNTIME_TEST_CONTROL", faults.path.c_str(),
                         1) == 0,
                "cannot configure persistence fault injection");
        require(argc == 2, "expected the offline NLU encoder fixture");
        learnAndRestart({disk.path / "learning", ram.path, 1}, argv[1]);
        applyAndRestore({disk.path / "turns", ram.path, 1});
        cancelAndConfirm({disk.path / "cancel", ram.path, 1});
        cancelScenario({disk.path / "scenario-undo", ram.path, 1});
        cancelRoomCreation({disk.path / "room-undo", ram.path, 1});
        rejectAssignmentWithoutOriginalRoom(
            {disk.path / "unassigned", ram.path, 1});
        waitForSave({disk.path / "save-result", ram.path, 2});
        clarificationAndFailure({disk.path / "dialogue", ram.path, 1});
        contextFailureDuringTurn({disk.path / "context", ram.path, 1});
        zigbeeTurn({disk.path / "zigbee", ram.path, 1}, faults.path);
        configuredCommands({disk.path / "commands", ram.path, 1});
        serviceResults({disk.path / "results", ram.path, 1});
        delayedService({disk.path / "delayed", ram.path, 1});
        stopService({disk.path / "stop", ram.path, 1});
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
