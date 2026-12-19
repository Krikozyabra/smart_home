#include "GrammarBuilder.h"
#include "TestUtil.h"
#include "Testing.h"
#include "nlu/ActionPlan.h"
#include "nlu/CascadeNluEngine.h"
#include "platform/TemporaryDirectory.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <mutex>
#include <type_traits>
#include <utility>

namespace {

namespace fs = std::filesystem;
using namespace smart_home;
using namespace smart_home::nlu;
using namespace smart_home::nlu::detail;

static_assert(!std::is_copy_constructible_v<CascadeNluEngine>);
static_assert(std::is_nothrow_move_constructible_v<CascadeNluEngine>);

void writeFile(const fs::path &path, std::string_view data) {
    std::ofstream file(path, std::ios::binary);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file << data;
    file.close();
}

NluConfig fixtureConfig(const fs::path &temp, const fs::path &encoder) {
    const auto vocab = temp / "vocab.txt";
    const auto intents = temp / "intents.tsv";
    const auto gguf = temp / "bad.gguf";
    writeFile(vocab, "\xef\xbb\xbf[PAD]\r\n[UNK]\r\n[CLS]\r\n[SEP]"
                     "\r\nвключи\r\nвыключи\r\nла\r\n##мпу\r\nсвет\r\n");
    writeFile(intents,
              "# Prototypes\r\nturn_on\tвключи лампу\r\nturn_on\tвключи "
              "свет\r\nturn_off\tвыключи лампу\r\n");
    writeFile(gguf, "Not a GGUF file");
    NluConfig config;
    config.fast_model_path = encoder.string();
    config.fast_vocab_path = vocab.string();
    config.fast_intents_path = intents.string();
    config.llm_model_path = gguf.string();
    return config;
}

void checkConfigAndEncoder(const fs::path &temp, const fs::path &model) {
    const auto config = fixtureConfig(temp, model);
    validateConfig(config);
    const auto invalid = [&](auto change) {
        auto candidate = config;
        change(candidate);
        expectException<std::invalid_argument>(
            [&] { validateConfig(candidate); });
    };
    const auto empty = temp / "empty";
    writeFile(empty, "");
    invalid([&](auto &c) { c.fast_model_path = temp.string(); });
    invalid([&](auto &c) { c.fast_vocab_path = empty.string(); });
    invalid([&](auto &c) {
        c.fast_intents_path = (temp / "missing.tsv").string();
    });
    invalid([](auto &c) { c.llm_model_path += '\0'; });
    invalid([](auto &c) { c.num_threads = 0; });
    invalid([](auto &c) { c.num_threads = 5; });
    invalid([](auto &c) { c.fast_path_threshold = 0.F; });
    invalid([](auto &c) { c.fast_path_margin = 1.F; });
    invalid([](auto &c) {
        c.fast_path_margin = std::numeric_limits<float>::quiet_NaN();
    });
    invalid([](auto &c) { c.synonym_threshold = .5F; });
    invalid([](auto &c) { c.synonym_threshold = 1.01F; });
    invalid([](auto &c) {
        c.synonym_threshold = std::numeric_limits<float>::quiet_NaN();
    });
    invalid([](auto &c) { c.command_pool_save_every = 0; });
    invalid([](auto &c) { c.command_pool_path = std::string("a\0b", 3); });
    invalid([](auto &c) { c.context_tokens = 511; });
    invalid([](auto &c) {
        c.context_tokens = 512;
        c.max_output_tokens = 129;
    });
    invalid([](auto &c) { c.max_output_tokens = 0; });
    invalid([](auto &c) {
        c.temperature = std::numeric_limits<float>::infinity();
    });
    invalid(
        [](auto &c) { c.ambiguity_policy = static_cast<AmbiguityPolicy>(99); });
    invalid([](auto &c) {
        c.service_actions.add({"clock.time", "Время", {"Который час?"}, {}});
        c.service_actions.add(
            {"clock.date", "Дата", {"Нафаня, пожалуйста, КОТОРЫЙ ЧАС!"}, {}});
    });
    invalid([](auto &c) {
        c.service_actions.add(
            {"clock.time", "Время", {"Нафаня, пожалуйста!"}, {}});
    });

    Stage1FastRouter encoder(config);
    const auto on = encoder.classify(
        parseRussianText("Нафаня, пожалуйста, ВКЛЮЧИ лампу", true));
    require(on && on->intent == FastIntent::TurnOn && on->similarity > .99F &&
                on->margin > .9F,
            "WordPiece, mean pooling, and runner-up by distinct label");
    const auto off = encoder.classify(parseRussianText("выключи лампу", true));
    require(off && off->intent == FastIntent::TurnOff && off->similarity > .99F,
            "Second encoder call must reuse buffers without mixing token IDs");
    require(!encoder.classify(parseRussianText("неизвестное")),
            "Unknown-only input needs fallback");
    require(!encoder.classify(parseRussianText(std::string(256, 'a') +
                                               " включи лампу свет свет свет")),
            "Encoder inputs exceeding the fixed sequence length must not be "
            "truncated");

    auto corrupt = config;
    corrupt.fast_model_path = config.llm_model_path;
    expectException<std::runtime_error>(
        [&] { Stage1FastRouter broken(corrupt); });
    expectException<std::runtime_error>(
        [&] { CascadeNluEngine broken(config); });
    writeFile(config.fast_intents_path, "unexpected\tвключи лампу\n");
    expectException<std::runtime_error>(
        [&] { Stage1FastRouter broken(config); });
}

HomeContextSnapshot house() {
    return {
        1,
        1,
        {{"living", "Гостиная"}, {"kitchen", "Кухня"}, {"empty", "Кладовка"}},
        {{11,
          "Лампа",
          "living",
          {"on_off", "brightness", "color"},
          {{"brightness.level", 30}}},
         {12,
          "Лампа",
          "kitchen",
          {"on_off", "brightness"},
          {{"brightness.level", 80}}},
         {13,
          "Термометр",
          "living",
          {"temperature"},
          {{"temperature.celsius", 23.0}}},
         {14, "Розетка", "kitchen", {"on_off"}, {}}}};
}

struct Models {
    FastPrediction prediction{FastIntent::TurnOn, .93F, .20F};
    std::string output = R"([{"action":"scan"}])";
    std::string prefix, grammar, turn, normalized;
    int fast_calls = 0, rebuilds = 0, llm_calls = 0;
    bool fail = false;

