#include "Zigbee2MqttJson.h"
#include "Zigbee2MqttUtf8.h"

#include <cmath>
#include <limits>
#include <new>

namespace smart_home::zigbee2mqtt {
namespace {

constexpr auto max_tokener_bytes =
    static_cast<std::size_t>(std::numeric_limits<int>::max());

bool isSpace(char byte) noexcept {
    return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n';
}

bool isDigit(char byte) noexcept { return byte >= '0' && byte <= '9'; }

bool consumeDigits(std::string_view input, std::size_t &position) noexcept {
    const auto start = position;
    while (position < input.size() && isDigit(input[position]))
        ++position;
    return position != start;
}

bool consumeNumber(std::string_view input, std::size_t &position) noexcept {
    if (input[position] == '-')
        ++position;
    if (position == input.size() || !isDigit(input[position]))
        return false;
    if (input[position] == '0') {
        ++position;
        if (position < input.size() && isDigit(input[position]))
            return false;
    } else {
        consumeDigits(input, position);
    }
    if (position < input.size() && input[position] == '.') {
        ++position;
        if (!consumeDigits(input, position))
            return false;
    }
    if (position < input.size() &&
        (input[position] == 'e' || input[position] == 'E')) {
        ++position;
        if (position < input.size() &&
            (input[position] == '+' || input[position] == '-'))
            ++position;
        return consumeDigits(input, position);
    }
    return true;
}

bool consumeString(std::string_view input, std::size_t &position) noexcept {
    bool escaped_nul = false;
    ++position;
    while (position < input.size()) {
        const char byte = input[position++];
        if (static_cast<unsigned char>(byte) < 0x20)
            return false;
        if (byte == '"') {
            if (!escaped_nul)
                return true;
            while (position < input.size() && isSpace(input[position]))
                ++position;
            // json-c stores keys as C strings. Reject a key that could
            // accidentally alias another field after decoding.
            return position == input.size() || input[position] != ':';
        }
        if (byte == '\\') {
            if (position == input.size() ||
                static_cast<unsigned char>(input[position]) < 0x20)
                return false;
            escaped_nul |= input.substr(position, 5) == "u0000";
            ++position;
        }
    }
    return false;
}

bool checkDocumentLimits(std::string_view input, int max_depth) noexcept {
    int depth = 0;
    for (std::size_t position = 0; position < input.size();) {
        const char byte = input[position];
        if (byte == '"') {
            if (!consumeString(input, position))
                return false;
            continue;
        }
        if (isDigit(byte) || byte == '-') {
            if (!consumeNumber(input, position))
                return false;
            continue;
        }
        ++position;
        if (byte == '[' || byte == '{') {
            if (++depth > max_depth)
                return false;
        } else if (byte == ']' || byte == '}') {
            if (--depth < 0)
                return false;
        } else if (byte == 'N' || byte == 'I' ||
                   (static_cast<unsigned char>(byte) < 0x20 &&
                    !isSpace(byte))) {
            // json-c can accept NaN and Infinity even in strict mode.
            return false;
        }
    }
    return depth == 0;
}

JsonDocument parseDocument(std::string_view input, json_type root_type,
                           int tokener_depth) {
    const std::unique_ptr<json_tokener, decltype(&json_tokener_free)> parser(
        json_tokener_new_ex(tokener_depth), json_tokener_free);
    if (!parser)
        throw std::bad_alloc();
    json_tokener_set_flags(parser.get(),
                           JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    JsonDocument root(json_tokener_parse_ex(parser.get(), input.data(),
                                            static_cast<int>(input.size())));
    if (json_tokener_get_error(parser.get()) != json_tokener_success ||
        json_tokener_get_parse_end(parser.get()) != input.size() ||
        !json_object_is_type(root.get(), root_type))
        return {};
    return root;
}

std::string_view asText(const std::vector<std::uint8_t> &payload) noexcept {
    return {reinterpret_cast<const char *>(payload.data()), payload.size()};
}

} // namespace

void JsonDeleter::operator()(json_object *object) const noexcept {
    json_object_put(object);
}

JsonDocument parseJson(const std::vector<std::uint8_t> &payload,
                       json_type root_type, std::size_t max_bytes,
                       int max_depth) {
    if (payload.empty() || payload.size() > max_bytes ||
        payload.size() > max_tokener_bytes || max_depth <= 0 ||
        max_depth == std::numeric_limits<int>::max())
        return {};
    const auto input = asText(payload);
    if (!validUtf8(input) || !checkDocumentLimits(input, max_depth))
        return {};
    // json-c needs an extra stack frame for a scalar inside the last container.
    return parseDocument(input, root_type, max_depth + 1);
}

JsonDocument
parseManualTelemetryJson(const std::vector<std::uint8_t> &payload) {
    if (payload.empty() || payload.size() > max_tokener_bytes)
        return {};
    return parseDocument(asText(payload), json_type_object,
                         JSON_TOKENER_DEFAULT_DEPTH);
}

json_object *field(json_object *object, const char *key) {
    json_object *result = nullptr;
    json_object_object_get_ex(object, key, &result);
    return result;
}

std::string_view text(json_object *value) {
    if (!json_object_is_type(value, json_type_string))
        return {};
    return {json_object_get_string(value),
            static_cast<std::size_t>(json_object_get_string_len(value))};
}

std::optional<double> number(json_object *value) {
    if (!json_object_is_type(value, json_type_double) &&
        !json_object_is_type(value, json_type_int))
        return std::nullopt;
    const auto parsed = json_object_get_double(value);
    if (!std::isfinite(parsed))
        return std::nullopt;
    return parsed;
}

} // namespace smart_home::zigbee2mqtt
