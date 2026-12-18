#include "Testing.h"

#include <array>
#include <stdexcept>
#include <string>

namespace smart_home::actions {
namespace {

std::tm localTime(const detail::Clock &now) {
    const auto instant = now();
    std::tm local{};
    if (!localtime_r(&instant, &local))
        throw std::runtime_error("Cannot obtain local calendar time.");
    return local;
}

const char *plural(int count, const std::array<const char *, 3> &forms) {
    const auto lastTwo = count % 100;
    if (lastTwo >= 11 && lastTwo <= 14)
        return forms[2];
    const auto last = count % 10;
    if (last == 1)
        return forms[0];
    return last >= 2 && last <= 4 ? forms[1] : forms[2];
}

std::string minutes(int count) {
    constexpr std::array tens{"",          "",       "двадцать ",
                              "тридцать ", "сорок ", "пятьдесят "};
    const auto last = count % 10;
    if (count / 10 != 1 && (last == 1 || last == 2))
        return std::string(tens.at(count / 10)) + (last == 1 ? "одна" : "две");
    return std::to_string(count);
}

ActionResult timeReply(const detail::Clock &now) {
    const auto local = localTime(now);
    return {ActionResult::Status::Success,
            "Сейчас " + std::to_string(local.tm_hour) + " " +
                plural(local.tm_hour, {"час", "часа", "часов"}) + " " +
                minutes(local.tm_min) + " " +
                plural(local.tm_min, {"минута", "минуты", "минут"}) + "."};
}

std::string ordinalDay(int day) {
    constexpr std::array ordinals{"",
                                  "первое",
                                  "второе",
                                  "третье",
                                  "четвёртое",
                                  "пятое",
                                  "шестое",
                                  "седьмое",
                                  "восьмое",
                                  "девятое",
                                  "десятое",
                                  "одиннадцатое",
                                  "двенадцатое",
                                  "тринадцатое",
                                  "четырнадцатое",
                                  "пятнадцатое",
                                  "шестнадцатое",
                                  "семнадцатое",
                                  "восемнадцатое",
                                  "девятнадцатое",
                                  "двадцатое",
                                  "тридцатое"};
    if (day <= 20)
        return ordinals.at(day);
    if (day == 30)
        return ordinals.back();
    return std::string(day < 30 ? "двадцать " : "тридцать ") +
           ordinals.at(day % 10);
}

ActionResult dateReply(const detail::Clock &now) {
    constexpr std::array months{"января",   "февраля", "марта",  "апреля",
                                "мая",      "июня",    "июля",   "августа",
                                "сентября", "октября", "ноября", "декабря"};
    const auto local = localTime(now);
    return {ActionResult::Status::Success, "Сегодня " +
                                               ordinalDay(local.tm_mday) + " " +
                                               months.at(local.tm_mon) + "."};
}

} // namespace

void detail::registerBuiltinActions(ActionRegistry &registry,
                                    const Clock &now) {
    if (!now)
        throw std::invalid_argument("Service action clock is required.");
    for (const auto *id : {"clock.time", "clock.date", "assistant.greeting"})
        if (registry.catalog().find(id))
            throw std::invalid_argument(
                "Builtin service action ID is already registered.");

    registry.add({"clock.time",
                  "Назвать текущее время",
                  {"Который час", "Сколько времени"},
                  {}},
                 [now](const ServiceAction &, const ActionContext &) {
                     return timeReply(now);
                 });
    registry.add({"clock.date",
                  "Назвать текущую дату",
                  {"Какая сегодня дата", "Какое сегодня число"},
                  {}},
                 [now](const ServiceAction &, const ActionContext &) {
                     return dateReply(now);
                 });
    registry.add(
        {"assistant.greeting", "Поздороваться", {"Привет", "Здравствуй"}, {}},
        [](const ServiceAction &, const ActionContext &) {
            return ActionResult{ActionResult::Status::Success, "Привет!"};
        });
}

void registerBuiltinActions(ActionRegistry &registry) {
    detail::registerBuiltinActions(registry, [] { return std::time(nullptr); });
}

} // namespace smart_home::actions