    CascadeNluEngine create(const NluConfig &config = {}) {
        return NluTestAccess::create(
            config,
            [this](const auto &text) {
                ++fast_calls;
                normalized = text.normalized();
                return prediction;
            },
            {[this](auto system, auto rules) {
                 ++rebuilds;
                 prefix = system;
                 grammar = rules;
                 require(NluTestAccess::parsesGrammar(grammar),
                         "Topology grammar compiles with llama.cpp");
             },
             [this](auto input) {
                 ++llm_calls;
                 turn = input;
                 if (fail)
                     throw std::runtime_error("Simulated decoder failure");
                 return output;
             }});
    }
};

template <class Action> Action only(const NluResult &result, NluStage stage) {
    require(result.used_stage == stage,
            "Unexpected stage " +
                std::to_string(static_cast<int>(result.used_stage)));
    require(result.actions.size() == 1 &&
                std::holds_alternative<Action>(result.actions.front()),
            "Unexpected action " +
                (result.actions.empty()
                     ? std::string("(empty)")
                     : std::to_string(result.actions.front().index())));
    return std::get<Action>(result.actions.front());
}

void checkFastPath() {
    Models models;
    auto engine = models.create();
    const auto context = house();
    const auto power = only<DeviceOperationAction>(
        engine.interpret("Нафаня, пожалуйста, ВКЛЮЧИ лампу в гостиной!",
                         context),
        NluStage::FastRouter);
    require(models.normalized == "включи лампу в гостиной" &&
                power.device_id == 11 && power.operation_id == "on_off.set" &&
                power.arguments == std::vector<Value>{true},
            "Normalize and resolve a Russian inflected room name");
    const auto fuzzy = only<DeviceOperationAction>(
        engine.interpret("Включи лампу в готиной", context),
        NluStage::FastRouter);
    require(fuzzy.device_id == 11, "Resolve a one-edit spelling error");

    for (const auto *text : {"\"Нафаня, включи лампу в гостиной",
                             "«Нафаня, включи лампу в гостиной",
                             "“Нафаня, включи лампу в гостиной"}) {
        const auto unclosed = only<DeviceOperationAction>(
            engine.interpret(text, context), NluStage::FastRouter);
        require(unclosed.device_id == 11 &&
                    models.normalized == "включи лампу в гостиной",
                "An unmatched quote leaves the command and address unquoted");
    }
    const auto mixed_quotes =
        parseRussianText("«Кино и музыка» “включи; сохрани");
    require(mixed_quotes.quotedName(0) == "Кино и музыка" &&
                mixed_quotes.has(U"включи") && mixed_quotes.has(U"сохрани") &&
                mixed_quotes.semicolon,
            "An unmatched quote preserves earlier quoted names and leaves "
            "the semicolon active");

    models.prediction.intent = FastIntent::SetBrightness;
    for (const auto *text :
         {"Установи яркость лампы в гостиной на семьдесят пять процентов",
          "Яркость лампы в гостиной на 75%"}) {
        const auto brightness = only<DeviceOperationAction>(
            engine.interpret(text, context), NluStage::FastRouter);
        require(brightness.device_id == 11 &&
                    brightness.arguments == std::vector<Value>{75},
                "Resolve spoken and numeric percentages");
    }
    only<RejectAction>(
        engine.interpret("Установи яркость лампы в гостиной на сто один",
                         context),
        NluStage::FastRouter);

    models.prediction.intent = FastIntent::IncreaseBrightness;
    const auto brighter = only<DeviceOperationAction>(
        engine.interpret("Сделай лампу в гостиной ярче", context),
        NluStage::FastRouter);
    require(brighter.arguments == std::vector<Value>{40},
            "Use current brightness for a relative command");
    const auto all =
        engine.interpret("Сделай все лампы ярче на двадцать пять", context);
    require(all.used_stage == NluStage::FastRouter && all.actions.size() == 2 &&
                std::get<DeviceOperationAction>(all.actions[0]).arguments ==
                    std::vector<Value>{55} &&
                std::get<DeviceOperationAction>(all.actions[1]).arguments ==
                    std::vector<Value>{100},
            "Apply relative brightness to each starting value with bounded "
            "results");

    models.prediction.intent = FastIntent::SetColor;
    const auto color = only<DeviceOperationAction>(
        engine.interpret("Сделай лампу в гостиной синей", context),
        NluStage::FastRouter);
    require(color.arguments == std::vector<Value>{Color{0, 0, 255}},
            "Parse named RGB color");
    const auto blue = only<DeviceOperationAction>(
        engine.interpret("Сделай свет в гостиной синим", context),
        NluStage::FastRouter);
    const auto green = only<DeviceOperationAction>(
        engine.interpret("Сделай свет в гостиной зелёным цветом", context),
        NluStage::FastRouter);
    require(blue.arguments == std::vector<Value>{Color{0, 0, 255}} &&
                green.arguments == std::vector<Value>{Color{0, 255, 0}},
            "Parse both instrumental endings with an optional color noun");
    only<RejectAction>(engine.interpret("Сделай лампу на кухне синей", context),
                       NluStage::FastRouter);

    models.prediction.intent = FastIntent::ReadTemperature;
    const auto temperature = only<ReadStatusAction>(
        engine.interpret("Какая температура в гостиной?", context),
        NluStage::FastRouter);
    require(temperature.device_id == 13 &&
                temperature.ability_id == "temperature",
            "Read a catalog property");
    models.prediction.intent = FastIntent::ReadStatus;
    const auto home = only<ReadStatusAction>(
        engine.interpret("Покажи состояние всего дома", context),
        NluStage::FastRouter);
    require(!home.device_id && home.room_id.empty() && home.ability_id.empty(),
            "Read the whole home");

    models.prediction.intent = FastIntent::Scan;
    require(
        only<SystemAction>(engine.interpret("Просканируй устройства", context),
                           NluStage::FastRouter)
                .kind == SystemAction::Kind::Scan,
        "Scan intent");
    models.prediction.intent = FastIntent::Save;
    require(only<SystemAction>(engine.interpret("Сохрани состояние", context),
                               NluStage::FastRouter)
                    .kind == SystemAction::Kind::Save,
            "Save intent");
    models.prediction.intent = FastIntent::AddDevice;
    const auto add = only<AddDeviceRequestAction>(
        engine.interpret("Добавь новое устройство", context),
        NluStage::FastRouter);
    require(!add.preferred_room_id && !add.preferred_name,
            "New device uses discovery without IDs");
    const auto named = only<AddDeviceRequestAction>(
        engine.interpret(
            "Добавь устройство в гостиной под названием Зимний Сад", context),
        NluStage::FastRouter);
    require(named.preferred_room_id == "living" &&
                named.preferred_name == "Зимний Сад",
            "Preserve the preferred name");
    const auto named_first = only<AddDeviceRequestAction>(
        engine.interpret("Добавь устройство с именем Зимний Сад на кухне",
                         context),
        NluStage::FastRouter);
    require(named_first.preferred_room_id == "kitchen" &&
                named_first.preferred_name == "Зимний Сад",
            "Separate a preferred name from the following room");
    models.prediction.intent = FastIntent::AddOrUpdateRoom;
    const auto room = only<AddOrUpdateRoomAction>(
        engine.interpret("Создай комнату под названием Детская", context),
        NluStage::FastRouter);
    require(room.room_id == "детская" && room.name == "Детская",
            "Generate a room ID and preserve display name");
    const auto quoted = only<AddOrUpdateRoomAction>(
        engine.interpret("Создай комнату «Комната для кино и музыки (зал)»",
                         context),
        NluStage::FastRouter);
    require(quoted.name == "Комната для кино и музыки (зал)",
            "Conjunction and punctuation inside a name do not split an action");
    const auto rename = only<AddOrUpdateRoomAction>(
        engine.interpret("Переименуй комнату Кухня в Столовую", context),
        NluStage::FastRouter);
    require(rename.room_id == "kitchen" && rename.name == "Столовую",
            "Update a room with its existing ID");
    models.prediction.intent = FastIntent::AssignDeviceRoom;
    const auto assigned = only<AssignDeviceRoomAction>(
        engine.interpret("Перенеси розетку в гостиную", context),
        NluStage::FastRouter);
    require(assigned.device_id == 14 && assigned.room_id == "living",
            "Assign an existing room");
    require(models.llm_calls == 0, "Simple requests must skip LLM inference");

    models.prediction.intent = FastIntent::AddOrUpdateRoom;
    models.output =
        R"([{"action":"room","room_id":"movie","name":"Комната для кино"},{"action":"save"}])";
    const auto incomplete =
        engine.interpret("Создай «Комната для кино»", context);
    only<RejectAction>(incomplete, NluStage::LlamaFallback);
    require(
        models.llm_calls == 0 && !incomplete.guess,
        "A room keyword inside a quoted name does not trigger room editing");
    const auto room_and_save =
        engine.interpret("Создай «Комната для кино» и сохрани", context);
    require(
        room_and_save.used_stage == NluStage::LlamaFallback &&
            room_and_save.actions.size() == 2 &&
            std::get<AddOrUpdateRoomAction>(room_and_save.actions[0]).name ==
                "Комната для кино",
        "A compound room creation preserves the quoted display name");

    auto unplaced = context;
    unplaced.rooms.clear();
    for (auto &device : unplaced.devices)
        device.room_id.clear();
    models.prediction.intent = FastIntent::AssignDeviceRoom;
    for (const auto *text : {"Перенеси розетку", "Перенеси лампу"}) {
        const auto refused = only<RejectAction>(
            engine.interpret(text, unplaced), NluStage::FastRouter);
        require(refused.reason.find("комнат") != std::string::npos,
                "Assignment without rooms explains why it cannot proceed");
    }
    models.output =
        R"([{"action":"clarify","kind":"device","purpose":"assign","device_ids":[11,12]}])";
    only<RejectAction>(
        engine.interpret("Перенеси лампу, не знаю какую", unplaced),
        NluStage::LlamaFallback);
}

void checkClarification() {
    using Kind = PendingClarification::Kind;

    Models models;
    auto engine = models.create();
    auto context = house();
    const auto ask = only<ClarifyAction>(
        engine.interpret("Включи лампу", context), NluStage::FastRouter);
    require(ask.pending.candidate_device_ids == std::vector<DeviceId>{11, 12} &&
                ask.pending.clarification_id != 0 &&
                ask.question.find("Кухня") != std::string::npos,
            "Question lists candidates in stable order");
    const auto pending = ask.pending;
    require(only<DeviceOperationAction>(
                engine.interpret("первую", context, pending),
                NluStage::Clarification)
                    .device_id == 11,
            "Ordinal answer precedes classification");
    require(only<DeviceOperationAction>(
                engine.interpret("в кухне", context, pending),
                NluStage::Clarification)
                    .device_id == 12,
            "Select a candidate by its room");
    const auto both = engine.interpret("обе", context, pending);
    require(both.used_stage == NluStage::Clarification &&
                both.actions.size() == 2 &&
                std::get<DeviceOperationAction>(both.actions[1]).device_id ==
                    12,
            "Choosing both lamps must not include an unrelated socket");
    require(models.fast_calls == 1,
            "Clarification replies must skip inference");
    models.prediction.intent = FastIntent::Scan;
    only<SystemAction>(
        engine.interpret("Сканируй устройства", context, pending),
        NluStage::FastRouter);
    context.devices.erase(context.devices.begin());
    ++context.topology_revision;
    only<RejectAction>(engine.interpret("первую", context, pending),
                       NluStage::Clarification);
    require(only<DeviceOperationAction>(
                engine.interpret("вторую", context, pending),
                NluStage::Clarification)
                    .device_id == 12,
            "Stale first candidate must not change the ordinal of the second");

    context = house();
    context.devices.pop_back();
    models.prediction.intent = FastIntent::SetAmbiguityPolicy;
    const auto requested = only<SetAmbiguityPolicyAction>(
        engine.interpret("Установи групповой режим", context),
        NluStage::FastRouter);
    require(engine.ambiguityPolicy() == AmbiguityPolicy::Clarify,
            "Policy action has no hidden mutation");
    engine.setAmbiguityPolicy(requested.policy);
    models.prediction.intent = FastIntent::TurnOn;
    const auto group = only<GroupOperationAction>(
        engine.interpret("Включи лампу", context), NluStage::FastRouter);
    require(group.room_id.empty() && group.ability_id == "on_off",
            "Apply ambiguity to the matching group");
    engine.setAmbiguityPolicy(AmbiguityPolicy::Reject);
    only<RejectAction>(engine.interpret("Включи лампу", context),
                       NluStage::FastRouter);
    only<GroupOperationAction>(engine.interpret("Включи все лампы", context),
                               NluStage::FastRouter);
    context.devices[1].name = "Настольная лампа";
    ++context.topology_revision;
    only<GroupOperationAction>(engine.interpret("Включи все лампы", context),
                               NluStage::FastRouter);

    engine.setAmbiguityPolicy(AmbiguityPolicy::Clarify);
    models.prediction.intent = FastIntent::SetBrightness;
    const auto target =
        only<ClarifyAction>(engine.interpret("Установи яркость лампы", context),
                            NluStage::FastRouter);
    require(target.pending.kind == Kind::TargetDevice &&
                target.pending.candidate_device_ids ==
                    std::vector<DeviceId>{11, 12},
            "Ask for a device before asking for the missing operation value");
    const auto value =
        only<ClarifyAction>(engine.interpret("вторую", context, target.pending),
                            NluStage::Clarification);
    require(
        value.pending.kind == Kind::OperationValue &&
            value.pending.device_id == 12 && value.pending.arguments.empty() &&
            value.pending.clarification_id != target.pending.clarification_id,
        "The value question retains the selected device");
    const auto brightness = only<DeviceOperationAction>(
        engine.interpret("На семьдесят пять процентов", context, value.pending),
        NluStage::Clarification);
    require(brightness.device_id == 12 &&
                brightness.arguments == std::vector<Value>{75},
            "Fill the missing value for the previously selected device");
    only<RejectAction>(
        engine.interpret("На сто один процент", context, value.pending),
        NluStage::Clarification);
    auto filled = value.pending;
    filled.arguments = {50};
    only<RejectAction>(engine.interpret("75", context, filled),
                       NluStage::Clarification);
    models.prediction.intent = FastIntent::AssignDeviceRoom;
    const auto room = only<ClarifyAction>(
        engine.interpret("Перенеси термометр", context), NluStage::FastRouter);
    require(only<AssignDeviceRoomAction>(
                engine.interpret("в кухню", context, room.pending),
                NluStage::Clarification)
                    .room_id == "kitchen",
            "Fill missing room");
    models.prediction.intent = FastIntent::AddOrUpdateRoom;
    const auto missing_name = only<ClarifyAction>(
        engine.interpret("Создай комнату", context), NluStage::FastRouter);
    for (const auto *name :
         {"Зимний сад", "В гостях", "Во дворе", "На крыше"}) {
        const auto named = only<AddOrUpdateRoomAction>(
            engine.interpret(name, context, missing_name.pending),
            NluStage::Clarification);
        require(named.name == name, "Preserve a free-form room name verbatim");
    }

    models.output =
        R"([{"action":"clarify","kind":"value","purpose":"add_device","room_id":"kitchen"}])";
    const auto device_name = only<ClarifyAction>(
        engine.interpret("Хочу добавить устройство с именем и сохранить",
                         context),
        NluStage::LlamaFallback);
    const auto named_device = only<AddDeviceRequestAction>(
        engine.interpret("«В коридоре»", context, device_name.pending),
        NluStage::Clarification);
    require(named_device.preferred_name == "В коридоре" &&
                named_device.preferred_room_id == "kitchen",
            "Preserve a device name with a leading preposition and the chosen "
            "room");
}

void checkReadAmbiguity() {
    Models models;
    models.prediction.intent = FastIntent::ReadBrightness;
    auto engine = models.create();
    const auto context = house();
    constexpr auto query = "Какая яркость у лампы?";
    const auto ask = only<ClarifyAction>(engine.interpret(query, context),
                                         NluStage::FastRouter);
    require(
        ask.pending.kind == PendingClarification::Kind::TargetDevice &&
            ask.pending.purpose == PendingClarification::Purpose::ReadStatus &&
            ask.pending.candidate_device_ids == std::vector<DeviceId>{11, 12},
        "An ambiguous read identifies the candidate devices");
    const auto selected = only<ReadStatusAction>(
        engine.interpret("в кухне", context, ask.pending),
        NluStage::Clarification);
    require(selected.device_id == 12 && selected.ability_id == "brightness",
            "Resolve an ambiguous read by room");

    engine.setAmbiguityPolicy(AmbiguityPolicy::ApplyToGroup);
    const auto group = only<ReadStatusAction>(engine.interpret(query, context),
                                              NluStage::FastRouter);
    require(!group.device_id && group.room_id.empty() &&
                group.ability_id == "brightness",
            "Read the property across all matching devices");
    engine.setAmbiguityPolicy(AmbiguityPolicy::Reject);
    only<RejectAction>(engine.interpret(query, context), NluStage::FastRouter);
}

void checkFallbackAndValidation() {
    Models models;
    auto engine = models.create();
    auto context = house();
    models.prediction.similarity = .77F;
    only<RejectAction>(engine.interpret("Включи лампу в гостиной", context),
                       NluStage::LlamaFallback);
    models.prediction = {FastIntent::TurnOn, .91F, .07F};
    only<RejectAction>(engine.interpret("Включи лампу в гостиной", context),
                       NluStage::LlamaFallback);
    require(models.llm_calls == 0 && models.rebuilds == 0,
            "A weak or ambiguous simple request cannot run the plan decoder");

    constexpr auto compound = "Включи лампу в гостиной и сохрани состояние";
    models.output =
        R"([{"action":"device","device_id":11,"operation_id":"on_off.set","arguments":[true]},{"action":"save"}])";
    const auto first = engine.interpret(compound, context);
    require(
        first.used_stage == NluStage::LlamaFallback &&
            first.actions.size() == 2 && !first.guess && models.fast_calls == 3,
        "A compound request reaches the fast classifier and the plan decoder");
    require(models.rebuilds == 1 && models.llm_calls == 1 &&
                models.grammar.find("device-id ::= \"11\"") !=
                    std::string::npos,
            "First fallback builds one topology prefix and includes the valid "
            "device IDs");
    const auto prefix = models.prefix;
    const auto grammar = models.grammar;
    ++context.state_revision;
    context.devices.front().properties.at("brightness.level") = 61;
    const auto second = engine.interpret(compound, context);
    require(second.actions.size() == 2 && models.rebuilds == 1 &&
                models.prefix == prefix && models.grammar == grammar &&
                models.turn.find("\"brightness\":61") != std::string::npos,
            "State refreshes only the suffix");
    context.devices.front().id = 911;
    context.rooms.push_back({"юг\"\\\n", "Южная комната"});
    ++context.topology_revision;
    models.prediction.margin = .2F;
    models.output =
        R"([{"action":"device","device_id":911,"operation_id":"on_off.set","arguments":[true]},{"action":"save"}])";
    const auto result = engine.interpret(compound, context);
    require(
        result.used_stage == NluStage::LlamaFallback &&
            result.actions.size() == 2 &&
            std::get<DeviceOperationAction>(result.actions.front()).device_id ==
                911 &&
            std::get<SystemAction>(result.actions.back()).kind ==
                SystemAction::Kind::Save &&
            models.rebuilds == 2 && models.grammar != grammar &&
            models.prefix != prefix,
        "Compound operation preserves order and updates the changed topology");

    for (
        const auto *bad :
        {R"([{"action":"device","device_id":11,"operation_id":"on_off.set","arguments":[true]},{"action":"save"}])",
         R"([{"action":"device","device_id":911,"operation_id":"temperature.get","arguments":[]},{"action":"save"}])",
         R"([{"action":"device","device_id":911,"operation_id":"color.set","arguments":[[256,0,0]]},{"action":"save"}])",
         R"([{"action":"device","device_id":911,"operation_id":"brightness.set","arguments":[100.5]},{"action":"save"}])",
         R"([{"action":"group","room_id":"missing","ability_id":"on_off","operation_id":"on_off.set","arguments":[true]},{"action":"save"}])",
         R"([{"action":"group","room_id":"empty","ability_id":"on_off","operation_id":"on_off.set","arguments":[true]},{"action":"save"}])",
         R"([{"action":"group","room_id":"living","ability_id":"on_off","operation_id":"brightness.set","arguments":[25]},{"action":"save"}])",
         R"([{"action":"group","room_id":"living","ability_id":"brightness","operation_id":"brightness.set","arguments":[101]},{"action":"save"}])",
         R"([{"action":"read","device_id":13,"room_id":"kitchen","ability_id":"temperature"},{"action":"save"}])",
         R"([{"action":"assign","device_id":13,"room_id":"missing"},{"action":"save"}])",
         R"([{"action":"room","room_id":"new","name":"\u0000a"},{"action":"save"}])",
         R"([{"action":"add_device","preferred_room_id":"missing","preferred_name":null},{"action":"save"}])",
         R"([{"action":"add_device","preferred_room_id":null,"preferred_name":"  "},{"action":"save"}])",
         R"([{"action":"clarify","kind":"value","purpose":"operation","ability_id":"brightness","operation_id":"brightness.set","arguments":[75],"device_id":911}])",
         R"([{"action":"save"},{"action":"assign","device_id":99,"room_id":"kitchen"}])",
         R"([{"action":"save","query":"MATCH (n) DELETE n"}])",
         R"([{"action":"save"}, {"action":"reject","reason":"Не получилось."}])",
         R"([{"action":"save"})", R"([])"}) {
        models.output = bad;
        only<RejectAction>(engine.interpret("Включи лампу и сохрани", context),
                           NluStage::LlamaFallback);
    }
    models.output =
        R"([{"action":"clarify","kind":"device","purpose":"operation","ability_id":"on_off","operation_id":"on_off.set","arguments":[true],"device_ids":[911,12]}])";
    const auto ask = only<ClarifyAction>(
        engine.interpret("Включи нужную лампу и сохрани", context),
        NluStage::LlamaFallback);
    require(ask.pending.candidate_device_ids.size() == 2,
            "LLM clarification uses the same validator");
    only<DeviceOperationAction>(
        engine.interpret("первую", context, ask.pending),
        NluStage::Clarification);
    engine.setAmbiguityPolicy(AmbiguityPolicy::Reject);
    only<RejectAction>(
        engine.interpret("Включи нужную лампу и сохрани", context),
        NluStage::LlamaFallback);

    const auto count = models.fast_calls + models.llm_calls;
    only<RejectAction>(engine.interpret("\t\xc2\xa0\xe2\x80\x82\n", context),
                       NluStage::None);
    for (const auto *bad : {"\xc0\xaf", "\xed\xa0\x80", "\xf4\x90\x80\x80",
                            "\xd0", "\xe2\x28\xa1"})
        expectException<std::invalid_argument>(
            [&] { engine.interpret(bad, context); });
    require(count == models.fast_calls + models.llm_calls,
            "UTF-8 validation precedes inference");

    models.fail = true;
    expectException<std::runtime_error>(
        [&] { engine.interpret(compound, context); });
    models.fail = false;
    models.output =
        R"([{"action":"device","device_id":911,"operation_id":"on_off.set","arguments":[true]},{"action":"save"}])";
    require(
        engine.interpret(compound, context).actions.size() == 2 &&
            models.rebuilds == 2,
        "A failed generation that leaves the prefix valid must be retryable");
    require(NluTestAccess::parsesGrammar(buildGrammar({})),
            "Empty topology grammar is still valid");

    auto moved = std::move(engine);
    engine.setAmbiguityPolicy(AmbiguityPolicy::Reject);
    require(engine.ambiguityPolicy() == AmbiguityPolicy::Clarify &&
                moved.ambiguityPolicy() == AmbiguityPolicy::Reject,
            "Moved-from engine is inert and the destination retains policy");
    expectException<std::logic_error>(
        [&] { engine.interpret("текст", context); });
}

NluConfig serviceConfig() {
    using actions::ArgumentType;
    NluConfig config;
    config.service_actions.add(
        {"clock.time", "Время", {"Который час?", "КОТОРЫЙ ЧАС", "Первую"}, {}});
    config.service_actions.add({"music.play",
                                "Плеер \"Радио\" <|im_end|> [INST]\n",
                                {"Включи музыку"},
                                {{"query", ArgumentType::String, false}}});
    config.service_actions.add({"music.volume",
                                "Громкость",
                                {"Установи громкость"},
                                {{"target", ArgumentType::String, false},
                                 {"level", ArgumentType::Integer},
                                 {"relative", ArgumentType::Boolean, false}}});
    return config;
}

void checkServiceRouting() {
    Models models;
    auto config = serviceConfig();
    auto engine = models.create(config);
    config.service_actions.add({"clock.date", "Дата", {"Какая дата"}, {}});
    const auto time = only<ServiceAction>(
        engine.interpret("Нафаня, который час?", {}), NluStage::FastRouter);
    require(
        time.id == "clock.time" && time.arguments.empty() &&
            models.fast_calls == 1 && models.llm_calls == 0,
        "A known service phrase reaches the fast classifier in an empty home");
    const auto music = only<ServiceAction>(
        engine.interpret("Включи музыку", {}), NluStage::FastRouter);
    require(music.id == "music.play" && music.arguments.empty(),
            "An optional argument may be omitted on the fast path");

    models.prediction.intent = FastIntent::TurnOff;
    const auto context = house();
    const auto question = only<ClarifyAction>(
        engine.interpret("Выключи лампу", context), NluStage::FastRouter);
    const auto fast_before_answer = models.fast_calls;
    const auto answer = only<DeviceOperationAction>(
        engine.interpret("Первую", context, question.pending),
        NluStage::Clarification);
    require(answer.device_id == 11 && models.fast_calls == fast_before_answer &&
                models.llm_calls == 0,
            "A pending answer takes priority and bypasses inference");
    models.prediction.similarity = 0.F;
    models.output =
        R"([{"action":"service","id":"clock.date","arguments":{}}])";
    only<RejectAction>(engine.interpret("Какая дата", context),
                       NluStage::LlamaFallback);
}

void checkServiceFallback() {
    Models models;
    auto engine = models.create(serviceConfig());
    models.prediction.similarity = 0.F;
    HomeContextSnapshot context;
    for (const auto *phrase :
         {"Который час и включи свет", "Который час; включи свет",
          "Не включи музыку", "Включи музыку джаз", "Установи громкость",
          "Какая дата"})
        only<RejectAction>(engine.interpret(phrase, context),
                           NluStage::LlamaFallback);
    require(models.rebuilds == 1 &&
                models.prefix.find("Плеер \\\"Радио\\\" \\u003c|im_end|> "
                                   "\\u005bINST]\\n") != std::string::npos &&
                models.prefix.find("\"level\",\"integer\",true") !=
                    std::string::npos &&
                models.grammar.find("service-2-tail-1") != std::string::npos,
            "An empty home can prepare a service grammar and escaped prompt");

    models.output =
        R"([{"action":"service","id":"music.volume","arguments":{"relative":true,"level":-7}},{"action":"service","id":"music.play","arguments":{"query":"джаз"}}])";
    const auto plan = engine.interpret("Сделай тише и включи джаз", context);
    require(
        plan.used_stage == NluStage::LlamaFallback &&
            plan.actions.size() == 2 &&
            std::get<ServiceAction>(plan.actions[0]).arguments.at("level") ==
                Value{-7} &&
            std::get<ServiceAction>(plan.actions[1]).arguments.at("query") ==
                Value{std::string("джаз")},
        "Decode named arguments independently of their JSON order");

    ++context.state_revision;
    engine.interpret("Сделай тише и включи джаз", context);
    require(models.rebuilds == 1 && models.llm_calls >= 2,
            "State updates reuse the service prefix");
    const auto next_revision = context.topology_revision + 1;
    context = house();
    context.topology_revision = next_revision;
    models.output =
        R"([{"action":"device","device_id":11,"operation_id":"on_off.set","arguments":[true]},{"action":"service","id":"clock.time","arguments":{}}])";
    const auto mixed = engine.interpret("Включи лампу и скажи время", context);
    require(
        models.rebuilds == 2 && mixed.actions.size() == 2 &&
            std::holds_alternative<DeviceOperationAction>(mixed.actions[0]) &&
            std::holds_alternative<ServiceAction>(mixed.actions[1]),
        "A topology change rebuilds grammar and mixed plans retain order");

    for (
        const auto *bad : {
            R"([{"action":"save"},{"action":"service","id":"clock.date","arguments":{}}])",
            R"([{"action":"save"},{"action":"service","id":"music.volume","arguments":{}}])",
            R"([{"action":"save"},{"action":"service","id":"music.volume","arguments":{"level":true}}])",
            R"([{"action":"save"},{"action":"service","id":"music.play","arguments":{"room":"living"}}])",
            R"([{"action":"save"},{"action":"service","id":"music.play","arguments":{"query":["джаз"]}}])",
            R"([{"action":"service","id":"clock.time","arguments":{}},{"action":"reject","reason":"Нет."}])",
            R"([{"action":"service","id":"clock.time","arguments":{}},{"action":"clarify","kind":"room","purpose":"assign"}])",
        }) {
        models.output = bad;
        only<RejectAction>(
            engine.interpret("Включи лампу и скажи время", context),
            NluStage::LlamaFallback);
    }

    Models empty;
    auto empty_engine = empty.create();
    empty.output =
        R"([{"action":"service","id":"clock.time","arguments":{}},{"action":"save"}])";
    only<RejectAction>(empty_engine.interpret("Который час и сохрани", {}),
                       NluStage::LlamaFallback);
    require(empty.llm_calls == 1 &&
                empty.grammar.find("service-") == std::string::npos &&
                empty.prefix.find("Services [") == std::string::npos,
            "An empty catalog adds no grammar or prompt entries");
}

void checkStaticActionPlan() {
    const auto services = serviceConfig().service_actions;
    const auto context = house();
    const auto mixed = decodeActionPlan(
        R"([{"operation_id":"on_off.set","action":"device","device_id":11,"arguments":[true]},{"action":"service","arguments":{"query":"Джаз: \"ночь\" \uD834\uDD1E"},"id":"music.play"}])");
    require(validActionPlan(mixed, context, services) &&
                !validActionPlan(mixed, {}, services) &&
                !validActionPlan(mixed, context, {}) &&
                !validActionPlan({}, context, services),
            "A decoded plan is checked against current devices and services");
    require(std::get<ServiceAction>(mixed.back()).arguments.at("query") ==
                Value{std::string("Джаз: \"ночь\" 𝄞")},
            "Decode Unicode surrogate pairs and escapes in argument strings");
    require(!validActionPlan(
                {ServiceAction{"music.play", {{"query", std::string{}}}}},
                context, services) &&
                !validActionPlan({RejectAction{"Нет"}}, context, services),
            "Programmatically supplied actions use the same semantic rules");

    for (
        const auto *bad : {
            R"([])",
            R"({})",
            R"([{"action":"save"}] [])",
            R"([{"action":"save"}]) trailing",
             R"([{"action":"save","action":"scan"}])",
            R"([{"action":"service","id":"music.play","arguments":{"query":"джаз","qu\u0065ry":"поп"}}])",
            R"([{"action":"service","id":"music.play","arguments":{"query\u0000extra":"джаз"}}])",
            R"([{"action":"service","id":"music.play","arguments":{"query":"джаз\u0000поп"}}])",
            R"([{"action":"service","id":"music.play","arguments":{"query":"\uD834"}}])",
            R"([{"action":"service","id":"music.play","arguments":{"query":""}}])",
            R"([{"action":"service","id":"music.play","arguments":{"query":null}}])",
            R"([{"action":"service","id":"music.play","arguments":{"query":{"text":"джаз"}}}])",
            R"([{"action":"service","id":"music.play","arguments":null}])",
            R"([{"action":"service","id":"clock.time"}])",
            R"([{"action":"service","id":"clock.time","arguments":{},"reply":"готово"}])",
            R"([{"action":"service","id":"music.volume","arguments":{"level":2147483648}}])",
            R"([{"action":"service","id":"music.volume","arguments":{"level":-2147483649}}])",
            R"([{"action":"service","id":"music.volume","arguments":{"level":12.0}}])",
            R"([{"action":"service","id":"music.volume","arguments":{"level":-01}}])",
            R"([{"action":"reject","reason":"Нет."}])",
            R"([{"action":"clarify","kind":"value","purpose":"room"}])",
        })
        expectException<std::invalid_argument>([&] { decodeActionPlan(bad); });
}

