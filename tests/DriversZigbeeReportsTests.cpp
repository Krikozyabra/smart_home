#include "DriversZigbeeClient.h"
#include "TestUtil.h"
#include "Zigbee2MqttJson.h"
#include "devices/PropertyTags.h"
#include "drivers/CapabilityCatalog.h"
#include "drivers/UniversalDeviceDriver.h"
#include "drivers/Zigbee2Mqtt.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace {
using namespace smart_home;
using namespace smart_home::zigbee2mqtt;
using Message = mqtt::MqttMessage;

Message report(std::string topic, std::string_view payload,
               bool retained = false) {
    return {std::move(topic),
            {payload.begin(), payload.end()},
            mqtt::MqttQoS::AtLeastOnce,
            retained};
}

std::unique_ptr<IDeviceDriver> makeDriver(Zigbee2Mqtt &adapter,
                                          const Zigbee2MqttCandidate &candidate,
                                          DeviceId id) {
    auto driver = adapter.creator()(
        {id, candidate.physical_id, "zigbee", candidate.default_name});
    for (const auto &capability : candidate.capabilities)
        dynamic_cast<UniversalDeviceDriver &>(*driver).addCapability(
            capability.first);
    return driver;
}

bool matches(const Value &value, json_object *expected) {
    if (const auto *rgb = std::get_if<Color>(&value)) {
        return json_object_is_type(expected, json_type_array) &&
               json_object_array_length(expected) == 3 &&
               number(json_object_array_get_idx(expected, 0)) == rgb->red &&
               number(json_object_array_get_idx(expected, 1)) == rgb->green &&
               number(json_object_array_get_idx(expected, 2)) == rgb->blue;
    }
    if (const auto *flag = std::get_if<bool>(&value))
        return json_object_is_type(expected, json_type_boolean) &&
               *flag == (json_object_get_boolean(expected) != 0);
    if (const auto *integer = std::get_if<int>(&value))
        return number(expected) == *integer;
    return number(expected) == std::get<double>(value);
}

void checkReportSequence(const Message &bridge) {
    std::ifstream file(ZIGBEE_FIXTURE_DIR "/reports.json", std::ios::binary);
    require(file.is_open(), "Missing Zigbee2MQTT report sequence");
    const auto reports = parseJson({std::istreambuf_iterator<char>(file), {}},
                                   json_type_array, 65536, 32);
    require(reports && json_object_array_length(reports.get()) == 9,
            "Expected nine reports with reference values");
    test::ZigbeeClient client;
    Zigbee2MqttCatalog catalog;
    Zigbee2Mqtt adapter(client, catalog);
    require(catalog.update(bridge), "Expected a bridge catalog");
    std::map<std::string, std::unique_ptr<IDeviceDriver>> drivers;
    DeviceId id = 1;
    for (const auto &candidate : catalog.candidates())
        drivers.emplace(candidate.physical_id,
                        makeDriver(adapter, candidate, id++));

    for (std::size_t i = 0; i < json_object_array_length(reports.get()); ++i) {
        auto *row = json_object_array_get_idx(reports.get(), i);
        auto *expected = field(row, "expected");
        const auto updates = adapter.decodeTelemetry(
            report(std::string(text(field(row, "topic"))),
                   json_object_to_json_string(field(row, "payload"))));
        std::size_t count = 0;
        for (const auto &[key, driver] : drivers) {
            if (auto *properties = field(expected, key.c_str()))
                count += json_object_object_length(properties);
        }
        require(count != 0 && count == updates.size(),
                "Every expected channel and property must be emitted once");
        for (const auto &update : updates) {
            const auto *entry = CapabilityCatalog::find(update.capabilityId());
            auto *properties = field(expected, update.physicalId().c_str());
            require(
                entry && properties && !update.retained() &&
                    matches(update.value(), field(properties, entry->key())),
                "Decoded value differs from reports.json");
            auto &driver = *drivers.at(update.physicalId());
            require(
                adapter.applyUpdate(driver, update) &&
                    entry->read(driver.device()) == update.value(),
                "Only the matching driver must receive the decoded property");
        }
    }
    client.requireUnused();
}

