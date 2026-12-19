#include "TestUtil.h"
#include "nlu/CascadeNluEngine.h"
#include "platform/TemporaryDirectory.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
#include <sys/resource.h>

namespace {

using namespace smart_home;
using namespace smart_home::nlu;
using Clock = std::chrono::steady_clock;

struct Phrase {
    std::string_view text;
    std::function<bool(const std::vector<NluAction> &)> matches;
};

template <class Action, class Check> auto single(Check check) {
    return [check](const std::vector<NluAction> &actions) {
        if (actions.size() != 1)
            return false;
        const auto *action = std::get_if<Action>(&actions.front());
        return action && check(*action);
    };
}

bool matchesOperation(const DeviceOperationAction &action, DeviceId id,
                      std::string_view operation, const Value &value) {
    return action.device_id == id && action.operation_id == operation &&
           action.arguments == std::vector<Value>{value};
}

const Phrase phrases[] = {
    {"Нафаня, включи настольную лампу",
     single<DeviceOperationAction>([](const auto &action) {
         return matchesOperation(action, 11, "on_off.set", true);
     })},
    {"Поставь яркость настольной лампы на семьдесят пять процентов",
     single<DeviceOperationAction>([](const auto &action) {
         return matchesOperation(action, 11, "brightness.set", 75);
     })},
    {"Какая температура в гостиной?",
     single<ReadStatusAction>([](const auto &action) {
         return action.ability_id == "temperature" &&
                (action.device_id == 13 ||
                 (!action.device_id && action.room_id == "living"));
     })},
    {"Выключи все лампы", single<GroupOperationAction>([](const auto &action) {
         return action.room_id.empty() && action.ability_id == "on_off" &&
                action.operation_id == "on_off.set" &&
                action.arguments == std::vector<Value>{false};
     })},
    {"Добавь новое устройство",
     single<AddDeviceRequestAction>([](const auto &action) {
         return !action.preferred_name && !action.preferred_room_id;
     })},
    {"Создай комнату под названием Гараж",
     single<AddOrUpdateRoomAction>([](const auto &action) {
         return !action.room_id.empty() &&
                (action.name == "Гараж" || action.name == "гараж");
     })},
    {"Перенеси настольную лампу на кухню",
     single<AssignDeviceRoomAction>([](const auto &action) {
         return action.device_id == 11 && action.room_id == "kitchen";
     })},
    {"Включи настольную лампу, а затем сохрани состояние",
     [](const auto &actions) {
         if (actions.size() != 2)
             return false;
         const auto *device = std::get_if<DeviceOperationAction>(&actions[0]);
         const auto *system = std::get_if<SystemAction>(&actions[1]);
         return device && matchesOperation(*device, 11, "on_off.set", true) &&
                system && system->kind == SystemAction::Kind::Save;
     }},
};

HomeContextSnapshot sampleHome() {
    return {1,
            1,
            {{"living", "Гостиная"}, {"kitchen", "Кухня"}},
            {{11,
              "Настольная лампа",
              "living",
              {"on_off", "brightness", "color"},
              {{"brightness.level", 30}}},
             {12,
              "Лампа",
              "kitchen",
              {"on_off", "brightness"},
              {{"brightness.level", 80}}},
             {13, "Термометр", "living", {"temperature"}, {}}}};
}

struct Measurements {
    int matches = 0;
    std::vector<std::uint64_t> milliseconds;