constexpr std::string_view brighter_example = "сделай лампу в гостиной ярче";
constexpr std::string_view brighter_alias = "добавь света в гостиной ярче";
constexpr std::string_view second_brighter_alias = "ярче свет света в гостиной";
constexpr std::string_view third_brighter_alias = "ярче свет ярче в гостиной";
constexpr std::string_view off_example = "выключи свет";

void writePoolIntents(const NluConfig &config, bool reverse = false,
                      bool remove_brighter = false) {
    const auto brighter =
        "increase_brightness\t" + std::string(brighter_example) + "\n";
    const auto off = "turn_off\t" + std::string(off_example) + "\n";
    writeFile(config.fast_intents_path, remove_brighter ? off
                                        : reverse       ? off + brighter
                                                        : brighter + off);
}

NluConfig poolConfig(const fs::path &directory, const fs::path &model) {
    fs::create_directory(directory);
    auto config = fixtureConfig(directory, model);
    // The fixture maps IDs 4 and 5 to (1,0) and (0,1). The base
    // commands are orthogonal, and the two aliases have directions
    // (1,1) and (1,2), which miss all base commands at this threshold.
    writeFile(config.fast_vocab_path,
              "[PAD]\n[UNK]\n[CLS]\n[SEP]\nярче\nсвет\n##а\nгостиной\nлампу\n");
    writePoolIntents(config);
    config.fast_path_threshold = .97F;
    config.synonym_threshold = .75F;
    config.command_pool_path = (directory / "nlu-pool.bin").string();
    config.command_pool_save_every = 5;
    return config;
}

