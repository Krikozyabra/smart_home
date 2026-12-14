#include "TestUtil.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>

namespace {
using namespace smart_home;

Zigbee2MqttCatalog catalogFrom(std::string_view exposes,
                               std::string_view options = "[]") {
    const std::string payload =
        R"([{"ieee_address":"0x0000000000000001","friendly_name":"lab/device",)"
        R"("type":"Router","supported":true,"interview_state":"SUCCESSFUL",)"
        R"("definition":{"exposes":)" +
        std::string(exposes) + R"(,"options":)" + std::string(options) + "}}]";
    Zigbee2MqttCatalog catalog;
    require(catalog.update({"zigbee2mqtt/bridge/devices",
                            {payload.begin(), payload.end()}}),
            "The synthetic catalog document must parse successfully");
    return catalog;
}

const Zigbee2MqttCandidate &candidate(const Zigbee2MqttCatalog &catalog,
                                      std::string_view endpoint) {
    const auto &candidates = catalog.candidates();
    const auto found = std::find_if(
        candidates.begin(), candidates.end(),
        [endpoint](const auto &entry) { return entry.endpoint == endpoint; });
    require(found != candidates.end(),
            "Missing catalog candidate for endpoint '" + std::string(endpoint) +
                "'");
    return *found;
}

const Zigbee2MqttBinding &
checkBinding(const Zigbee2MqttCandidate &device, std::string id,
             std::initializer_list<std::string_view> path, bool writable,
             bool requestable) {
    const auto found = device.capabilities.find(id);
    require(found != device.capabilities.end(), "Missing capability " + id);
    const auto &binding = found->second;
    require(std::equal(binding.path.begin(), binding.path.end(), path.begin(),
                       path.end()),
            "Unexpected JSON path for " + id);
    require(binding.writable == writable && binding.requestable == requestable,
            "Unexpected MQTT permissions for " + id);
    return binding;
}

void checkFeaturePathsAndAccess() {
    const auto catalog = catalogFrom(R"([
        {"type":"light","endpoint":"left","features":[
            {"type":"binary","name":"state","property":"relay.state","access":3,
             "value_on":"ON","value_off":"OFF"},
            {"type":"numeric","name":"brightness","property":"level-left","access":5,
             "value_min":0,"value_max":254,"value_step":1}
        ]},
        {"type":"switch","endpoint":"fallback","features":[
            {"type":"binary","name":"state","property":"state_right","access":7,
             "endpoint":"right","value_on":"ON","value_off":"OFF"}
        ]},
        {"type":"switch","endpoint":"blocked","features":[
            {"type":"binary","name":"state","property":"state_blocked","access":2,
             "value_on":"ON","value_off":"OFF"}
        ]},
        {"type":"numeric","name":"temperature","property":"temperature","access":1,"unit":"°C"},
        {"type":"numeric","name":"power","property":"watts","access":7,"unit":"W"},
        {"type":"numeric","name":"device_temperature","property":"temperature","access":1,"unit":"°C"},
        {"type":"enum","name":"action","property":"action","access":1,"values":["toggle"]}
    ])",
                                     R"([
        {"type":"numeric","name":"humidity","property":"humidity","access":7,"unit":"%"}
    ])");

    require(catalog.candidates().size() == 3,
            "A write-only channel and an overridden endpoint must not become "
            "candidates");
    const auto &left = candidate(catalog, "left");
    const auto &right = candidate(catalog, "right");
    const auto &root = candidate(catalog, "");
    require(
        left.capabilities.size() == 2 && right.capabilities.size() == 1 &&
            root.capabilities.size() == 2,
        "Only recognised exposes with state access must supply capabilities");

    checkBinding(left, "on_off", {"relay.state"}, true, false);
    const auto brightness =
        checkBinding(left, "brightness", {"level-left"}, false, true);
    require(brightness.value_min == 0.0 && brightness.value_max == 254.0 &&
                brightness.value_step == 1.0,
            "A compatible scale must retain its declared limits and step");
    checkBinding(right, "on_off", {"state_right"}, true, true);
    checkBinding(root, "temperature", {"temperature"}, false, false);
    checkBinding(root, "power", {"watts"}, false, true);
}

void checkIncompatibleFeatures() {
    const auto catalog = catalogFrom(R"([
        {"type":"binary","name":"occupancy","property":"occupied","access":1,
         "value_on":true,"value_off":false},
        {"type":"numeric","name":"temperature","property":"temperature","access":1,"unit":"°F"},
        {"type":"binary","name":"humidity","property":"humidity","access":1,
         "value_on":true,"value_off":false},
        {"type":"numeric","name":"battery","property":"battery","access":1,"unit":"%",
         "value_min":0,"value_max":120},
        {"type":"numeric","name":"power","property":"power","access":1,"unit":"W",
         "value_min":0,"value_max":1000,"value_step":-1},
        {"type":"binary","name":"contact","property":"contact","access":1,
         "value_on":"ON","value_off":"OFF"}
    ])");

    const auto &root = candidate(catalog, "");
    require(root.capabilities.size() == 1,
            "Incompatible profiles must be skipped without discarding valid "
            "siblings");
    checkBinding(root, "presence", {"occupied"}, false, false);
}

