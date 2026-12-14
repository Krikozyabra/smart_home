#include "Zigbee2MqttExposes.h"

#include "Zigbee2MqttJson.h"
#include "drivers/CapabilityCatalog.h"

#include <string_view>
#include <utility>

namespace smart_home::zigbee2mqtt {
namespace {

constexpr int state_bit = 1;
constexpr int set_bit = 2;
constexpr int get_bit = 4;
constexpr int all_bits = state_bit | set_bit | get_bit;

bool validKey(std::string_view key) {
    return !key.empty() && key.find('\0') == key.npos;
}

bool readEndpoint(json_object *feature, std::string_view &endpoint) {
    json_object *value = nullptr;
    if (!json_object_object_get_ex(feature, "endpoint", &value))
        return true;
    endpoint = text(value);
    return validKey(endpoint);
}

// У контейнера может не быть собственной маски. Лист обязан её объявить.
int accessMask(json_object *feature, bool container = false) {
    json_object *value = nullptr;
    if (!json_object_object_get_ex(feature, "access", &value))
        return container ? all_bits : 0;
    if (!json_object_is_type(value, json_type_int))
        return 0;
    const auto mask = json_object_get_int64(value);
    return mask >= 0 && mask <= all_bits ? static_cast<int>(mask) : 0;
}

bool readLimit(json_object *feature, const char *key,
               std::optional<double> &target) {
    json_object *value = nullptr;
    if (!json_object_object_get_ex(feature, key, &value))
        return true;
    target = number(value);
    return target.has_value();
}

template <typename Scale>
bool readScale(json_object *feature, Scale &binding, std::string_view unit,
               double low, double high) {
    json_object *declared = nullptr;
    if (json_object_object_get_ex(feature, "unit", &declared) &&
        (!json_object_is_type(declared, json_type_string) ||
         text(declared) != unit))
        return false;
    if (!readLimit(feature, "value_min", binding.value_min) ||
        !readLimit(feature, "value_max", binding.value_max) ||
        !readLimit(feature, "value_step", binding.value_step))
        return false;
    const auto min = binding.value_min.value_or(low);
    const auto max = binding.value_max.value_or(high);
    return low <= min && min <= max && max <= high &&
           (!binding.value_step ||
            (*binding.value_step > 0 && *binding.value_step <= max - min));
}

bool readNumeric(json_object *feature, std::string_view name,
                 Zigbee2MqttBinding &binding) {
    if (name == "brightness") {
        // Кодек 0–100 % требует полного целочисленного диапазона моста.
        return readScale(feature, binding, "", 0, 254) &&
               binding.value_min.value_or(0) == 0 &&
               binding.value_max.value_or(254) == 254 &&
               binding.value_step.value_or(1) == 1;
    }
    const auto check = [&](const auto &tag) {
        return readScale(feature, binding, tag.unit, tag.min_value,
                         tag.max_value);
    };
    if (name == "temperature")
        return check(CapabilityCatalog::temperature().property);
    if (name == "humidity")
        return check(CapabilityCatalog::humidity().property);
    if (name == "battery")
        return check(CapabilityCatalog::battery().property);
    if (name == "power")
        return check(CapabilityCatalog::power().property);
    return false;
}

std::string_view binaryId(json_object *feature, std::string_view name,
                          bool is_switch_or_light) {
    auto *on = field(feature, "value_on");
    auto *off = field(feature, "value_off");
    if (is_switch_or_light && name == "state" && text(on) == "ON" &&
        text(off) == "OFF")
        return "on_off";
    if (!json_object_is_type(on, json_type_boolean) ||
        !json_object_is_type(off, json_type_boolean))
        return {};
    if (name == "occupancy" && json_object_get_boolean(on) &&
        !json_object_get_boolean(off))
        return "presence";
    if (name == "contact" && !json_object_get_boolean(on) &&
        json_object_get_boolean(off))
        return "contact";
    return {};
}

bool readColorScale(json_object *feature, std::string_view component,
                    Zigbee2MqttNumericScale &scale) {
    if (component == "hue")
        return readScale(feature, scale, "°", 0, 360);
    if (component == "saturation")
        return readScale(feature, scale, "%", 0, 100);
    return readScale(feature, scale, "", 0, 1);
}

bool readColor(json_object *features, std::string_view name,
               std::string_view endpoint, int &mask,
               Zigbee2MqttBinding &binding) {
    const bool xy = name == "color_xy";
    const auto first = xy ? "x" : "hue";
    const auto second = xy ? "y" : "saturation";
    Zigbee2MqttColorMode mode;
    for (std::size_t i = 0; i < json_object_array_length(features); ++i) {
        auto *part = json_object_array_get_idx(features, i);
        if (!json_object_is_type(part, json_type_object))
            continue;
        const auto component = text(field(part, "name"));
        if (component != first && component != second)
            continue;
        const auto property = text(field(part, "property"));
        auto channel = endpoint;
        Zigbee2MqttNumericScale scale;
        if (text(field(part, "type")) != "numeric" ||
            !readEndpoint(part, channel) || channel != endpoint ||
            !validKey(property) || !readColorScale(part, component, scale) ||
            !mode.properties.emplace(component, property).second)
            return false;
        mode.scales.emplace(component, scale);
        mask &= accessMask(part);
    }
    if (!(mask & state_bit) || mode.properties.size() != 2 ||
        mode.properties.at(first) == mode.properties.at(second))
        return false;
    mode.writable = mask & set_bit;
    mode.requestable = mask & get_bit;
    binding.color_modes.emplace(name, std::move(mode));
    return true;
}

bool merge(Zigbee2MqttBinding &current, Zigbee2MqttBinding incoming) {
    if (current.path != incoming.path ||
        current.value_min != incoming.value_min ||
        current.value_max != incoming.value_max ||
        current.value_step != incoming.value_step)
        return false;
    if (incoming.color_modes.empty())
        return current.writable == incoming.writable &&
               current.requestable == incoming.requestable;

    // Каждая операция должна быть доступна хотя бы в одном полном режиме.
    auto &[name, mode] = *incoming.color_modes.begin();
    auto [it, inserted] =
        current.color_modes.try_emplace(name, std::move(mode));
    if (!inserted && (it->second.properties != mode.properties ||
                      it->second.scales != mode.scales ||
                      it->second.writable != mode.writable ||
                      it->second.requestable != mode.requestable))
        return false;
    current.writable |= incoming.writable;
    current.requestable |= incoming.requestable;
    return true;
}

class ExposesReader {
  public:
    Channels read(json_object *exposes) {
        visit(exposes, {}, all_bits, false);
        // Пустой путь помечает конфликт. До конца обхода повторные описания
        // не могут вернуть спорную возможность в каталог.
        Channels channels;
        for (auto &[key, binding] : bindings_) {
            if (binding.path.empty())
                continue;
            const auto &[endpoint, id] = key;
            channels[std::string(endpoint)].emplace(id, std::move(binding));
        }
        return channels;
    }

