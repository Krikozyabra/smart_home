#include "ActionJson.h"
#include "ActionText.h"
#include "Testing.h"
#include "mqtt/MosquittoClient.h"

#include <json-c/json.h>
#include <mosquitto.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace smart_home::actions {
namespace {

using namespace std::chrono_literals;
using Status = ActionResult::Status;
using MqttState = mqtt::MqttConnectionState;
using MqttStatus = mqtt::MqttOperationStatus;
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;

constexpr std::size_t maxWeatherPayload = 16 * 1024;
constexpr std::size_t maxWeatherDescription = 256;
constexpr auto pollInterval = 25ms;

ActionResult failed() { return {Status::Failed, std::nullopt}; }

void validateTopic(const std::string &topic) {
    if (!topic.empty() &&
        (topic.size() > 65535 ||
         topic.find_first_of("+#") != std::string::npos ||
         topic.find('\0') != std::string::npos ||
         mosquitto_validate_utf8(
             topic.data(), static_cast<int>(topic.size())) != MOSQ_ERR_SUCCESS))
        throw std::invalid_argument("Invalid service MQTT topic.");
}

std::chrono::milliseconds remaining(const ActionContext &context) {
    const auto now = std::chrono::steady_clock::now();
    if (context.cancelled.load(std::memory_order_relaxed) ||
        now >= context.deadline)
        return 0ms;
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        context.deadline - now);
}

mqtt::MqttConnectionId connect(mqtt::IMqttClient &client,
                               mqtt::MqttConfig config,
                               const ActionContext &context) {
    config.cleanSession = true;
    config.clientId.clear();
    config.connectTimeout = std::min(config.connectTimeout, remaining(context));
    if (config.connectTimeout <= 0ms)
        return 0;
    client.connect(config);
    const auto snapshot = client.connectionSnapshot();
    return snapshot.state == MqttState::Connected && !context.expired()
               ? snapshot.connectionId
               : 0;
}

bool sameConnection(const mqtt::IMqttClient &client,
                    mqtt::MqttConnectionId connection) {
    const auto snapshot = client.connectionSnapshot();
    return snapshot.state == MqttState::Connected &&
           snapshot.connectionId == connection;
}

mqtt::MqttOperationResult awaitOperation(mqtt::IMqttClient &client,
                                         mqtt::MqttConnectionId connection,
                                         mqtt::MqttDeliveryToken token,
                                         const ActionContext &context) {
    while (sameConnection(client, connection)) {
        const auto wait = std::min(pollInterval, remaining(context));
        if (wait <= 0ms)
            break;
        const auto result = client.waitForOperation(token, wait);
        if (context.expired())
            break;
        if (result.status != MqttStatus::Pending)
            return result;
    }
    return {};
}

ActionResult weatherReply(const std::vector<std::uint8_t> &payload) {
    if (payload.empty() || payload.size() > maxWeatherPayload)
        return failed();
    const std::string_view input(reinterpret_cast<const char *>(payload.data()),
                                 payload.size());
    const auto root = detail::parseActionJson(input);
    if (!json_object_is_type(root.get(), json_type_object))
        return failed();

    json_object *temperature = nullptr;
    if (!json_object_object_get_ex(root.get(), "temperature", &temperature) ||
        (!json_object_is_type(temperature, json_type_double) &&
         !json_object_is_type(temperature, json_type_int)))
        return failed();
    const double degrees = json_object_get_double(temperature);
    if (!std::isfinite(degrees))
        return failed();

    std::array<char, 768> number{};
    const auto formatted =
        std::to_chars(number.data(), number.data() + number.size(), degrees,
                      std::chars_format::fixed);
    if (formatted.ec != std::errc{})
        return failed();
    std::string reply =
        "Температура " + std::string(number.data(), formatted.ptr) + " °C.";
    json_object *description = nullptr;
    if (json_object_object_get_ex(root.get(), "description", &description)) {
        if (!json_object_is_type(description, json_type_string))
            return failed();
        const std::string_view text(json_object_get_string(description),
                                    json_object_get_string_len(description));
        if (text.size() > maxWeatherDescription || !detail::isText(text))
            return failed();
        reply += ' ';
        reply += text;
    }
    return {Status::Success, std::move(reply)};
}