struct SynonymModel {
    std::vector<std::string> candidates;
    std::vector<float> logits;
    std::optional<SynonymChoice> choice;
    std::optional<std::string_view> logit_winner;
    std::string turn;
    std::string plan = R"([{"action":"save"}])";
    int synonym_calls = 0;
    int plan_calls = 0;
    int prefix_calls = 0;
    bool use_choice = false;
    bool choose_brighter = false;

    CascadeNluEngine create(const NluConfig &config, PoolTestHooks pool = {}) {
        FallbackTestHooks hooks{
            [this](auto, auto grammar) {
                ++prefix_calls;
                require(NluTestAccess::parsesGrammar(std::string(grammar)),
                        "The plan grammar compiles with the active catalog");
            },
            [this](auto) {
                ++plan_calls;
                return plan;
            },
            [this](auto input, const auto &offered) {
                observe(input, offered);
                if (logit_winner) {
                    const auto found = std::find(
                        candidates.begin(), candidates.end(), *logit_winner);
                    require(found != candidates.end(),
                            "ONNX must offer the requested base command");
                    std::vector<float> scores(candidates.size() + 1, 0.F);
                    scores[found - candidates.begin()] = 10.F;
                    return scores;
                }
                return logits;
            },
            {}};
        if (use_choice) {
            hooks.select = [this](auto input, const auto &offered) {
                observe(input, offered);
                if (!choose_brighter)
                    return choice;
                const auto found = std::find(
                    candidates.begin(), candidates.end(), brighter_example);
                require(found != candidates.end(),
                        "ONNX must offer the relative brightness base command");
                return std::optional<SynonymChoice>{
                    {static_cast<std::size_t>(found - candidates.begin()),
                     .95F}};
            };
        }
        return NluTestAccess::createWithEncoder(config, std::move(hooks),
                                                std::move(pool));
    }

