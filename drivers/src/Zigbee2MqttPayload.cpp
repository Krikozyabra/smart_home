#include "Zigbee2MqttPayload.h"

#include "Zigbee2MqttJson.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <new>
#include <stdexcept>
#include <utility>

namespace smart_home::zigbee2mqtt {
namespace {

JsonDocument checkedJson(json_object *object) {
    if (!object)
        throw std::bad_alloc();
    return JsonDocument(object);
}

void addField(const JsonDocument &object, const std::string &key,
              JsonDocument value) {
    if (key.empty() || key.find('\0') != std::string::npos)
        throw std::logic_error("Invalid Zigbee2MQTT JSON property key");
    if (json_object_object_add(object.get(), key.c_str(), value.get()) != 0)
        throw std::bad_alloc();
    value.release();
}

JsonDocument wrapField(const std::string &key, JsonDocument value) {
    auto object = checkedJson(json_object_new_object());
    addField(object, key, std::move(value));
    return object;
}

std::string serialize(const JsonDocument &object) {
    const auto *text = json_object_to_json_string_ext(
        object.get(), JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE);
    if (!text)
        throw std::bad_alloc();
    return text;
}

std::string serializeAtPath(const Zigbee2MqttBinding &binding,
                            JsonDocument value) {
    if (binding.path.empty())
        throw std::logic_error("Missing Zigbee2MQTT JSON property path");
    for (auto key = binding.path.rbegin(); key != binding.path.rend(); ++key)
        value = wrapField(*key, std::move(value));
    return serialize(value);
}

JsonDocument rgb(const Color &color) {
    auto object = checkedJson(json_object_new_object());
    addField(object, "r", checkedJson(json_object_new_int(color.red)));
    addField(object, "g", checkedJson(json_object_new_int(color.green)));
    addField(object, "b", checkedJson(json_object_new_int(color.blue)));
    return object;
}

JsonDocument emptyRequest() { return checkedJson(json_object_new_string("")); }

JsonDocument requestColorMode(const Zigbee2MqttBinding &binding,
                              const char *mode, const char *first,
                              const char *second) {
    const auto selected = binding.color_modes.find(mode);
    if (selected == binding.color_modes.end() || !selected->second.requestable)
        return {};
    const auto &properties = selected->second.properties;
    const auto first_key = properties.find(first);
    const auto second_key = properties.find(second);
    if (first_key == properties.end() || second_key == properties.end() ||
        first_key->second == second_key->second)
        return {};

    auto object = checkedJson(json_object_new_object());
    addField(object, first_key->second, emptyRequest());
    addField(object, second_key->second, emptyRequest());
    return object;
}

} // namespace

std::string setPayload(const std::string &capability_id, const Value &value,
                       const Zigbee2MqttBinding *binding) {
    constexpr int max_brightness = 254;
    const char *manual_key;
    JsonDocument property;
    if (capability_id == "on_off") {
        manual_key = "state";
        property = checkedJson(
            json_object_new_string(std::get<bool>(value) ? "ON" : "OFF"));
    } else if (capability_id == "brightness") {
        manual_key = "brightness";
        const auto level = (std::get<int>(value) * max_brightness + 50) / 100;
        property = checkedJson(json_object_new_int(level));
    } else if (capability_id == "color") {
        manual_key = "color";
        property = rgb(std::get<Color>(value));
    } else {
        throw std::logic_error("No Zigbee2MQTT encoding for capability: " +
                               capability_id);
    }

    if (binding)
        return serializeAtPath(*binding, std::move(property));
    return serialize(wrapField(manual_key, std::move(property)));
}

std::string getPayload(const Zigbee2MqttBinding &binding) {
    if (binding.color_modes.empty())
        return serializeAtPath(binding, emptyRequest());

    auto requested = requestColorMode(binding, "color_xy", "x", "y");
    if (!requested)
        requested = requestColorMode(binding, "color_hs", "hue", "saturation");
    if (!requested)
        throw std::logic_error("Missing Zigbee2MQTT color mode for GET");
    return serializeAtPath(binding, std::move(requested));
}

} // namespace smart_home::zigbee2mqtt