void checkConflictingPaths() {
    const auto catalog = catalogFrom(R"([
        {"type":"numeric","name":"temperature","property":"celsius","access":5,"unit":"°C"},
        {"type":"numeric","name":"temperature","property":"celsius","access":5,"unit":"°C"},
        {"type":"numeric","name":"humidity","property":"relative.a","access":1,"unit":"%"},
        {"type":"numeric","name":"humidity","property":"relative.b","access":1,"unit":"%"},
        {"type":"numeric","name":"humidity","property":"relative.a","access":1,"unit":"%"}
    ])");

    const auto &root = candidate(catalog, "");
    require(root.capabilities.size() == 1,
            "A repeated expose must stay unique and a conflicting path must "
            "stay excluded");
    checkBinding(root, "temperature", {"celsius"}, false, true);
}

void checkNestedFeatures() {
    const auto catalog = catalogFrom(R"([
        {"type":"composite","name":"sensor","property":"readings.a","endpoint":"room",
         "access":1,"features":[
            {"type":"numeric","name":"temperature","property":"t","access":5,"unit":"°C"},
            {"type":"numeric","name":"power","property":"p","endpoint":null,"access":5},
            {"type":"numeric","name":"humidity","property":"h","endpoint":"","access":1},
            {"type":"numeric","name":"battery","property":"b","access":1,"value_min":null}
        ]},
        {"type":"light","features":[
            {"type":"numeric","name":"brightness","property":"brightness","access":7,
             "value_min":0,"value_max":255},
            {"type":"numeric","name":"brightness","property":"level","access":7,
             "value_min":0,"value_max":254,"value_step":2},
            {"type":"composite","name":"color_xy","property":"color","features":[
                {"type":"numeric","name":"x","property":"x","access":7},
                {"type":"numeric","name":"y","property":"y","endpoint":"other","access":7}
            ]}
        ]},
        {"type":"switch","features":[
            {"type":"binary","name":"state","property":"shared","access":7,
             "endpoint":"left","value_on":"ON","value_off":"OFF"},
            {"type":"binary","name":"state","property":"shared","access":7,
             "endpoint":"right","value_on":"ON","value_off":"OFF"}
        ]}
    ])");
    require(catalog.candidates().size() == 1,
            "Invalid fields and channels with a shared path must be excluded");
    const auto &room = candidate(catalog, "room");
    require(room.capabilities.size() == 1,
            "Only the nested temperature is compatible");
    checkBinding(room, "temperature", {"readings.a", "t"}, false, false);
}

void checkColorModes() {
    const auto catalog = catalogFrom(R"([
        {"type":"light","endpoint":"writable","features":[
            {"type":"composite","name":"color_xy","property":"lamp.color","access":7,"features":[
                {"type":"numeric","name":"x","property":"cie.x","access":3},
                {"type":"numeric","name":"y","property":"cie_y","access":7}
            ]},
            {"type":"composite","name":"color_hs","property":"lamp.color","access":5,"features":[
                {"type":"numeric","name":"hue","property":"hue_deg","access":7},
                {"type":"numeric","name":"saturation","property":"sat","access":7}
            ]}
        ]},
        {"type":"light","endpoint":"incomplete","features":[
            {"type":"composite","name":"color_xy","property":"color","access":7,"features":[
                {"type":"numeric","name":"x","property":"x","access":7},
                {"type":"numeric","name":"y","property":"y","access":6}
            ]},
            {"type":"composite","name":"color_hs","property":"color","access":7,"features":[
                {"type":"numeric","name":"hue","property":"hue","access":7}
            ]},
            {"type":"binary","name":"state","property":"state_incomplete","access":1,
             "value_on":"ON","value_off":"OFF"}
        ]},
        {"type":"light","endpoint":"conflict","features":[
            {"type":"composite","name":"color_xy","property":"color","access":7,"features":[
                {"type":"numeric","name":"x","property":"x","access":7},
                {"type":"numeric","name":"y","property":"y","access":7}
            ]},
            {"type":"composite","name":"color_hs","property":"palette","access":7,"features":[
                {"type":"numeric","name":"hue","property":"hue","access":7},
                {"type":"numeric","name":"saturation","property":"saturation","access":7}
            ]},
            {"type":"binary","name":"state","property":"state_conflict","access":1,
             "value_on":"ON","value_off":"OFF"}
        ]}
    ])");

    const auto &device = candidate(catalog, "writable");
    require(device.capabilities.size() == 1,
            "Compatible color representations must merge into one capability");
    const auto color =
        checkBinding(device, "color", {"lamp.color"}, true, true);
    require(color.color_modes.size() == 2,
            "A color binding must retain both compatible representations");
    const auto &xy = color.color_modes.at("color_xy");
    require(
        xy.writable && !xy.requestable && xy.properties.size() == 2 &&
            xy.properties.at("x") == "cie.x" &&
            xy.properties.at("y") == "cie_y",
        "XY permissions must require access from both exact component paths");
    const auto &hs = color.color_modes.at("color_hs");
    require(!hs.writable && hs.requestable && hs.properties.size() == 2 &&
                hs.properties.at("hue") == "hue_deg" &&
                hs.properties.at("saturation") == "sat",
            "HS permissions must take the parent mask and component paths into "
            "account");

    const auto &incomplete = candidate(catalog, "incomplete");
    require(incomplete.capabilities.size() == 1,
            "Incomplete or unreadable color representations must be excluded");
    checkBinding(incomplete, "on_off", {"state_incomplete"}, false, false);
    const auto &conflict = candidate(catalog, "conflict");
    require(conflict.capabilities.size() == 1,
            "Color representations on different paths must be excluded");
    checkBinding(conflict, "on_off", {"state_conflict"}, false, false);
}
} // namespace

void checkZigbeeExposes() {
    checkFeaturePathsAndAccess();
    checkIncompatibleFeatures();
    checkConflictingPaths();
    checkNestedFeatures();
    checkColorModes();
}
