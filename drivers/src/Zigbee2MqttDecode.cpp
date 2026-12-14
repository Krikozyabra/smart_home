#include "Zigbee2MqttDecode.h"

#include "Zigbee2MqttJson.h"
#include "devices/PropertyTags.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string_view>

namespace smart_home::zigbee2mqtt {
namespace {

constexpr int zigbee_brightness_max = 254;

std::optional<int> integer(json_object *value, int maximum) {
    if (!json_object_is_type(value, json_type_int))
        return std::nullopt;
    const auto parsed = json_object_get_int64(value);
    if (parsed < 0 || parsed > maximum)
        return std::nullopt;
    return static_cast<int>(parsed);
}

template <typename Scale>
bool acceptsScale(double value, const Scale &scale, double default_min = 0) {
    if ((scale.value_min && value < *scale.value_min) ||
        (scale.value_max && value > *scale.value_max))
        return false;
    if (!scale.value_step)
        return true;

    const auto step = *scale.value_step;
    const auto origin = scale.value_min.value_or(default_min);
    const auto offset = value - origin;
    // Учитываем погрешность представления десятичных чисел и вычитания.
    // Допуск остаётся меньше расстояния до соседнего шага.
    const auto rounding =
        8 * std::numeric_limits<double>::epsilon() *
        std::max({std::abs(value), std::abs(origin), std::abs(offset)});
    return step > 0 && std::abs(std::remainder(offset, step)) <=
                           std::min(rounding, step / 4);
}

std::optional<double> measurement(json_object *value,
                                  const Zigbee2MqttBinding *binding,
                                  double default_min = 0) {
    const auto parsed = number(value);
    if (parsed && binding && !acceptsScale(*parsed, *binding, default_min))
        return std::nullopt;
    return parsed;
}

std::uint8_t channel(double value) {
    return static_cast<std::uint8_t>(
        std::lround(255 * std::clamp(value, 0.0, 1.0)));
}

Color fromChromaticity(double x, double y) {
    const double z = 1.0 - x - y;
    // CIE XYZ → линейный sRGB. Нормализация сохраняет цветность при полной
    // яркости.
    const auto red = 3.2406 * x - 1.5372 * y - 0.4986 * z;
    const auto green = -0.9689 * x + 1.8758 * y + 0.0415 * z;
    const auto blue = 0.0557 * x - 0.2040 * y + 1.0570 * z;
    const auto scale = std::max({red, green, blue});
    const auto srgb = [scale](double linear) {
        const auto level = std::max(linear / scale, 0.0);
        return channel(level <= 0.0031308
                           ? 12.92 * level
                           : 1.055 * std::pow(level, 1.0 / 2.4) - 0.055);
    };
    return {srgb(red), srgb(green), srgb(blue)};
}

Color fromHueSaturation(double hue, double saturation) {
    const auto sector = std::fmod(hue, 360.0) / 60.0;
    const auto chroma = saturation / 100.0;
    const auto secondary =
        chroma * (1.0 - std::abs(std::fmod(sector, 2.0) - 1.0));
    const auto floor = 1.0 - chroma;
    const std::array<std::array<double, 3>, 6> components{
        {{chroma, secondary, 0.0},
         {secondary, chroma, 0.0},
         {0.0, chroma, secondary},
         {0.0, secondary, chroma},
         {secondary, 0.0, chroma},
         {chroma, 0.0, secondary}}};
    const auto &rgb = components[static_cast<std::size_t>(sector)];
    return {channel(rgb[0] + floor), channel(rgb[1] + floor),
            channel(rgb[2] + floor)};
}

std::optional<Color> decodeRgb(json_object *value) {
    const auto r = integer(field(value, "r"), 255);
    const auto g = integer(field(value, "g"), 255);
    const auto b = integer(field(value, "b"), 255);
    if (r && g && b)
        return Color{static_cast<std::uint8_t>(*r),
                     static_cast<std::uint8_t>(*g),
                     static_cast<std::uint8_t>(*b)};
    return std::nullopt;
}

std::optional<double> colorComponent(json_object *value,
                                     const Zigbee2MqttColorMode *mode,
                                     const char *component) {
    if (!mode)
        return number(field(value, component));

    const auto key = mode->properties.find(component);
    if (key == mode->properties.end())
        return std::nullopt;
    const auto parsed = number(field(value, key->second.c_str()));
    const auto scale = mode->scales.find(component);
    if (parsed && scale != mode->scales.end() &&
        !acceptsScale(*parsed, scale->second))
        return std::nullopt;
    return parsed;
}

enum class ColorMode { Xy, Hs };

std::optional<Color> decodeColorMode(json_object *value, ColorMode mode,
                                     const Zigbee2MqttBinding *binding) {
    const bool xy = mode == ColorMode::Xy;
    const Zigbee2MqttColorMode *descriptor = nullptr;
    if (binding) {
        const auto found =
            binding->color_modes.find(xy ? "color_xy" : "color_hs");
        if (found == binding->color_modes.end())
            return std::nullopt;
        descriptor = &found->second;
    }

    if (xy) {
        const auto x = colorComponent(value, descriptor, "x");
        const auto y = colorComponent(value, descriptor, "y");
        if (x && y && *x >= 0 && *y > 0 && *x + *y <= 1)
            return fromChromaticity(*x, *y);
    } else {
        const auto hue = colorComponent(value, descriptor, "hue");
        const auto saturation = colorComponent(value, descriptor, "saturation");
        if (hue && saturation && *hue >= 0 && *hue <= 360 && *saturation >= 0 &&
            *saturation <= 100)
            return fromHueSaturation(*hue, *saturation);
    }
    return std::nullopt;
}

std::optional<Color> decodeColor(json_object *value, std::string_view mode,
                                 const Zigbee2MqttBinding *binding) {
    if (!json_object_is_type(value, json_type_object))
        return std::nullopt;

    if (binding && (mode == "xy" || mode == "hs")) {
        const auto selected = mode == "xy" ? ColorMode::Xy : ColorMode::Hs;
        if (const auto color = decodeColorMode(value, selected, binding))
            return color;
        return decodeRgb(value);
    }

    if (const auto rgb = decodeRgb(value))
        return rgb;
    if (mode != "hs") {
        if (const auto xy = decodeColorMode(value, ColorMode::Xy, binding))
            return xy;
    }
    if (mode != "xy")
        return decodeColorMode(value, ColorMode::Hs, binding);
    return std::nullopt;
}

json_object *reportedField(const std::string &id, json_object *root,
                           const Zigbee2MqttBinding *binding) {
    if (binding) {
        if (binding->path.empty())
            return nullptr;
        for (const auto &key : binding->path) {
            if (!json_object_is_type(root, json_type_object))
                return nullptr;
            root = field(root, key.c_str());
            if (!root)
                return nullptr;
        }
        return root;
    }

    if (id == "on_off")
        return field(root, "state");
    if (id == "presence")
        return field(root, "occupancy");
    return field(root, id.c_str());
}

} // namespace

std::optional<Value> decode(const std::string &id, json_object *root,
                            const Zigbee2MqttBinding *binding) {
    auto *value = reportedField(id, root, binding);
    if (id == "on_off") {
        const auto state = text(value);
        if (state == "ON" || state == "OFF")
            return state == "ON";
    } else if (id == "brightness") {
        if (const auto level = integer(value, zigbee_brightness_max + 1)) {
            const auto wire_level = std::min(*level, zigbee_brightness_max);
            if (!binding || acceptsScale(wire_level, *binding))
                return (wire_level * 100 + zigbee_brightness_max / 2) /
                       zigbee_brightness_max;
        }
    } else if (id == "color") {
        return decodeColor(value, text(field(root, "color_mode")), binding);
    } else if (id == "presence" || id == "contact") {
        if (json_object_is_type(value, json_type_boolean)) {
            const bool active = json_object_get_boolean(value) != 0;
            return id == "contact" ? !active : active;
        }
    } else if (id == "battery") {
        if (const auto level = measurement(value, binding);
            level && *level >= 0 && *level <= 100)
            return static_cast<int>(std::lround(*level));
    } else {
        const auto default_min =
            id == "temperature" ? props::climate::Temperature.min_value : 0.0;
        if (const auto measure = measurement(value, binding, default_min))
            return *measure;
    }
    return std::nullopt;
}

} // namespace smart_home::zigbee2mqtt
