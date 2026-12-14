#include "TestUtil.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <initializer_list>
#include <string_view>

namespace {
using namespace smart_home;
using State = Zigbee2MqttCatalog::State;

constexpr std::string_view catalog_topic = "home/zigbee/bridge/devices";
constexpr std::string_view ieee = "0x00158d000000000a";
constexpr std::string_view catalog_status =
    R"("type":"EndDevice","supported":true,"interview_state":"SUCCESSFUL")";
constexpr std::string_view temperature_definition =
    R"({"exposes":[{"type":"numeric","name":"temperature","property":"temperature","access":1,"unit":"°C"}]})";
constexpr std::string_view channel_definition = R"({"exposes":[
    {"type":"numeric","name":"temperature","property":"temperature","access":1,"unit":"°C"},
    {"type":"numeric","name":"temperature","property":"temperature_l1","endpoint":"l1","access":1,"unit":"°C"},
    {"type":"numeric","name":"temperature","property":"temperature_l2","endpoint":"l2","access":1,"unit":"°C"},
    {"type":"numeric","name":"temperature","property":"temperature_special","endpoint":"é/%","access":1,"unit":"°C"}
]})";

std::string record(std::string_view address, std::string_view name,
                   std::string_view status = catalog_status,
                   std::string_view definition = temperature_definition) {
    std::string result = R"({"ieee_address":")";
    result += address;
    result += R"(","friendly_name":")";
    result += name;
    result += R"(",)";
    result += status;
    result += R"(,"definition":)";
    result += definition;
    result += '}';
    return result;
}

std::string list(std::initializer_list<std::string_view> records) {
    std::string result = "[";
    for (const auto entry : records) {
        if (result.size() > 1)
            result += ',';
        result += entry;
    }
    result += ']';
    return result;
}

mqtt::MqttMessage message(std::string_view body,
                          std::string_view topic = catalog_topic) {
    return {std::string(topic), {body.begin(), body.end()}};
}

Zigbee2MqttConfig nestedConfig() {
    Zigbee2MqttConfig config;
    config.base_topic = "home/zigbee";
    return config;
}

void checkCatalogState() {
    const auto valid = list({record(ieee, "Hall/Sensor ")});
    auto config = nestedConfig();
    config.max_catalog_bytes = valid.size();
    Zigbee2MqttCatalog catalog(config);

    require(catalog.state() == State::Waiting && catalog.candidates().empty(),
            "A new catalog must wait for its first valid list");
    for (const std::string_view topic :
         {"zigbee2mqtt/bridge/devices", "home/zigbee/bridge/state",
          "home/zigbee/bridge/devices/extra"})
        require(!catalog.update(message(valid, topic)) &&
                    catalog.state() == State::Waiting,
                "Only the exact catalog topic may change catalog readiness");

    require(catalog.update(message(valid)) && catalog.state() == State::Ready &&
                catalog.candidates().size() == 1,
            "A complete list at the payload limit must become ready");
    require(
        catalog.candidates().front().physical_id == ieee &&
            catalog.candidates().front().default_name == "Hall/Sensor ",
        "Registration must preserve the initial name and canonical identity");
    require(!catalog.update(message("[]", "home/zigbee/bridge/event")) &&
                catalog.state() == State::Ready &&
                catalog.candidates().size() == 1,
            "A bridge event must leave the ready catalog intact");

    for (const std::string_view body :
         {"[", R"({"devices":[]})", "[] trailing"}) {
        require(!catalog.update(message(body)) &&
                    catalog.state() == State::Invalid &&
                    catalog.candidates().size() == 1 &&
                    catalog.candidates().front().physical_id == ieee,
                "Invalid JSON or root must suspend readiness and preserve the "
                "prior list");
        require(catalog.update(message(valid)) &&
                    catalog.state() == State::Ready,
                "A repeated valid list must restore readiness");
    }
    require(!catalog.update(message(valid + ' ')) &&
                catalog.state() == State::Invalid &&
                catalog.candidates().size() == 1,
            "An oversized document must preserve the prior list and suspend "
            "readiness");
    require(catalog.update(message("[]")) && catalog.state() == State::Ready &&
                catalog.candidates().empty(),
            "A valid empty list must clear the saved catalog");
}

