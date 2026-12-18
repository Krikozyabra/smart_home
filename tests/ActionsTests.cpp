#include "TestUtil.h"
#include "Testing.h"
#include "actions/ActionRegistry.h"

#include <iostream>
#include <utility>

using namespace smart_home::actions;
using namespace std::chrono_literals;

namespace {

ActionDescriptor descriptor(std::string id = "test.service") {
    return {std::move(id),
            "Проверка",
            {"Выполни проверку"},
            {{"text", ArgumentType::String},
             {"count", ArgumentType::Integer},
             {"enabled", ArgumentType::Boolean, false}}};
}

void catalogValidation() {
    ActionCatalog catalog;
    require(catalog.entries().empty() && !catalog.accepts({"test.service", {}}),
            "The catalog starts empty.");
    catalog.add(descriptor("a.sub_2.service"));
    catalog.add(descriptor());
    require(catalog.entries().size() == 2 &&
                catalog.entries()[0].id == "a.sub_2.service" &&
                catalog.entries()[1].id == "test.service",
            "Entries must keep registration order.");

    const auto invalid = [&](auto change) {
        auto bad = descriptor("test.next");
        change(bad);
        expectException<std::invalid_argument>(
            [&] { catalog.add(std::move(bad)); });
        require(catalog.entries().size() == 2,
                "Failed registration changed the catalog.");
    };
    for (const auto *id : {"service", ".a", "a.", "a..b", "0.b", "a.B", "a._b",
                           "a.b ", "test.service"})
        invalid([id](auto &d) { d.id = id; });
    invalid([](auto &d) { d.description = " \t\n"; });
    invalid([](auto &d) { d.description = std::string("bad\0text", 8); });
    invalid([](auto &d) { d.description = "\xc0\xaf"; });
    invalid([](auto &d) { d.examples.clear(); });
    invalid([](auto &d) { d.examples.push_back("　 "); });
    invalid([](auto &d) { d.examples.push_back("\xed\xa0\x80"); });
    invalid([](auto &d) { d.arguments[0].name = "text.extra"; });
    invalid([](auto &d) { d.arguments[0].name = d.arguments[1].name; });
    invalid(
        [](auto &d) { d.arguments[0].type = static_cast<ArgumentType>(9); });

    ServiceAction good{"test.service",
                       {{"text", std::string(" пример ")}, {"count", 0}}};
    require(catalog.accepts(good),
            "Omitting an optional parameter must be valid.");
    good.arguments.emplace("enabled", false);
    require(catalog.accepts(good), "Explicit false must be valid.");
    const auto rejected = [&](auto change) {
        auto bad = good;
        change(bad);
        require(!catalog.accepts(bad),
                "Invalid action passed schema validation.");
    };
    rejected([](auto &a) { a.id = "missing.action"; });
    rejected([](auto &a) { a.arguments.erase("text"); });
    rejected([](auto &a) { a.arguments.emplace("unknown", 0); });
    rejected([](auto &a) { a.arguments["text"] = 'a'; });
    rejected([](auto &a) { a.arguments["text"] = std::string(" \t"); });
    rejected(
        [](auto &a) { a.arguments["text"] = std::string("bad\0text", 8); });
    rejected(
        [](auto &a) { a.arguments["text"] = std::string("\xf4\x90\x80\x80"); });
    rejected([](auto &a) { a.arguments["count"] = 1.0; });
    rejected([](auto &a) { a.arguments["count"] = true; });
    rejected([](auto &a) { a.arguments["enabled"] = 1; });
}

class CountingAction final : public IAction {
  public:
    explicit CountingAction(int &calls) : calls_(calls) {}

    ActionResult execute(const ServiceAction &,
                         const ActionContext &) override {
        ++calls_;
        return {ActionResult::Status::Success, std::nullopt};
    }