ActionResult weather(const MqttActionConfig &config,
                     const detail::MqttClientFactory &makeClient,
                     const ActionContext &context) {
    try {
        auto broker = config.broker;
        broker.maxPayloadBytes =
            std::min(broker.maxPayloadBytes, maxWeatherPayload);
        broker.receiveQueueCapacity =
            std::min<std::size_t>(broker.receiveQueueCapacity, 16);
        broker.receiveQueueBytes = std::min(
            broker.receiveQueueBytes,
            broker.receiveQueueCapacity *
                (config.weather_topic.size() + broker.maxPayloadBytes));
        broker.maxSubscriptions = 1;
        auto client = makeClient();
        if (!client)
            return failed();
        const auto connection = connect(*client, std::move(broker), context);
        if (!connection || context.expired())
            return failed();
        const auto token = client->subscribeInConnection(
            connection, config.weather_topic, mqtt::MqttQoS::AtLeastOnce);
        const auto ack = awaitOperation(*client, connection, token, context);
        if (ack.status != MqttStatus::Completed || ack.grantedQoS < 0 ||
            ack.grantedQoS > 1)
            return failed();

        while (sameConnection(*client, connection)) {
            const auto wait = std::min(pollInterval, remaining(context));
            if (wait <= 0ms)
                break;
            mqtt::MqttMessage message;
            if (client->readFor(wait, message) && !context.expired() &&
                message.topic == config.weather_topic &&
                message.connectionId == connection)
                return weatherReply(message.payload);
        }
    } catch (const mqtt::MqttException &) {
        return failed();
    }
    return failed();
}

void addJsonString(json_object *object, const char *key,
                   std::string_view text) {
    Json value(
        json_object_new_string_len(text.data(), static_cast<int>(text.size())),
        json_object_put);
    if (!value || json_object_object_add(object, key, value.get()) != 0)
        throw std::bad_alloc();
    value.release();
}

ActionResult music(const MqttActionConfig &config,
                   const detail::MqttClientFactory &makeClient,
                   std::string_view command, const ServiceAction &action,
                   const ActionContext &context) {
    const auto payloadLimit = std::min(config.broker.maxPayloadBytes,
                                       config.broker.maxPendingPublishBytes);
    const Json root(json_object_new_object(), json_object_put);
    if (!root)
        throw std::bad_alloc();
    addJsonString(root.get(), "command", command);
    if (const auto query = action.arguments.find("query");
        query != action.arguments.end()) {
        const auto &text = std::get<std::string>(query->second);
        if (text.size() > payloadLimit)
            return failed();
        addJsonString(root.get(), "query", text);
    }
    std::size_t size = 0;
    const char *json = json_object_to_json_string_length(
        root.get(), JSON_C_TO_STRING_PLAIN, &size);
    if (!json || size > payloadLimit || context.expired())
        return failed();
    const std::vector<std::uint8_t> payload(json, json + size);

    try {
        auto client = makeClient();
        if (!client)
            return failed();
        const auto connection = connect(*client, config.broker, context);
        if (!connection || context.expired())
            return failed();
        const auto token =
            client->publishInConnection(connection, config.music_topic, payload,
                                        mqtt::MqttQoS::AtLeastOnce, false);
        if (awaitOperation(*client, connection, token, context).status ==
            MqttStatus::Completed)
            return {Status::Accepted, std::nullopt};
    } catch (const mqtt::MqttException &) {
        return failed();
    }
    return failed();
}

} // namespace

void validateConfig(const MqttActionConfig &config) {
    if (config.weather_topic == config.music_topic)
        throw std::invalid_argument(
            "Service MQTT requires at least one topic and distinct topics.");
    validateTopic(config.weather_topic);
    validateTopic(config.music_topic);
    auto broker = config.broker;
    broker.cleanSession = true;
    broker.clientId.clear();
    broker.validate();
}

void detail::registerMqttActions(ActionRegistry &registry,
                                 const MqttActionConfig &config,
                                 const MqttClientFactory &makeClient) {
    validateConfig(config);
    if (!makeClient)
        throw std::invalid_argument("Service MQTT client factory is required.");

    if ((!config.weather_topic.empty() &&
         registry.catalog().find("weather.current")) ||
        (!config.music_topic.empty() &&
         (registry.catalog().find("music.play") ||
          registry.catalog().find("music.stop"))))
        throw std::invalid_argument(
            "Service MQTT action ID is already registered.");

    if (!config.weather_topic.empty())
        registry.add({"weather.current",
                      "Сообщить текущую погоду",
                      {"Какая сейчас погода", "Какая погода"},
                      {}},
                     [config, makeClient](const ServiceAction &,
                                          const ActionContext &context) {
                         return weather(config, makeClient, context);
                     });
    if (!config.music_topic.empty()) {
        registry.add({"music.play",
                      "Включить музыку, при необходимости указав название или "
                      "жанр в query",
                      {"Включи музыку", "Поставь музыку"},
                      {{"query", ArgumentType::String, false}}},
                     [config, makeClient](const ServiceAction &action,
                                          const ActionContext &context) {
                         return music(config, makeClient, "play", action,
                                      context);
                     });
        registry.add({"music.stop",
                      "Остановить воспроизведение музыки",
                      {"Выключи музыку", "Останови музыку"},
                      {}},
                     [config, makeClient](const ServiceAction &action,
                                          const ActionContext &context) {
                         return music(config, makeClient, "stop", action,
                                      context);
                     });
    }
}

void registerMqttActions(ActionRegistry &registry,
                         const MqttActionConfig &config) {
    detail::registerMqttActions(registry, config, [] {
        return std::make_unique<mqtt::MosquittoClient>();
    });
}

} // namespace smart_home::actions