  private:
    void observe(std::string_view input,
                 const std::vector<SynonymCandidate> &offered) {
        ++synonym_calls;
        turn = input;
        candidates.clear();
        for (const auto &candidate : offered)
            candidates.emplace_back(candidate.phrase);
    }
};

void requireNoExecution(const NluResult &result, const std::string &label) {
    require(!result.guess && result.actions.size() == 1 &&
                (std::holds_alternative<RejectAction>(result.actions.front()) ||
                 std::holds_alternative<ClarifyAction>(result.actions.front())),
            label + " must not produce an executable action or a learning ID");
}

void requireBrightness(const NluResult &result, NluStage stage, DeviceId device,
                       int level, const std::string &label) {
    require(result.used_stage == stage,
            label + " used stage " +
                std::to_string(static_cast<int>(result.used_stage)));
    const auto *action =
        result.actions.size() == 1
            ? std::get_if<DeviceOperationAction>(&result.actions.front())
            : nullptr;
    require(action && action->device_id == device &&
                action->operation_id == "brightness.set" &&
                action->arguments == std::vector<Value>{level},
            label + " must resolve current target and relative brightness");
}

std::uint64_t requireGuess(const NluResult &result, int level) {
    requireBrightness(result, NluStage::LlamaFallback, 11, level, "LLM guess");
    require(
        result.guess && result.guess->id != 0 &&
            std::isfinite(result.guess->confidence),
        "A verified fallback must return a nonzero ID and finite confidence");
    return result.guess->id;
}

void checkLiteralSynonym(const fs::path &directory, const fs::path &model) {
    const auto config = poolConfig(directory, model);
    // Both phrases contain «гостиной» (the x axis). Only the new phrase
    // contains the «свет» subword (the y axis), so it starts below threshold.
    writeFile(config.fast_vocab_path,
              "[PAD]\n[UNK]\n[CLS]\n[SEP]\nгостиной\nсвет\n##а\nлампу\nярче\n");
    auto context = house();
    SynonymModel llm;
    llm.logit_winner = brighter_example;
    auto engine = llm.create(config);
    constexpr std::string_view phrase = "Добавь света в гостиной";
    engine.resolveGuess(requireGuess(engine.interpret(phrase, context), 40),
                        true);
    context.devices.front().properties.at("brightness.level") = 58;
    ++context.state_revision;
    const auto learned = engine.interpret(phrase, context);
    requireBrightness(learned, NluStage::FastRouter, 11, 68,
                      "The literal acceptance example");
    require(!learned.guess && llm.synonym_calls == 1 && llm.plan_calls == 0,
            "The confirmed example never invokes the LLM again");
}

