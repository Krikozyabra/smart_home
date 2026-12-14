#include "TestUtil.h"
#include "discovery/Zigbee2MqttDiscoverySource.h"
#include "discovery/entities/DiscoveryError.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <type_traits>

namespace {
using namespace smart_home;

static_assert(std::is_constructible_v<Zigbee2MqttDiscoverySource,
                                      const Zigbee2MqttCatalog &>);
static_assert(!std::is_constructible_v<Zigbee2MqttDiscoverySource,
                                       Zigbee2MqttCatalog &&>);
static_assert(!std::is_constructible_v<Zigbee2MqttDiscoverySource,
                                       const Zigbee2MqttCatalog &&>);

constexpr std::string_view device_list = R"([
    {"ieee_address":"0x0000000000000002","friendly_name":"hall/relay",
     "type":"Router","supported":true,"interview_state":"SUCCESSFUL",
     "definition":{"exposes":[{"type":"switch","endpoint":"l2","features":[
          {"type":"binary","name":"state","property":"state_l2","access":7,
           "value_on":"ON","value_off":"OFF"}]}]}},
    {"ieee_address":"0x0000000000000001","friendly_name":"hall/sensor",
     "type":"EndDevice","supported":true,"interview_state":"SUCCESSFUL",
     "definition":{"exposes":[
          {"type":"numeric","name":"temperature","property":"temperature","access":1,"unit":"°C"},
          {"type":"numeric","name":"humidity","property":"humidity","access":1,"unit":"%"}]}}
])";

bool update(Zigbee2MqttCatalog &catalog, std::string_view payload) {
    return catalog.update({catalog.topics().bridgeDevicesTopic(),
                           {payload.begin(), payload.end()}});
}

} // namespace

void checkZigbeeDiscoverySource() {
    Zigbee2MqttConfig config;
    config.base_topic = "private/bridge";
    Zigbee2MqttCatalog catalog(config);
    Zigbee2MqttDiscoverySource source(catalog);
    IDeviceDiscoverySource &discovery = source;
    require(discovery.get_class_name() == "Zigbee2MqttDiscoverySource",
            "The source must provide a stable diagnostic name");
    expectException<DiscoveryScanError>([&] { discovery.scan(); });

    require(update(catalog, device_list),
            "The discovery test catalog must be accepted");
    const std::vector<DiscoveredDevice> expected{
        {"0x0000000000000001",
         "zigbee",
         "hall/sensor",
         {"humidity", "temperature"}},
        {"0x0000000000000002/ep/l2", "zigbee", "hall/relay l2", {"on_off"}},
    };
    const auto original = discovery.scan();
    require(original == expected,
            "Discovery must copy device metadata and sorted capability IDs");
    auto independent = discovery.scan();
    independent.front().default_name = "Local modification";
    independent.front().capability_ids.clear();
    require(discovery.scan() == expected,
            "Editing a returned copy must leave the source intact");

    require(!update(catalog, "private payload"),
            "A damaged catalog must be rejected");
    try {
        static_cast<void>(discovery.scan());
        throw std::runtime_error(
            "An invalid snapshot must not register stale candidates");
    } catch (const DiscoveryScanError &error) {
        const std::string_view message(error.what());
        require(message.find("private") == std::string_view::npos &&
                    message.find("hall/sensor") == std::string_view::npos &&
                    message.find("0x0000000000000001") ==
                        std::string_view::npos,
                "A discovery failure must exclude message content, topic, "
                "device name and address");
    }

    require(update(catalog, "[]") && discovery.scan().empty(),
            "A valid empty catalog must recover the source and clear the "
            "candidate list");
    require(original == expected,
            "A returned list must survive replacement of the catalog");
}