  private:
    int &calls_;
};

void registryOwnership() {
    ActionRegistry registry;
    int objectCalls = 0;
    int functionCalls = 0;
    registry.add(descriptor(), std::make_unique<CountingAction>(objectCalls));
    auto copy = registry.catalog();
    const auto handler = [&](const ServiceAction &,
                             const ActionContext &) -> ActionResult {
        ++functionCalls;
        throw std::runtime_error("Handler failure");
    };
    registry.add(descriptor("test.function"), handler);
    copy.add(descriptor("test.copy"));
    require(!copy.find("test.function") &&
                !registry.catalog().find("test.copy"),
            "Copying the catalog must sever ownership of entries.");
    expectException<std::invalid_argument>(
        [&] { registry.add(descriptor(), handler); });
    expectException<std::invalid_argument>(
        [&] { registry.add(descriptor("no_dot"), handler); });
    using Handler = std::function<ActionResult(const ServiceAction &,
                                               const ActionContext &)>;
    expectException<std::invalid_argument>(
        [&] { registry.add(descriptor("test.null"), Handler{}); });
    expectException<std::invalid_argument>([&] {
        registry.add(descriptor("test.null"), std::unique_ptr<IAction>{});
    });
    require(registry.catalog().entries().size() == 2,
            "A failed registration left an entry.");

    std::atomic_bool cancelled{false};
    const ActionContext context{std::chrono::steady_clock::now() + 10s,
                                cancelled};
    const ServiceAction good{"test.service",
                             {{"text", std::string("пример")}, {"count", 3}}};
    const auto result = registry.execute(good, context);
    require(result.status == ActionResult::Status::Success && !result.reply &&
                objectCalls == 1,
            "The original handler must survive failed registrations and "
            "produce silent success.");
    expectException<std::invalid_argument>(
        [&] { registry.execute({"test.copy", good.arguments}, context); });
    expectException<std::invalid_argument>(
        [&] { registry.execute({"test.service", {}}, context); });
    expectException<std::runtime_error>(
        [&] { registry.execute({"test.function", good.arguments}, context); });
    require(objectCalls == 1 && functionCalls == 1,
            "Only the selected valid handler must execute.");

    const ActionContext expired{std::chrono::steady_clock::now(), cancelled};
    require(registry.execute(good, expired).status ==
                    ActionResult::Status::Failed &&
                objectCalls == 1,
            "An expired request must skip the handler.");
    cancelled = true;
    require(registry.execute(good, context).status ==
                    ActionResult::Status::Failed &&
                objectCalls == 1,
            "A cancelled request must skip the handler.");
}

std::time_t localInstant(int month, int day, int hour, int minute) {
    std::tm local{};
    local.tm_year = 126;
    local.tm_mon = month - 1;
    local.tm_mday = day;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_isdst = -1;
    return std::mktime(&local);
}

void builtinReplies() {
    std::time_t instant{};
    ActionRegistry registry;
    detail::registerBuiltinActions(registry, [&] { return instant; });
    std::atomic_bool cancelled{false};
    const ActionContext context{std::chrono::steady_clock::now() + 10s,
                                cancelled};
    const auto expect = [&](const char *id, std::string_view expected) {
        const auto result = registry.execute({id, {}}, context);
        require(result.status == ActionResult::Status::Success &&
                    result.reply && *result.reply == expected,
                std::string("Unexpected reply from ") + id);
    };
    instant = localInstant(1, 31, 23, 59);
    expect("clock.date", "Сегодня тридцать первое января.");
    instant = localInstant(2, 1, 0, 0);
    expect("clock.time", "Сейчас 0 часов 0 минут.");
    expect("clock.date", "Сегодня первое февраля.");
    instant = localInstant(2, 20, 1, 1);
    expect("clock.time", "Сейчас 1 час одна минута.");
    expect("clock.date", "Сегодня двадцатое февраля.");
    instant = localInstant(2, 21, 2, 2);
    expect("clock.time", "Сейчас 2 часа две минуты.");
    expect("clock.date", "Сегодня двадцать первое февраля.");
    instant = localInstant(2, 23, 4, 4);
    expect("clock.time", "Сейчас 4 часа 4 минуты.");
    instant = localInstant(2, 23, 11, 14);
    expect("clock.time", "Сейчас 11 часов 14 минут.");
    instant = localInstant(2, 23, 14, 11);
    expect("clock.time", "Сейчас 14 часов 11 минут.");
    instant = localInstant(2, 23, 21, 21);
    expect("clock.time", "Сейчас 21 час двадцать одна минута.");
    instant = localInstant(2, 23, 22, 32);
    expect("clock.time", "Сейчас 22 часа тридцать две минуты.");
    expect("assistant.greeting", "Привет!");
}

} // namespace

int main() {
    try {
        catalogValidation();
        registryOwnership();
        builtinReplies();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