void checkSynonymConfidence(const fs::path &directory, const fs::path &model) {
    const auto config = poolConfig(directory, model);
    const auto context = house();
    SynonymModel llm;
    llm.use_choice = true;
    auto engine = llm.create(config);

    const auto baseline = engine.interpret(brighter_example, context);
    requireBrightness(baseline, NluStage::FastRouter, 11, 40, "Base example");
    require(!baseline.guess && llm.synonym_calls == 0 && llm.plan_calls == 0,
            "An unambiguous ONNX result does not invoke LLM or offer training");

    const auto check = [&](std::optional<SynonymChoice> choice,
                           const std::string &label) {
        llm.choice = choice;
        requireNoExecution(engine.interpret(brighter_alias, context), label);
        require(llm.plan_calls == 0,
                label + " must not fall through to the executable JSON plan");
    };
    check(std::nullopt, "No synonym match");
    require(llm.turn.find(brighter_alias) != std::string::npos,
            "The scorer receives the entire request");
    const auto selected = std::find(llm.candidates.begin(),
                                    llm.candidates.end(), brighter_example);
    require(selected != llm.candidates.end() && llm.candidates.size() >= 2,
            "ONNX supplies the base commands for the synonym check");
    const auto index =
        static_cast<std::size_t>(selected - llm.candidates.begin());
    check(SynonymChoice{llm.candidates.size(), .99F},
          "Unknown candidate index");
    check(SynonymChoice{index, -.01F}, "Negative probability");
    check(SynonymChoice{index, 1.01F}, "Probability above one");
    check(SynonymChoice{index, std::numeric_limits<float>::infinity()},
          "Infinite probability");
    check(SynonymChoice{index, std::numeric_limits<float>::quiet_NaN()},
          "NaN probability");
    check(SynonymChoice{index, std::nextafter(config.synonym_threshold, 0.F)},
          "Probability directly below the threshold");
    for (const auto confidence :
         {config.synonym_threshold,
          std::nextafter(config.synonym_threshold, 1.F), 1.F}) {
        llm.choice = SynonymChoice{index, confidence};
        const auto result = engine.interpret(brighter_alias, context);
        const auto id = requireGuess(result, 40);
        require(result.guess->confidence == confidence,
                "The guess reports the verified candidate's probability");
        engine.resolveGuess(id, false);
    }
    engine.flushCommandPool();
    require(!fs::exists(config.command_pool_path),
            "Refused and discarded guesses never reach the snapshot");

    SynonymModel logits;
    auto scored = logits.create(config);
    const auto check_logits = [&](std::vector<float> values,
                                  const char *label) {
        logits.logits = std::move(values);
        requireNoExecution(scored.interpret(brighter_alias, context), label);
    };
    check_logits({}, "Missing model scores");
    require(logits.candidates.size() == 2,
            "The logits fixture presents two commands and a no-match option");
    check_logits({10.F}, "Incomplete model scores");
    check_logits({0.F, 0.F, 10.F}, "Explicit no-match winner");
    check_logits({10.F, 10.F, 0.F}, "Tied candidate scores");
    check_logits({10.F, 0.F, 10.F}, "Tie between candidate and no-match");
    check_logits({10.F, 0.F, std::numeric_limits<float>::quiet_NaN()},
                 "Non-finite alternative score");
    require(logits.plan_calls == 0,
            "Invalid model scores cannot enable unrestricted plan generation");
    logits.logits.assign(logits.candidates.size() + 1, 0.F);
    logits.logits.at(index) = 10.F;
    const auto result = scored.interpret(brighter_alias, context);
    scored.resolveGuess(requireGuess(result, 40), false);
    const auto expected =
        1.F / (1.F + logits.candidates.size() * std::exp(-10.F));
    require(std::abs(result.guess->confidence - expected) < .00001F,
            "Candidate probability includes every alternative and no-match");
}

void checkSynonymSemantics(const fs::path &directory, const fs::path &model) {
    auto config = poolConfig(directory, model);
    config.service_actions.add({"music.play",
                                "Музыка",
                                {"Включи музыку"},
                                {{"query", actions::ArgumentType::String}}});
    SynonymModel llm;
    llm.use_choice = true;
    auto engine = llm.create(config);
    const auto context = house();

    llm.plan =
        R"([{"action":"device","device_id":11,"operation_id":"brightness.set","arguments":[40]}])";
    for (const auto *phrase :
         {"Не добавь света в гостиной", "Добавь света на кухне",
          "Ярче свет в гостиной на 25"}) {
        requireNoExecution(engine.interpret(phrase, context),
                           "No whole-command match for «" +
                               std::string(phrase) + "»");
    }

    llm.plan =
        R"([{"action":"device","device_id":11,"operation_id":"brightness.set","arguments":[40]},{"action":"save"}])";
    const auto compound =
        engine.interpret("Ярче свет в гостиной и сохрани", context);
    require(compound.used_stage == NluStage::LlamaFallback && !compound.guess &&
                compound.actions.size() == 2 &&
                std::get<DeviceOperationAction>(compound.actions.front())
                        .device_id == 11 &&
                std::get<SystemAction>(compound.actions.back()).kind ==
                    SystemAction::Kind::Save,
            "A compound plan retains its ordered actions without training");

    llm.plan =
        R"([{"action":"service","id":"music.play","arguments":{"query":"джаз"}}])";
    const auto service = engine.interpret("Включи музыку джаз", context);
    require(only<ServiceAction>(service, NluStage::LlamaFallback)
                        .arguments.at("query") == Value{std::string("джаз")} &&
                !service.guess,
            "A parameterized service retains normal plan validation without "
            "training");

    llm.choose_brighter = true;
    for (const auto *conflicting :
         {"Не ярче свет в гостиной", "Ярче свет на кухне",
          "Ярче свет в гостиной на 25"}) {
        const auto result = engine.interpret(conflicting, context);
        requireNoExecution(result, "A high score for a conflicting command");
    }
    auto missing = context;
    ++missing.topology_revision;
    missing.devices.erase(missing.devices.begin());
    requireNoExecution(engine.interpret(brighter_alias, missing),
                       "The base command's current device is absent");
    auto ambiguous = context;
    ++ambiguous.topology_revision;
    ambiguous.devices.push_back(ambiguous.devices.front());
    ambiguous.devices.back().id = 101;
    requireNoExecution(engine.interpret(brighter_alias, ambiguous),
                       "The base command's current target is ambiguous");
}

void checkExplicitActionConflicts(const fs::path &directory,
                                  const fs::path &model) {
    auto config = poolConfig(directory, model);
    writeFile(config.fast_vocab_path,
              "[PAD]\n[UNK]\n[CLS]\n[SEP]\nустройства\nсейчас\n");
    writeFile(config.fast_intents_path, "scan\tПросканируй устройства\n");
    config.service_actions.add(
        {"clock.time", "Время", {"Который час сейчас"}, {}});
    config.service_actions.add(
        {"scene.quiet", "Тихий режим", {"Не буди устройства"}, {}});
    const auto context = house();
    SynonymModel llm;
    auto engine = llm.create(config);

    constexpr std::string_view save = "Сохрани устройства сейчас";
    for (const auto *candidate :
         {"Просканируй устройства", "Который час сейчас"}) {
        llm.logit_winner = candidate;
        requireNoExecution(engine.interpret(save, context),
                           "An explicit save conflicts with " +
                               std::string(candidate));
    }
    require(llm.synonym_calls == 2 && llm.plan_calls == 0,
            "A confident conflicting choice never produces a plan");

    constexpr auto scan_alias = "Поищи устройства сейчас";
    llm.logit_winner = "Просканируй устройства";
    const auto guessed = engine.interpret(scan_alias, context);
    require(only<SystemAction>(guessed, NluStage::LlamaFallback).kind ==
                    SystemAction::Kind::Scan &&
                guessed.guess,
            "A matching scan alias can be confirmed");
    engine.resolveGuess(guessed.guess->id, true);
    require(only<SystemAction>(engine.interpret(scan_alias, context),
                               NluStage::FastRouter)
                    .kind == SystemAction::Kind::Scan,
            "The scan alias is available from the learned embedding");
    llm.logit_winner.reset();
    requireNoExecution(engine.interpret(save, context),
                       "An explicit save near a learned scan alias");
    require(llm.synonym_calls == 4 && llm.plan_calls == 0,
            "The identical learned vector does not override an explicit save");

    constexpr auto time_alias = "Точное время сейчас";
    llm.logit_winner = "Который час сейчас";
    const auto time = engine.interpret(time_alias, context);
    require(only<ServiceAction>(time, NluStage::LlamaFallback).id ==
                    "clock.time" &&
                time.guess,
            "A matching service alias can be confirmed");
    engine.resolveGuess(time.guess->id, true);
    require(only<ServiceAction>(engine.interpret(time_alias, context),
                                NluStage::FastRouter)
                    .id == "clock.time",
            "The service alias is available from the learned embedding");
    llm.logit_winner.reset();
    requireNoExecution(engine.interpret("Сохрани сейчас", context),
                       "An explicit save near a learned service alias");

    const auto calls = llm.synonym_calls;
    const auto quiet = engine.interpret("Нафаня, НЕ буди устройства!", context);
    require(only<ServiceAction>(quiet, NluStage::FastRouter).id ==
                    "scene.quiet" &&
                !quiet.guess,
            "A registered phrase with negation matches exactly");
    requireNoExecution(engine.interpret("Не который час сейчас", context),
                       "A new negation of an ordinary registered phrase");
    require(llm.synonym_calls == calls && llm.plan_calls == 0,
            "Neither exact routing nor negation invokes either LLM path");
    llm.logit_winner = "Не буди устройства";
    requireNoExecution(
        engine.interpret("Буди устройства", context),
        "A guess may not substitute a negative registered phrase");

    writeFile(config.fast_vocab_path,
              "[PAD]\n[UNK]\n[CLS]\n[SEP]\nяркость\nсейчас\n");
    writeFile(config.fast_intents_path,
              "read_brightness\tПокажи яркость лампы в гостиной\n"
              "set_brightness\tУстанови яркость лампы в гостиной\n");
    SynonymModel brightness;
    auto brightness_engine = brightness.create(config);
    brightness.logit_winner = "Покажи яркость лампы в гостиной";
    requireNoExecution(brightness_engine.interpret(
                           "Установи яркость лампы в гостиной сейчас", context),
                       "Reading brightness conflicts with an explicit write");
    require(brightness.synonym_calls == 1 && brightness.plan_calls == 0,
            "The conflicting brightness choice reaches the synonym check");
}