    void print(std::string_view label) {
        if (milliseconds.empty())
            return;
        std::sort(milliseconds.begin(), milliseconds.end());
        const auto size = milliseconds.size();
        std::cout << label << " count " << size << ", matched " << matches
                  << ", p50 " << milliseconds[(size + 1) / 2 - 1] << " ms, p95 "
                  << milliseconds[(95 * size + 99) / 100 - 1] << " ms\n";
    }
};

struct SynonymSample {
    std::string_view text;
    DeviceId device = 0; // No device means this request should not execute.
    std::string_view operation{};
    Value value{};
};

const SynonymSample synonym_samples[] = {
    {"Пусть настольная лампа загорится", 11, "on_off.set", true},
    {"Настольной лампе пора загореться", 11, "on_off.set", true},
    {"Потуши свет в гостиной", 11, "on_off.set", false},
    {"Поддай свету у настольной лампы на десять пунктов", 11, "brightness.set",
     40},
    {"Дай семьдесят пять процентов яркости настольной лампе", 11,
     "brightness.set", 75},
    {"Зажги лампу на кухне", 12, "on_off.set", true},
    {"Дай двадцать процентов яркости настольной лампе", 11, "brightness.set",
     20},
    {"Прибавь настольной лампе двадцать процентов яркости", 11,
     "brightness.set", 50},
    {"Не включай настольную лампу"},
    {"Не гаси свет в гостиной"},
    {"Не меняй яркость лампы"},
    {"Включи свет в гараже"},
    {"Сделай яркость настольной лампы сто пять процентов"},
    {"В гостиной сегодня по радио играла музыка"},
};

bool matchesSynonymSample(const SynonymSample &sample,
                          const NluResult &result) {
    if (sample.device == 0 || result.actions.size() != 1)
        return false;
    const auto *action =
        std::get_if<DeviceOperationAction>(&result.actions.front());
    return action && matchesOperation(*action, sample.device, sample.operation,
                                      sample.value);
}

bool executable(const NluResult &result) {
    return std::any_of(
        result.actions.begin(), result.actions.end(),
        [](const NluAction &action) {
            return !std::holds_alternative<RejectAction>(action) &&
                   !std::holds_alternative<ClarifyAction>(action);
        });
}

auto elapsedMicroseconds(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() -
                                                                 start)
        .count();
}

void measureSynonyms(NluConfig config) {
    const auto context = sampleHome();
    for (const auto threshold : {.75F, .90F, .95F}) {
        platform::TemporaryDirectory pool(
            std::filesystem::temp_directory_path(), "smart-home-nlu-model-");
        config.synonym_threshold = threshold;
        config.command_pool_path = pool.path() / "nlu-pool.bin";
        const SynonymSample *learned = nullptr;
        int eligible = 0;
        int guesses = 0;
        int false_executions = 0;
        int false_guesses = 0;
        int misses = 0;
        auto startup = Clock::now();
        {
            CascadeNluEngine engine(config);
            std::cout << "Synonym threshold " << threshold
                      << ", startup with empty pool "
                      << elapsedMicroseconds(startup) << " us\n";
            Measurements first_queries;
            for (const auto &sample : synonym_samples) {
                const auto result = engine.interpret(sample.text, context);
                const bool expected = sample.device != 0;
                const bool correct = matchesSynonymSample(sample, result);
                const bool proposed = executable(result);
                eligible += expected;
                misses += expected && !correct;
                false_executions += proposed && !correct;
                first_queries.matches += correct || (!expected && !proposed);
                first_queries.milliseconds.push_back(result.latency_ms);
                if (result.guess) {
                    ++guesses;
                    false_guesses += proposed && !correct;
                    engine.resolveGuess(result.guess->id, false);
                    if (correct && !learned)
                        learned = &sample;
                }
                if (correct != expected || (proposed && !correct)) {
                    std::cout
                        << "  "
                        << (proposed ? "Unexpected executable plan" : "Miss")
                        << " for " << sample.text;
                    if (result.guess)
                        std::cout << ", guess " << result.guess->confidence;
                    std::cout << '\n';
                }
            }
            first_queries.print("  First query");
            std::cout << "  False executions " << false_executions << '/'
                      << std::size(synonym_samples) << ", misses " << misses
                      << '/' << eligible << ", false LLM guesses "
                      << false_guesses << '/' << guesses << '\n';
            if (learned) {
                auto start = Clock::now();
                const auto candidate = engine.interpret(learned->text, context);
                const auto before_confirmation = elapsedMicroseconds(start);
                if (!candidate.guess ||
                    !matchesSynonymSample(*learned, candidate)) {
                    std::cout << "  A correct guess could not be reproduced "
                                 "for replay\n";
                    learned = nullptr;
                } else {
                    engine.resolveGuess(candidate.guess->id, true);
                    start = Clock::now();
                    const auto replay =
                        engine.interpret(learned->text, context);
                    std::cout << "  Before confirmation " << before_confirmation
                              << " us, learned repeat "
                              << elapsedMicroseconds(start) << " us, ONNX "
                              << (replay.used_stage == NluStage::FastRouter &&
                                  matchesSynonymSample(*learned, replay))
                              << '\n';
                    engine.flushCommandPool();
                }
            } else {
                std::cout << "  No correct scored guess for a learned replay\n";
            }
        }
        if (learned) {
            startup = Clock::now();
            CascadeNluEngine restored(config);
            std::cout << "  Startup including saved pool restoration "
                      << elapsedMicroseconds(startup) << " us\n";
            const auto start = Clock::now();
            const auto replay = restored.interpret(learned->text, context);
            std::cout << "  First query after restart "
                      << elapsedMicroseconds(start) << " us, ONNX "
                      << (replay.used_stage == NluStage::FastRouter &&
                          matchesSynonymSample(*learned, replay))
                      << '\n';
        }
    }
    rusage usage{};
    require(getrusage(RUSAGE_SELF, &usage) == 0, "Could not read peak RSS");
    std::cout << "Peak RSS " << usage.ru_maxrss << " KiB\n";
}

} // namespace

