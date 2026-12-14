#pragma once

#include <json-c/json.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace smart_home::zigbee2mqtt {

struct JsonDeleter {
    void operator()(json_object *object) const noexcept;
};

using JsonDocument = std::unique_ptr<json_object, JsonDeleter>;

// The root container counts as one level. The byte limit includes whitespace.
// Invalid documents return an empty pointer.
JsonDocument parseJson(const std::vector<std::uint8_t> &payload,
                       json_type root_type, std::size_t max_bytes,
                       int max_depth);

// Keep the original limits and tokener behavior for manually bound devices.
JsonDocument parseManualTelemetryJson(const std::vector<std::uint8_t> &payload);

json_object *field(json_object *object, const char *key);
std::string_view text(json_object *value);
std::optional<double> number(json_object *value);

} // namespace smart_home::zigbee2mqtt
