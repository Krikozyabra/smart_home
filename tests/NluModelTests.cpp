#include "TestUtil.h"
#include "nlu/CascadeNluEngine.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <functional>
#include <iostream>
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

} // namespace

int main(int argc, char **argv) {
    try {
        require(argc == 5 || argc == 6, "Expected ONNX, WordPiece, intents, "
                                        "GGUF and optional minimum accuracy");
        auto minimum = 0.0;
        if (argc == 6) {
            std::size_t consumed = 0;
            minimum = std::stod(argv[5], &consumed);
            require(argv[5][consumed] == '\0' && std::isfinite(minimum) &&
                        minimum >= 0.0 && minimum <= 1.0,
                    "Minimum accuracy must be between 0 and 1");
        }

        const auto startup = Clock::now();
        CascadeNluEngine engine(NluConfig{argv[1], argv[2], argv[3], argv[4]});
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