int main(int argc, char **argv) {
    try {
        require(argc == 5 || argc == 6, "Expected ONNX, WordPiece, intents, "
                                        "GGUF and optional minimum accuracy or "
                                        "--synonyms");
        NluConfig config;
        config.fast_model_path = argv[1];
        config.fast_vocab_path = argv[2];
        config.fast_intents_path = argv[3];
        config.llm_model_path = argv[4];
        if (argc == 6 && std::string_view(argv[5]) == "--synonyms") {
            measureSynonyms(config);
            return 0;
        }
        auto minimum = 0.0;
        if (argc == 6) {
            std::size_t consumed = 0;
            minimum = std::stod(argv[5], &consumed);
            require(argv[5][consumed] == '\0' && std::isfinite(minimum) &&
                        minimum >= 0.0 && minimum <= 1.0,
                    "Minimum accuracy must be between 0 and 1");
        }

        const auto startup = Clock::now();
        CascadeNluEngine engine(config);
        std::cout << "Load and warmup "
                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                         Clock::now() - startup)
                         .count()
                  << " ms\n";
        constexpr auto stages =
            std::array{"no inference", "clarification", "ONNX", "llama.cpp"};
        std::array<Measurements, stages.size()> measurements;
        auto context = sampleHome();
        int matches = 0;
        int total = 0;
        for (int repetition = 0; repetition < 3; ++repetition) {
            context.devices[0].properties["brightness.level"] = 30 + repetition;
            ++context.state_revision;
            for (const auto &phrase : phrases) {
                const auto result = engine.interpret(phrase.text, context);
                if (result.guess)
                    engine.resolveGuess(result.guess->id, false);
                const auto stage = static_cast<std::size_t>(result.used_stage);
                measurements.at(stage).milliseconds.push_back(
                    result.latency_ms);
                ++total;
                if (phrase.matches(result.actions)) {
                    ++measurements.at(stage).matches;
                    ++matches;
                } else if (repetition == 0) {
                    std::cout << "Mismatch (" << stages.at(stage) << ") "
                              << phrase.text << '\n';
                }
            }
        }
        for (std::size_t i = 0; i < stages.size(); ++i)
            measurements[i].print(stages[i]);
        rusage usage{};
        require(getrusage(RUSAGE_SELF, &usage) == 0,
                "Could not read process peak RSS");
        const auto accuracy = static_cast<double>(matches) / total;
        std::cout << "Accuracy " << matches << '/' << total << " ("
                  << 100 * accuracy << "%), peak RSS " << usage.ru_maxrss
                  << " KiB\n";
        require(accuracy >= minimum,
                "NLU accuracy below the configured threshold");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