void checkRoutes(const Message &bridge) {
    test::ZigbeeClient client;
    Zigbee2MqttConfig config;
    config.max_state_bytes = 48;
    config.legacy_bindings.emplace("old/right", "0x0000000000000002/ep/l2");
    Zigbee2MqttCatalog catalog(config);
    Zigbee2Mqtt adapter(client, catalog);
    const std::string topic = "zigbee2mqtt/hall/relay";
    const auto both = report(topic, R"({"state_l1":"ON","state_l2":"ON"})");
    require(adapter.decodeTelemetry(both).empty() && catalog.update(bridge),
            "Telemetry must wait for the catalog");
    auto left =
        makeDriver(adapter, *catalog.find("0x0000000000000002/ep/l1"), 1);
    auto right = makeDriver(adapter, *catalog.find("old/right"), 2);
    const auto updates = adapter.decodeTelemetry(both);
    const auto state = props::light::State;
    require(updates.size() == 2 && updates[1].physicalId() == "old/right" &&
                left->device().get(state) == false &&
                right->device().get(state) == false,
            "Decoding a shared topic must not mutate either driver");
    require(!adapter.applyUpdate(*right, updates[0]) &&
                adapter.applyUpdate(*left, updates[0]) &&
                adapter.applyUpdate(*right, updates[1]),
            "Updates must follow their own channel keys");
    auto bare = adapter.creator()({3, "old/right", "zigbee", "Bare"});
    require(!adapter.applyUpdate(*bare, updates[1]) &&
                bare->device().getProperties().empty(),
            "Telemetry must not add a missing capability");
    const auto single =
        adapter.decodeTelemetry(report(topic, R"({"state_l1":"OFF"})"));
    require(single.size() == 1 && adapter.applyUpdate(*left, single.front()) &&
                left->device().get(state) == false &&
                right->device().get(state) == true,
            "A left-only report must preserve the right channel");
    for (const std::string &other :
         {topic + "/set", topic + "/get", topic + "/availability",
          topic + "/child", "other/" + topic})
        require(adapter.decodeTelemetry(report(other, R"({"state_l1":"ON"})"))
                    .empty(),
                "Only an exact state topic can supply telemetry");
    for (const auto *body :
         {"[]", R"({"state_l1":"ON"}junk)",
          R"({"state_l1":"ON","padding":"12345678901234567890123456789"})"})
        require(adapter.decodeTelemetry(report(topic, body)).empty(),
                "An invalid or oversized report cannot partially apply");
    require(!catalog.update(report(bridge.topic, "[")) &&
                adapter.decodeTelemetry(both).empty() &&
                !adapter.applyUpdate(*left, updates[0]),
            "Invalid catalogs must block even previously decoded telemetry");
    std::string renamed(bridge.payload.begin(), bridge.payload.end());
    renamed.replace(renamed.find("hall/relay"), 10, "new/relay");
    require(
        catalog.update(report(bridge.topic, renamed)) &&
            !adapter.applyUpdate(*left, updates[0]) &&
            adapter.decodeTelemetry(both).empty() &&
            adapter.applyTelemetry(*right, report("zigbee2mqtt/new/relay",
                                                  R"({"state_l2":"OFF"})")) &&
            right->device().get(state) == false,
        "A new route must reject the old topic and queued updates");
    client.requireUnused();
}

void checkRetained(const Message &bridge) {
    test::ZigbeeClient client;
    Zigbee2MqttCatalog catalog;
    require(catalog.update(bridge), "Expected a valid catalog");
    Zigbee2Mqtt adapter(client, catalog);
    auto lamp = makeDriver(adapter, catalog.candidates().front(), 7);
    auto &device = lamp->device();
    using namespace props::light;
    const std::string topic = "zigbee2mqtt/living_room/lamp";
    require(device.propertySource(State.key) == PropertySource::Initial,
            "A new capability must start with its catalog value");
    device.setProperty(Brightness.key, 50, PropertySource::Restored);
    require(adapter.applyTelemetry(*lamp, report(topic, R"({"state":"OFF"})")),
            "Even a live report equal to the default must be recorded");
    const auto cached = report(
        topic, R"({"state":"ON","brightness":0,"color":{"r":1,"g":2,"b":3}})",
        true);
    require(
        adapter.applyTelemetry(*lamp, cached) && device.get(Brightness) == 50 &&
            device.get(State) == false && device.get(Rgb) == Color{1, 2, 3} &&
            device.propertySource(Brightness.key) == PropertySource::Restored &&
            device.propertySource(State.key) == PropertySource::Current &&
            device.propertySource(Rgb.key) == PropertySource::Cached,
        "Only the untouched color may accept the retained report");
    require(adapter.applyTelemetry(*lamp, cached),
            "A repeated permitted value must still count as accepted");
    require(adapter.applyTelemetry(
                *lamp,
                report(topic,
                       R"({"brightness":191,"color":{"r":1,"g":2,"b":3}})")) &&
                !adapter.applyTelemetry(*lamp, cached) &&
                device.get(Brightness) == 75 && device.get(State) == false &&
                device.propertySource(Rgb.key) == PropertySource::Current,
            "Fresh readings must supersede restored and cached properties "
            "independently");
    client.requireUnused();
}
} // namespace

void checkZigbeeReports(const smart_home::mqtt::MqttMessage &bridge) {
    checkReportSequence(bridge);
    checkRoutes(bridge);
    checkRetained(bridge);
}
