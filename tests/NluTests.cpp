#include "GrammarBuilder.h"
#include "TestUtil.h"
#include "Testing.h"
#include "nlu/CascadeNluEngine.h"
#include "platform/TemporaryDirectory.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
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
    return {encoder.string(), vocab.string(), intents.string(), gguf.string()};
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
        R"([{"action":"room","room_id":"movie","name":"Комната для кино"}])";
    const auto implicit_room = only<AddOrUpdateRoomAction>(
        engine.interpret("Создай «Комната для кино»", context),
        NluStage::LlamaFallback);
    require(
        implicit_room.name == "Комната для кино",
        "A room keyword inside a quoted name does not trigger room editing");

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
        engine.interpret("Хочу добавить устройство с именем", context),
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
    only<SystemAction>(engine.interpret("Включи лампу в гостиной", context),
                       NluStage::LlamaFallback);
    require(models.rebuilds == 1 && models.llm_calls == 1 &&
                models.grammar.find("device-id ::= \"11\"") !=
                    std::string::npos,
            "First fallback builds one topology prefix and includes the valid "
            "device IDs");
    const auto prefix = models.prefix;
    const auto grammar = models.grammar;
    ++context.state_revision;
    context.devices.front().properties.at("brightness.level") = 61;
    models.prediction = {FastIntent::TurnOn, .91F, .07F};
    only<SystemAction>(engine.interpret("Включи лампу в гостиной", context),
                       NluStage::LlamaFallback);
    require(models.rebuilds == 1 && models.prefix == prefix &&
                models.grammar == grammar &&
                models.turn.find("\"brightness\":61") != std::string::npos,
            "State refreshes only the suffix");
    context.devices.front().id = 911;
    context.rooms.push_back({"юг\"\\\n", "Южная комната"});
    ++context.topology_revision;
    models.prediction.margin = .2F;
    models.output =
        R"([{"action":"device","device_id":911,"operation_id":"on_off.set","arguments":[true]},{"action":"save"}])";
    const auto result = engine.interpret(
        "Включи лампу в гостиной и сохрани состояние", context);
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
        {R"([{"action":"device","device_id":11,"operation_id":"on_off.set","arguments":[true]}])",
         R"([{"action":"device","device_id":911,"operation_id":"temperature.get","arguments":[]}])",
         R"([{"action":"device","device_id":911,"operation_id":"color.set","arguments":[[256,0,0]]}])",
         R"([{"action":"device","device_id":911,"operation_id":"brightness.set","arguments":[100.5]}])",
         R"([{"action":"group","room_id":"missing","ability_id":"on_off","operation_id":"on_off.set","arguments":[true]}])",
         R"([{"action":"group","room_id":"empty","ability_id":"on_off","operation_id":"on_off.set","arguments":[true]}])",
         R"([{"action":"group","room_id":"living","ability_id":"on_off","operation_id":"brightness.set","arguments":[25]}])",
         R"([{"action":"group","room_id":"living","ability_id":"brightness","operation_id":"brightness.set","arguments":[101]}])",
         R"([{"action":"read","device_id":13,"room_id":"kitchen","ability_id":"temperature"}])",
         R"([{"action":"assign","device_id":13,"room_id":"missing"}])",
         R"([{"action":"room","room_id":"new","name":"\u0000a"}])",
         R"([{"action":"add_device","preferred_room_id":"missing","preferred_name":null}])",
         R"([{"action":"add_device","preferred_room_id":null,"preferred_name":"  "}])",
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
    const auto ask =
        only<ClarifyAction>(engine.interpret("Включи то, что нужно", context),
                            NluStage::LlamaFallback);
    require(ask.pending.candidate_device_ids.size() == 2,
            "LLM clarification uses the same validator");
    only<DeviceOperationAction>(
        engine.interpret("первую", context, ask.pending),
        NluStage::Clarification);
    engine.setAmbiguityPolicy(AmbiguityPolicy::Reject);
    only<RejectAction>(engine.interpret("Включи то, что нужно", context),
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
        [&] { engine.interpret("Если нужно, включи свет", context); });
    models.fail = false;
    models.output = R"([{"action":"save"}])";
    only<SystemAction>(engine.interpret("Если нужно, сохрани", context),
                       NluStage::LlamaFallback);
    require(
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
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