void checkFilteringAndConflicts() {
    Zigbee2MqttCatalog catalog(nestedConfig());
    const auto body = list({
        "null",
        R"({"friendly_name":"missing_ieee"})",
        record(
            "0x0000000000000001", "coordinator",
            R"("type":"Coordinator","supported":true,"interview_state":"SUCCESSFUL")"),
        record(
            "0x0000000000000002", "unsupported",
            R"("type":"EndDevice","supported":false,"interview_state":"SUCCESSFUL")"),
        record(
            "0x0000000000000003", "disabled",
            R"("type":"Router","supported":true,"interview_state":"SUCCESSFUL","disabled":true)"),
        record(
            "0x0000000000000004", "interviewing",
            R"("type":"Router","supported":true,"interview_state":"IN_PROGRESS")"),
        record("0x0000000000000005", "no_definition", catalog_status, "null"),
        record("0x0000000000000006", "no_features", catalog_status,
               R"({"exposes":[]})"),
        record("0x0000000000000007", "bridge/bad_route"),
        record("0x0000000000000008", "duplicate/address1"),
        record("0X0000000000000008", "duplicate/address2"),
        record("0x0000000000000009", "duplicate/topic"),
        record("0x000000000000000a", "duplicate/topic"),
        record(
            "0x000000000000000c", "valid/router",
            R"("type":"Router","supported":true,"interview_state":"SUCCESSFUL")"),
        record("0x000000000000000b", "valid/end_device"),
    });
    require(catalog.update(message(body)) && catalog.state() == State::Ready,
            "A correct list containing damaged entries must become ready");
    const auto &candidates = catalog.candidates();
    require(candidates.size() == 2 &&
                candidates[0].friendly_name == "valid/end_device" &&
                candidates[1].friendly_name == "valid/router",
            "Only independent compatible devices should survive in "
            "physical-key order");
}

void checkChannelKeys() {
    Zigbee2MqttCatalog catalog(nestedConfig());
    const auto verify = [&](std::string_view friendly_name) {
        const auto body = list({record("0X00158D000000000A", friendly_name,
                                       catalog_status, channel_definition)});
        require(catalog.update(message(body)),
                "A valid multichannel catalog must be accepted");
        const auto &candidates = catalog.candidates();
        require(candidates.size() == 4,
                "Shared MQTT topic must allow multiple channels of one IEEE");
        require(candidates[0].physical_id == ieee &&
                    candidates[0].endpoint.empty() &&
                    candidates[1].physical_id ==
                        "0x00158d000000000a/ep/%C3%A9%2F%25" &&
                    candidates[1].endpoint == "é/%" &&
                    candidates[2].physical_id == "0x00158d000000000a/ep/l1" &&
                    candidates[3].physical_id == "0x00158d000000000a/ep/l2",
                "Every channel must have its own canonical key and uppercase "
                "percent escapes");
        for (const auto &candidate : candidates)
            require(candidate.ieee_address == ieee &&
                        candidate.friendly_name == friendly_name &&
                        candidate.default_name.find(friendly_name) !=
                            std::string::npos &&
                        candidate.default_name.find(candidate.endpoint) !=
                            std::string::npos,
                    "A channel must retain its complete MQTT name and include "
                    "endpoint in initial name");
    };
    verify("hall/relay");
    verify("new_room/renamed_relay");
}

void checkLegacyBindings() {
    auto config = nestedConfig();
    const std::string old_key = "old/relay_2";
    const std::string channel_key = "0x00158d000000000a/ep/l2";
    const DeviceRecord legacy{17, old_key, "zigbee", "My relay"};
    expectException<std::invalid_argument>(
        [&] { Zigbee2MqttCatalog missing(config, {legacy}); });

    config.legacy_bindings.emplace(old_key, channel_key);
    validateConfig(config);
    const auto reject = [&](const std::string &key, const std::string &target) {
        auto invalid = config;
        invalid.legacy_bindings.emplace(key, target);
        expectException<std::invalid_argument>(
            [&] { validateConfig(invalid); });
    };
    reject("other/old", channel_key);
    reject("bridge/old", std::string(ieee));
    reject("hall/#", std::string(ieee));
    reject("old/bad", "0x00158d000000000a/ep/%00");
    reject("old/bad", "0x00158d000000000a/ep/%41");
    reject(std::string(ieee), "0x00158d000000000a/ep/l1");
    reject("old/another", "0x00158D000000000A");
    reject("old/unescaped", "0x00158d000000000a/ep/é/%");
    reject("old/escaped", "0x00158d000000000a/ep/%C3%A9%2f%25");

    const DeviceRecord conflicting{18, channel_key, "zigbee",
                                   "Duplicate relay"};
    expectException<std::invalid_argument>(
        [&] { Zigbee2MqttCatalog conflict(config, {legacy, conflicting}); });
    const DeviceRecord modern{19, "0x00158d000000000a/ep/l1", "zigbee",
                              "First relay"};
    const DeviceRecord simulated{20, "simulated/light", "simulated",
                                 "Simulated light"};
    Zigbee2MqttCatalog catalog(config, {legacy, modern, simulated});
    const auto payload = list(
        {record(ieee, "new_room/renamed", catalog_status, channel_definition)});
    require(catalog.update(message(payload)) &&
                catalog.candidates().size() == 4 &&
                catalog.candidates().back().physical_id == old_key &&
                catalog.candidates().back().endpoint == "l2" &&
                catalog.candidates().back().friendly_name == "new_room/renamed",
            "A migrated channel must keep its inventory key and take its "
            "current MQTT route");
}

} // namespace

void checkZigbeeIdentity() {
    checkCatalogState();
    checkFilteringAndConflicts();
    checkChannelKeys();
    checkLegacyBindings();
}
