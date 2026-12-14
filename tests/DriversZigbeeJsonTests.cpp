#include "TestUtil.h"
#include "Zigbee2MqttJson.h"

#include <string>

namespace {
using namespace smart_home::zigbee2mqtt;

std::vector<std::uint8_t> bytes(std::string_view input) {
    return {input.begin(), input.end()};
}

void checkDocumentShape() {
    const std::string_view object =
        R"({"name":"Торшер","brightness":0,"power":-1.25e+2})";
    const auto telemetry =
        parseJson(bytes(object), json_type_object, object.size(), 1);
    require(
        telemetry && text(field(telemetry.get(), "name")) == "Торшер" &&
            number(field(telemetry.get(), "brightness")) == 0.0 &&
            number(field(telemetry.get(), "power")) == -125.0,
        "A UTF-8 telemetry object at the byte limit must retain its fields");
    require(!parseJson(bytes(object), json_type_object, object.size() - 1, 1),
            "A telemetry object exceeding the byte limit must be rejected");

    const auto catalog = parseJson(bytes("[{}] \r\n\t"), json_type_array, 8, 2);
    require(catalog && json_object_array_length(catalog.get()) == 1,
            "A catalog with trailing JSON whitespace must be accepted");
    require(!parseJson(bytes("[{}] \r\n\t"), json_type_array, 7, 2),
            "Trailing JSON whitespace must count toward the byte limit");
    require(parseJson(bytes("[]"), json_type_array, 2, 1) != nullptr,
            "An empty catalog is a valid array");
    require(!parseJson(bytes("[]"), json_type_object, 2, 1) &&
                !parseJson(bytes("{}"), json_type_array, 2, 1),
            "Array and object roots must be checked separately");
}

void checkDepth() {
    const std::string exact = std::string(32, '[') + "0" + std::string(32, ']');
    const std::string deeper = std::string(33, '[') + std::string(33, ']');
    require(parseJson(bytes(exact), json_type_array, exact.size(), 32) !=
                nullptr,
            "The innermost scalar must be readable at the maximum depth");
    require(!parseJson(bytes(deeper), json_type_array, deeper.size(), 32),
            "Even an empty container beyond the depth limit must be rejected");
    const std::string_view text = R"({"text":"[{\"}]]1. NaN"})";
    require(parseJson(bytes(text), json_type_object, text.size(), 1) != nullptr,
            "Brackets, escaped quotes and number spellings in strings must be "
            "ignored");

    // The former json_tokener_new() budget also counted a scalar's frame.
    const std::string arrays(31, '[');
    const std::string endings(31, ']');
    require(parseManualTelemetryJson(
                bytes("{\"nested\":" + arrays + endings + "}")) != nullptr &&
                !parseManualTelemetryJson(
                    bytes("{\"nested\":" + arrays + "0" + endings + "}")),
            "Manual telemetry must retain the original depth limit");
}

void checkInvalidDocuments() {
    for (const std::string_view invalid :
         {"", "{", "[null]", "{} {}", "{} trailing", "{\"state\":true,}",
          "{\"state\":NaN}", "{\"state\":Infinity}", "{\"state\":-Infinity}",
          "{\"value\":1.}", "{\"value\":-.1}", "{\"value\":-01}",
          "{\"name\":\"\xC0\xAF\"}", "{\"name\":\"\xED\xA0\x80\"}",
          "{\"name\":\"\xF4\x90\x80\x80\"}", "{\"name\":\"\xE2\x82\"}",
          R"({"state\u0000other" : true})"})
        require(!parseJson(bytes(invalid), json_type_object, 512, 32),
                "Expected malformed telemetry to be rejected: " +
                    std::string(invalid));

    const std::string_view nul_in_value("{\"name\":\"x\0y\"}", 14);
    const std::string_view nul_after_object("{}\0", 3);
    require(!parseJson(bytes(nul_in_value), json_type_object, 512, 32) &&
                !parseJson(bytes(nul_after_object), json_type_object, 512, 32),
            "Raw NUL inside a JSON string or after the root must be rejected");

    const auto escaped_nul =
        parseJson(bytes(R"({"name":"a\u0000b"})"), json_type_object, 512, 32);
    require(escaped_nul && text(field(escaped_nul.get(), "name")) ==
                               std::string_view("a\0b", 3),
            "An escaped NUL in a value must remain part of the decoded string");
}
} // namespace

void checkZigbeeJson() {
    checkDocumentShape();
    checkDepth();
    checkInvalidDocuments();
}