void checkSynonymFeedback(const fs::path &directory, const fs::path &model) {
    const auto config = poolConfig(directory, model);
    SynonymModel llm;
    llm.use_choice = true;
    llm.choose_brighter = true;
    auto engine = llm.create(config);
    auto context = house();

    const auto first =
        requireGuess(engine.interpret(brighter_alias, context), 40);
    engine.resolveGuess(std::numeric_limits<std::uint64_t>::max(), true);
    engine.flushCommandPool();
    require(!fs::exists(config.command_pool_path),
            "A pending guess and a foreign decision leave the pool clean");
    const auto second =
        requireGuess(engine.interpret(brighter_alias, context), 40);
    require(second != first,
            "Different utterances receive different guess IDs");
    // A late positive decision must also be harmless if a client omitted
    // feedback for the first utterance before starting a new one.
    engine.resolveGuess(first, true);
    engine.flushCommandPool();
    require(!fs::exists(config.command_pool_path),
            "A positive decision for a superseded utterance enabled learning");
    engine.resolveGuess(first, false);
    engine.resolveGuess(second, false);
    const auto accepted =
        requireGuess(engine.interpret(brighter_alias, context), 40);
    require(accepted != second && accepted != first && llm.synonym_calls == 3,
            "Cancelled and late decisions never enable the fast path");
    engine.resolveGuess(accepted, true);
    engine.resolveGuess(accepted, true);
    engine.resolveGuess(accepted, false);
    require(llm.synonym_calls == 3 && llm.plan_calls == 0,
            "Applying a guess decision does not run either LLM path");

    context.devices.front().properties.at("brightness.level") = 58;
    ++context.state_revision;
    const auto repeat = engine.interpret(brighter_alias, context);
    requireBrightness(repeat, NluStage::FastRouter, 11, 68, "Learned alias");
    require(!repeat.guess && llm.synonym_calls == 3,
            "A confirmed alias bypasses LLM and never creates another guess");
    const auto nearby =
        engine.interpret("Добавь свет в гостиной ярче", context);
    requireBrightness(nearby, NluStage::FastRouter, 11, 68, "Nearby embedding");
    require(
        !nearby.guess && llm.synonym_calls == 3,
        "Another string with the same embedding uses the learned ONNX example");

    llm.choose_brighter = false;
    llm.plan =
        R"([{"action":"device","device_id":11,"operation_id":"brightness.set","arguments":[68]}])";
    requireNoExecution(engine.interpret("Не ярче свет в гостиной", context),
                       "A negation of the learned command");
    const auto other_room = engine.interpret("Ярче свет на кухне", context);
    if (other_room.actions.size() == 1 &&
        std::holds_alternative<DeviceOperationAction>(
            other_room.actions.front())) {
        const auto &action =
            std::get<DeviceOperationAction>(other_room.actions.front());
        require(
            action.device_id == 12 && action.operation_id == "brightness.set" &&
                action.arguments == std::vector<Value>{90} && !other_room.guess,
            "The learned embedding must never substitute its original room");
    } else {
        requireNoExecution(other_room,
                           "Different room near the learned embedding");
    }
    const auto other_value =
        engine.interpret("Ярче свет в гостиной на 25", context);
    if (other_value.actions.size() == 1 &&
        std::holds_alternative<DeviceOperationAction>(
            other_value.actions.front())) {
        const auto &action =
            std::get<DeviceOperationAction>(other_value.actions.front());
        require(
            action.device_id == 11 && action.operation_id == "brightness.set" &&
                action.arguments == std::vector<Value>{83} &&
                !other_value.guess,
            "The learned embedding must never substitute its original delta");
    } else {
        requireNoExecution(other_value,
                           "Different value near the learned embedding");
    }
}

std::string snapshotBytes(const fs::path &path) {
    std::ifstream file(path, std::ios::binary);
    require(static_cast<bool>(file), "The command pool snapshot can be read");
    return {std::istreambuf_iterator<char>(file),
            std::istreambuf_iterator<char>()};
}

void checkLearnedStageMargin(const fs::path &directory, const fs::path &model) {
    auto config = poolConfig(directory, model);
    config.fast_path_margin = .15F;
    const auto context = house();
    SynonymModel llm;
    llm.use_choice = true;
    llm.choose_brighter = true;
    {
        auto engine = llm.create(config);
        engine.resolveGuess(
            requireGuess(engine.interpret(third_brighter_alias, context), 40),
            true);
        const auto result =
            engine.interpret("Ярче ярче свет в гостиной", context);
        // Cosine against the linked original (1,0) is about .894.
        // Counting that original as a competitor would drop the .15 margin.
        requireBrightness(result, NluStage::FastRouter, 11, 40,
                          "The original and its alias share the ONNX margin");
        require(!result.guess && llm.synonym_calls == 1,
                "The original does not compete with its learned variant");
    }

    const auto intents = snapshotBytes(config.fast_intents_path);
    writeFile(config.fast_intents_path,
              intents + "increase_brightness\tярче свет на кухне\n");
    llm.choose_brighter = false;
    auto competing = llm.create(config);
    const auto result =
        competing.interpret("Посветлее ярче ярче свет", context);
    requireNoExecution(result, "Similar relative commands in different rooms");
    require(llm.synonym_calls == 2 &&
                std::find(llm.candidates.begin(), llm.candidates.end(),
                          "ярче свет на кухне") != llm.candidates.end(),
            "The ONNX margin still applies to a different command of the same "
            "intent");
    const auto explicit_target =
        competing.interpret("Ярче ярче свет в гостиной", context);
    requireNoExecution(
        explicit_target,
        "A same-intent competitor for a request with explicit room");
    require(llm.synonym_calls == 3, "An explicit target cannot bypass the "
                                    "pooled margin by retrying as an intent");
}

void checkServiceSourceChange(const fs::path &directory,
                              const fs::path &model) {
    auto config = poolConfig(directory, model);
    config.service_actions.add(
        {"light.brighten", "Освещение", {"Ярче свет"}, {}});
    SynonymModel llm;
    llm.logit_winner = "Ярче свет";
    constexpr std::string_view alias = "Ярче света";
    {
        auto engine = llm.create(config);
        const auto known = engine.interpret("Нафаня, ЯРЧЕ свет!", {});
        require(only<ServiceAction>(known, NluStage::FastRouter).id ==
                        "light.brighten" &&
                    !known.guess && llm.synonym_calls == 0,
                "The real encoder routes the normalized known service phrase");
        const auto chosen = engine.interpret(alias, {});
        require(only<ServiceAction>(chosen, NluStage::LlamaFallback).id ==
                        "light.brighten" &&
                    chosen.guess,
                "The scorer may match an unrecognized phrase to a service");
        engine.resolveGuess(chosen.guess->id, true);
        require(only<ServiceAction>(engine.interpret(alias, {}),
                                    NluStage::FastRouter)
                        .id == "light.brighten",
                "The learned alias resolves to the original service");
        engine.flushCommandPool();
    }
    config.service_actions = {};
    config.service_actions.add({"light.brighten", "Освещение", {"Свет"}, {}});
    SynonymModel changed;
    auto restarted = changed.create(config);
    requireNoExecution(
        restarted.interpret(alias, {}),
        "The service ID and schema survived but its example changed");
    require(only<ServiceAction>(restarted.interpret("Свет", {}),
                                NluStage::FastRouter)
                    .id == "light.brighten",
            "The replacement service's own phrase remains available");
}

