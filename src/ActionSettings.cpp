#include "ActionSettings.h"
#include "ActionJson.h"
#include "ActionText.h"
#include "actions/BuiltinActions.h"
#include "actions/MqttActions.h"
#include "nlu/ActionPlan.h"

#include <json-c/json.h>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>

namespace smart_home::runtime {
namespace {
using actions::detail::JsonDocument;

// Не передаём в NLU содержание сценариев, ответы и адреса MQTT.
std::string fingerprint(std::string_view definition) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
    unsigned int length = 0;
    if (EVP_Digest(definition.data(), definition.size(), bytes.data(), &length,
                   EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("Could not fingerprint service settings.");
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result;
    for (unsigned int i = 0; i < length; ++i) {
        result += hex[bytes[i] >> 4];
        result += hex[bytes[i] & 15];
    }
    return result;
}

std::string_view serialized(json_object *object) {
    const char *json =
        json_object_to_json_string_ext(object, JSON_C_TO_STRING_PLAIN);
    if (!json)
        throw std::bad_alloc();
    return json;
}

[[noreturn]] void invalid(const char *reason) {
    throw std::invalid_argument(std::string("actions-config: ") + reason);
}

JsonDocument readJson(const std::string &path) {
    constexpr std::size_t limit = 64 * 1024;
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
        invalid("expected a regular file.");
    std::ifstream file(path, std::ios::binary);
    std::string bytes(limit + 1, '\0');
    file.read(bytes.data(), bytes.size());
    if (!file.eof() || file.bad() || file.gcount() <= 0)
        invalid("expected a readable file of 1..65536 bytes.");
    bytes.resize(file.gcount());
    auto root = actions::detail::parseActionJson(bytes, 16);
    if (!root)
        invalid("invalid JSON.");
    return root;
}

void requireObject(json_object *value,
                   std::initializer_list<std::string_view> fields) {
    if (!json_object_is_type(value, json_type_object))
        invalid("expected an object.");
    json_object_object_foreach(value, name, member) {
        if (!member ||
            std::find(fields.begin(), fields.end(), name) == fields.end())
            invalid("unknown or null field.");
    }
}

std::string text(json_object *value) {
    if (!json_object_is_type(value, json_type_string))
        invalid("expected a string.");
    std::string result(
        json_object_get_string(value),
        static_cast<std::size_t>(json_object_get_string_len(value)));
    if (!actions::detail::isText(result))
        invalid("empty or invalid string.");
    return result;
}

template <class F> void forEach(json_object *array, F process) {
    if (!json_object_is_type(array, json_type_array))
        invalid("expected an array.");
    for (std::size_t i = 0; i < json_object_array_length(array); ++i)
        process(json_object_array_get_idx(array, i));
}

actions::ActionDescriptor descriptor(json_object *item) {
    actions::ActionDescriptor result;
    result.id = text(json_object_object_get(item, "id"));
    forEach(json_object_object_get(item, "phrases"),
            [&](auto *phrase) { result.examples.push_back(text(phrase)); });
    if (result.examples.empty())
        invalid("expected at least one phrase.");
    result.description = result.examples.front();
    return result;
}

actions::MqttActionConfig mqttConfig(json_object *object) {
    requireObject(object,
                  {"host", "port", "ca_file", "weather_topic", "music_topic"});
    actions::MqttActionConfig result;
    auto &broker = result.broker;
    broker.host = text(json_object_object_get(object, "host"));
    if (auto *port = json_object_object_get(object, "port")) {
        if (!json_object_is_type(port, json_type_int))
            invalid("expected integer port.");
        broker.port = json_object_get_int(port);
    }
    if (auto *ca = json_object_object_get(object, "ca_file"))
        broker.tls.emplace().caFile = text(ca);
    if (const auto *user = std::getenv("SMART_HOME_ACTIONS_MQTT_USERNAME"))
        broker.username = user;
    if (const auto *secret = std::getenv("SMART_HOME_ACTIONS_MQTT_PASSWORD"))
        broker.password = secret;
    if (auto *topic = json_object_object_get(object, "weather_topic"))
        result.weather_topic = text(topic);
    if (auto *topic = json_object_object_get(object, "music_topic"))
        result.music_topic = text(topic);
    return result;
}

std::vector<nlu::NluAction> scenario(json_object *steps,
                                     const actions::ActionCatalog &services) {
    if (!json_object_is_type(steps, json_type_array) ||
        json_object_array_length(steps) > 16)
        invalid("expected 1..16 scenario steps.");
    auto plan = nlu::decodeActionPlan(serialized(steps));
    for (const auto &step : plan) {
        if (const auto *service = std::get_if<nlu::ServiceAction>(&step)) {
            // Only concrete handlers, never another scenario.
            if (!services.accepts(*service))
                invalid("invalid service call in scenario.");
        } else if (!std::holds_alternative<nlu::DeviceOperationAction>(step) &&
                   !std::holds_alternative<nlu::GroupOperationAction>(step) &&
                   !std::holds_alternative<nlu::ReadStatusAction>(step)) {
            invalid("unsupported scenario step.");
        }
    }
    return plan;
}
} // namespace

ActionSettings loadActions(const std::optional<std::string> &path,
                           nlu::NluConfig &config) {
    ActionSettings settings;
    auto &registry = settings.registry;
    actions::registerBuiltinActions(registry);
    if (!path) {
        config.service_actions = registry.catalog();
        config.service_command_revisions.clear();
        return settings;
    }
    const auto root = readJson(*path);
    requireObject(root.get(), {"mqtt", "replies", "scenarios"});
    std::map<std::string, std::string> revisions;
    if (auto *mqtt = json_object_object_get(root.get(), "mqtt")) {
        actions::registerMqttActions(registry, mqttConfig(mqtt));
        const auto revision = fingerprint(serialized(mqtt));
        for (const auto *id : {"music.play", "music.stop", "weather.current"})
            if (registry.catalog().find(id))
                revisions.emplace(id, revision);
    }
    if (auto *replies = json_object_object_get(root.get(), "replies"))
        forEach(replies, [&](auto *item) {
            requireObject(item, {"id", "phrases", "reply"});
            auto reply = text(json_object_object_get(item, "reply"));
            auto definition = descriptor(item);
            revisions.emplace(definition.id, fingerprint("reply:" + reply));
            registry.add(
                std::move(definition),
                [reply = std::move(reply)](const actions::ServiceAction &,
                                           const actions::ActionContext &) {
                    return actions::ActionResult{
                        actions::ActionResult::Status::Success, reply};
                });
        });
    auto descriptions = registry.catalog();
    if (auto *scenarios = json_object_object_get(root.get(), "scenarios"))
        forEach(scenarios, [&](auto *item) {
            requireObject(item, {"id", "phrases", "actions"});
            auto definition = descriptor(item);
            descriptions.add(definition);
            auto *steps = json_object_object_get(item, "actions");
            auto plan = scenario(steps, registry.catalog());
            auto revision = "scenario:" + std::string(serialized(steps));
            for (const auto &step : plan)
                if (const auto *call = std::get_if<nlu::ServiceAction>(&step))
                    if (const auto version = revisions.find(call->id);
                        version != revisions.end())
                        revision += version->second;
            revisions.emplace(definition.id, fingerprint(revision));
            settings.scenarios.emplace(definition.id, std::move(plan));
        });
    config.service_actions = std::move(descriptions);
    config.service_command_revisions = std::move(revisions);
    return settings;
}
} // namespace smart_home::runtime
