#include "ActionJson.h"
#include "ActionText.h"

#include <charconv>
#include <limits>

namespace smart_home::actions::detail {
namespace {
struct InvalidToken {};

bool digit(char c) { return c >= '0' && c <= '9'; }

void checkJsonNumber(std::string_view json, std::size_t &offset) {
    const auto consume = [&](std::string_view chars) {
        if (offset == json.size() ||
            chars.find(json[offset]) == std::string_view::npos)
            return false;
        ++offset;
        return true;
    };
    const auto digits = [&] {
        const auto begin = offset;
        while (offset < json.size() && digit(json[offset]))
            ++offset;
        if (offset == begin)
            throw InvalidToken{};
    };
    consume("-");
    if (consume("0")) {
        if (offset < json.size() && digit(json[offset]))
            throw InvalidToken{};
    } else {
        digits();
    }
    if (consume("."))
        digits();
    if (consume("eE")) {
        consume("+-");
        digits();
    }
}

unsigned unicodeEscape(std::string_view json, std::size_t &offset) {
    if (json.size() - offset < 4)
        throw InvalidToken{};
    const auto *begin = json.data() + offset;
    const auto *end = begin + 4;
    unsigned code;
    const auto parsed = std::from_chars(begin, end, code, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end || code == 0)
        throw InvalidToken{};
    offset += 4;
    return code;
}

void checkJsonString(std::string_view json, std::size_t &offset) {
    while (offset < json.size()) {
        const auto c = json[offset++];
        if (c == '"')
            return;
        if (static_cast<unsigned char>(c) < 0x20)
            throw InvalidToken{};
        if (c != '\\' || offset == json.size() || json[offset++] != 'u')
            continue;
        const auto code = unicodeEscape(json, offset);
        if (code >= 0xdc00 && code <= 0xdfff)
            throw InvalidToken{};
        if (code >= 0xd800 && code <= 0xdbff) {
            if (json.substr(offset, 2) != "\\u")
                throw InvalidToken{};
            offset += 2;
            const auto low = unicodeEscape(json, offset);
            if (low < 0xdc00 || low > 0xdfff)
                throw InvalidToken{};
        }
    }
    throw InvalidToken{};
}

std::size_t countSourceFields(std::string_view json) {
    std::size_t fields = 0;
    for (std::size_t offset = 0; offset < json.size();) {
        const auto c = json[offset];
        if (c == '-' || digit(c)) {
            checkJsonNumber(json, offset);
        } else {
            ++offset;
            if (c == '"')
                checkJsonString(json, offset);
            else if (c == ':')
                ++fields;
            else if (c == 'N' || c == 'I')
                throw InvalidToken{};
        }
    }
    return fields;
}

std::size_t countParsedFields(json_object *value) {
    std::size_t fields = 0;
    if (json_object_is_type(value, json_type_object)) {
        json_object_object_foreach(value, name, member) {
            (void)name;
            fields += 1 + countParsedFields(member);
        }
    } else if (json_object_is_type(value, json_type_array)) {
        for (std::size_t i = 0; i < json_object_array_length(value); ++i)
            fields += countParsedFields(json_object_array_get_idx(value, i));
    }
    return fields;
}

} // namespace

JsonDocument parseActionJson(std::string_view bytes, int depth) {
    if (bytes.size() >
            static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        !isText(bytes))
        return {nullptr, json_object_put};
    const std::unique_ptr<json_tokener, decltype(&json_tokener_free)> parser(
        json_tokener_new_ex(depth), json_tokener_free);
    if (!parser)
        throw std::bad_alloc();
    json_tokener_set_flags(parser.get(),
                           JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    JsonDocument root(json_tokener_parse_ex(parser.get(), bytes.data(),
                                            static_cast<int>(bytes.size())),
                      json_object_put);
    if (json_tokener_get_error(parser.get()) != json_tokener_success ||
        json_tokener_get_parse_end(parser.get()) != bytes.size())
        return {nullptr, json_object_put};
    // json-c can collapse duplicate keys and accept nonstandard numbers or
    // substitute invalid Unicode escapes, even with its strict flag.
    try {
        if (countSourceFields(bytes) != countParsedFields(root.get()))
            return {nullptr, json_object_put};
    } catch (const InvalidToken &) {
        return {nullptr, json_object_put};
    }
    return root;
}
} // namespace smart_home::actions::detail