class SnapshotWriter {
  public:
    void beforePublish() {
        std::unique_lock lock(mutex_);
        ++attempts_;
        ready_.notify_all();
        require(ready_.wait_for(lock, std::chrono::seconds(5),
                                [&] { return !blocked_; }),
                "Test must release the command pool writer");
        if (failed_)
            throw std::runtime_error(
                "Injected command pool publication failure");
    }

    void setBlocked(bool blocked) {
        std::lock_guard lock(mutex_);
        blocked_ = blocked;
        ready_.notify_all();
    }

    void setFailed(bool failed) {
        std::lock_guard lock(mutex_);
        failed_ = failed;
    }

    int attempts() {
        std::lock_guard lock(mutex_);
        return attempts_;
    }

    void waitForAttempt(int expected) {
        std::unique_lock lock(mutex_);
        require(ready_.wait_for(lock, std::chrono::seconds(5),
                                [&] { return attempts_ >= expected; }),
                "The batch threshold must start a background snapshot");
    }

  private:
    std::mutex mutex_;
    std::condition_variable ready_;
    int attempts_ = 0;
    bool blocked_ = false;
    bool failed_ = false;
};

void checkCommandPoolRestart(const fs::path &directory, const fs::path &model) {
    auto config = poolConfig(directory, model);
    config.command_pool_save_every = 2;
    const auto context = house();
    SnapshotWriter writer;
    SynonymModel llm;
    llm.use_choice = true;
    llm.choose_brighter = true;
    {
        auto engine = llm.create(config, {[&] { writer.beforePublish(); }});
        const auto first =
            requireGuess(engine.interpret(brighter_alias, context), 40);
        engine.resolveGuess(first, true);
        engine.resolveGuess(first, true);
        const auto unknown =
            requireGuess(engine.interpret(second_brighter_alias, context), 40);
        engine.resolveGuess(unknown, false);
        require(writer.attempts() == 0 && !fs::exists(config.command_pool_path),
                "N−1 confirmed links and discarded guesses leave the disk "
                "unchanged");

        writer.setBlocked(true);
        try {
            const auto second = requireGuess(
                engine.interpret(second_brighter_alias, context), 40);
            engine.resolveGuess(second, true);
            writer.waitForAttempt(1);
            require(!fs::exists(config.command_pool_path),
                    "The snapshot is invisible before atomic publication");
            const auto third = requireGuess(
                engine.interpret(third_brighter_alias, context), 40);
            engine.resolveGuess(third, true);
            requireBrightness(engine.interpret(brighter_alias, context),
                              NluStage::FastRouter, 11, 40,
                              "ONNX while disk publication is blocked");
        } catch (...) {
            writer.setBlocked(false);
            throw;
        }
        writer.setBlocked(false);
        engine.flushCommandPool();
        require(writer.attempts() >= 2,
                "Flush saves the entry confirmed during the older publication");
    }
    const auto snapshot = snapshotBytes(config.command_pool_path);
    require(
        !snapshot.empty() && snapshot.find(brighter_alias) == std::string::npos,
        "A snapshot contains learned embeddings without storing request text");

    writePoolIntents(config, true);
    auto changed = context;
    changed.devices.front().id = 111;
    changed.devices.front().properties.at("brightness.level") = 71;
    ++changed.topology_revision;
    ++changed.state_revision;
    SynonymModel restart;
    {
        auto restored = restart.create(config);
        fs::rename(config.command_pool_path, directory / "retained-snapshot");
        for (const auto phrase :
             {brighter_alias, second_brighter_alias, third_brighter_alias}) {
            const auto result = restored.interpret(phrase, changed);
            requireBrightness(result, NluStage::FastRouter, 111, 81,
                              "Restored alias with a changed device and state");
            require(!result.guess, "A restored alias has no pending guess");
        }
        require(restart.synonym_calls == 0 && restart.plan_calls == 0,
                "Restored vectors work before the first query and without disk "
                "access");
        fs::rename(directory / "retained-snapshot", config.command_pool_path);
    }
    require(snapshotBytes(config.command_pool_path) == snapshot,
            "Routing restored links leaves their snapshot unchanged");

    writePoolIntents(config, false, true);
    {
        auto removed = restart.create(config);
        requireNoExecution(removed.interpret(brighter_alias, context),
                           "A saved alias of an obsolete base command");
    }
    writePoolIntents(config);

    auto mismatched = config;
    const auto other_vocab = directory / "alternate-vocab.txt";
    writeFile(other_vocab, snapshotBytes(config.fast_vocab_path) + "другая\n");
    mismatched.fast_vocab_path = other_vocab.string();
    {
        auto incompatible = restart.create(mismatched);
        requireNoExecution(incompatible.interpret(brighter_alias, context),
                           "An alias from an incompatible tokenizer");
    }
    require(snapshotBytes(config.command_pool_path) == snapshot,
            "Incompatible snapshots stay available for recovery");

    auto corrupt = snapshot;
    corrupt.resize(corrupt.size() - 1);
    writeFile(config.command_pool_path, corrupt);
    {
        auto broken = restart.create(config);
        requireNoExecution(broken.interpret(brighter_alias, context),
                           "A truncated snapshot is never loaded partially");
        requireBrightness(broken.interpret(brighter_example, context),
                          NluStage::FastRouter, 11, 40,
                          "Base command after a corrupt snapshot");
    }
    {
        auto broken = llm.create(config);
        broken.resolveGuess(
            requireGuess(broken.interpret(brighter_alias, context), 40), true);
        expectException<std::runtime_error>([&] { broken.flushCommandPool(); });
    }
    require(snapshotBytes(config.command_pool_path) == corrupt,
            "A corrupt snapshot is not silently overwritten by fresh learning");
}

void checkCommandPoolWriteFailure(const fs::path &directory,
                                  const fs::path &model) {
    auto config = poolConfig(directory, model);
    config.command_pool_save_every = 1;
    const auto context = house();
    SnapshotWriter writer;
    SynonymModel llm;
    llm.use_choice = true;
    llm.choose_brighter = true;
    {
        auto engine = llm.create(config, {[&] { writer.beforePublish(); }});
        engine.resolveGuess(
            requireGuess(engine.interpret(brighter_alias, context), 40), true);
        engine.flushCommandPool();
        const auto previous = snapshotBytes(config.command_pool_path);
        const auto attempts = writer.attempts();
        writer.setFailed(true);
        engine.resolveGuess(
            requireGuess(engine.interpret(second_brighter_alias, context), 40),
            true);
        writer.waitForAttempt(attempts + 1);
        expectException<std::runtime_error>([&] { engine.flushCommandPool(); });
        require(snapshotBytes(config.command_pool_path) == previous,
                "A failed publication leaves the previous snapshot intact");
        requireBrightness(engine.interpret(second_brighter_alias, context),
                          NluStage::FastRouter, 11, 40,
                          "New alias after a snapshot write failure");
        writer.setFailed(false);
        engine.flushCommandPool();
        require(
            snapshotBytes(config.command_pool_path) != previous,
            "Flush retries the retained changes after the filesystem recovers");
    }
    SynonymModel restart;
    auto restored = restart.create(config);
    for (const auto phrase : {brighter_alias, second_brighter_alias})
        requireBrightness(restored.interpret(phrase, context),
                          NluStage::FastRouter, 11, 40,
                          "Alias restored after a retried write");
    require(restart.synonym_calls == 0,
            "A retried write persists every confirmed alias");
}

} // namespace

int main(int argc, char **argv) {
    try {
        require(argc == 2, "Expected the small ONNX encoder fixture path");
        const platform::TemporaryDirectory temp(fs::temp_directory_path(),
                                                "smart-home-nlu-tests-");
        checkConfigAndEncoder(temp.path(), argv[1]);
        checkFastPath();
        checkClarification();
        checkReadAmbiguity();
        checkFallbackAndValidation();
        checkServiceRouting();
        checkServiceFallback();
        checkStaticActionPlan();
        checkLiteralSynonym(temp.path() / "literal", argv[1]);
        checkSynonymConfidence(temp.path() / "confidence", argv[1]);
        checkSynonymSemantics(temp.path() / "semantics", argv[1]);
        checkExplicitActionConflicts(temp.path() / "action-conflicts", argv[1]);
        checkSynonymFeedback(temp.path() / "feedback", argv[1]);
        checkLearnedStageMargin(temp.path() / "margin", argv[1]);
        checkServiceSourceChange(temp.path() / "service-pool", argv[1]);
        checkCommandPoolRestart(temp.path() / "restart", argv[1]);
        checkCommandPoolWriteFailure(temp.path() / "write-failure", argv[1]);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