  private:
    void visit(json_object *features, std::string_view endpoint, int mask,
               bool is_switch_or_light) {
        for (std::size_t i = 0; i < json_object_array_length(features); ++i) {
            auto *feature = json_object_array_get_idx(features, i);
            if (!json_object_is_type(feature, json_type_object))
                continue;
            auto channel = endpoint;
            if (!readEndpoint(feature, channel))
                continue;
            const auto type = text(field(feature, "type"));
            const bool group = type == "light" || type == "switch";
            const bool composite = type == "composite";
            const auto access = mask & accessMask(feature, group || composite);
            if (!(access & state_bit))
                continue;
            auto *children = field(feature, "features");
            if ((group || composite) &&
                !json_object_is_type(children, json_type_array))
                continue;
            if (group) {
                visit(children, channel, access, true);
                continue;
            }
            const auto property = text(field(feature, "property"));
            const auto name = text(field(feature, "name"));
            if (!validKey(property) || name == "action")
                continue;
            path_.emplace_back(property);
            if (composite && name != "color_xy" && name != "color_hs")
                visit(children, channel, access, is_switch_or_light);
            else
                add(feature, type, name, channel, access, is_switch_or_light);
            path_.pop_back();
        }
    }

    void add(json_object *feature, std::string_view type, std::string_view name,
             std::string_view endpoint, int mask, bool is_switch_or_light) {
        Zigbee2MqttBinding binding;
        std::string_view id;
        if (type == "binary")
            id = binaryId(feature, name, is_switch_or_light);
        else if (type == "numeric" && readNumeric(feature, name, binding))
            id = name;
        else if (type == "composite" &&
                 readColor(field(feature, "features"), name, endpoint, mask,
                           binding))
            id = "color";
        if (id.empty())
            return;
        const auto *definition = CapabilityCatalog::find(id);
        if (!definition)
            return;
        // В одной теме один и тот же путь нельзя однозначно отнести к
        // разным каналам или возможностям, даже если их имена различаются.
        const Key key{endpoint, id};
        const auto [owner, first] = owners_.try_emplace(path_, key);
        if (!first && owner->second != key) {
            bindings_[owner->second] = {};
            bindings_[key] = {};
            return;
        }
        binding.path.assign(path_.begin(), path_.end());
        binding.writable = (mask & set_bit) && definition->writable();
        binding.requestable = mask & get_bit;
        auto [it, inserted] = bindings_.try_emplace(key, std::move(binding));
        if (!inserted && !merge(it->second, std::move(binding)))
            it->second = {};
    }

    // Временные ключи заимствованы у дерева JSON до завершения read().
    using Key = std::pair<std::string_view, std::string_view>;
    using Path = std::vector<std::string_view>;
    Path path_;
    std::map<Path, Key> owners_;
    std::map<Key, Zigbee2MqttBinding> bindings_;
};

} // namespace

Channels extractChannels(json_object *exposes) {
    return ExposesReader{}.read(exposes);
}

} // namespace smart_home::zigbee2mqtt
