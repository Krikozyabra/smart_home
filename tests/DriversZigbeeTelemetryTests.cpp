#include "DriversZigbeeClient.h"
#include "TestUtil.h"
#include "devices/PropertyTags.h"
#include "drivers/UniversalDeviceDriver.h"
#include "drivers/Zigbee2Mqtt.h"
#include "drivers/Zigbee2MqttCatalog.h"

#include <memory>
#include <string>
#include <string_view>

namespace {
using namespace smart_home;

constexpr std::string_view catalog_payload = R"([{
    "ieee_address":"0x000000000000000a","friendly_name":"test/panel",
    "type":"Router","supported":true,"interview_state":"SUCCESSFUL",
    "definition":{"exposes":[
        {"type":"light","features":[
            {"type":"composite","name":"panel","property":"lamp.panel","features":[
                {"type":"binary","name":"state","property":"relay","access":1,"value_on":"ON","value_off":"OFF"},
                {"type":"numeric","name":"brightness","property":"level\"pct","access":1,"value_min":0,"value_max":254,"value_step":1},
                {"type":"composite","name":"color_xy","property":"palette","access":1,"features":[
                    {"type":"numeric","name":"x","property":"cie.x","access":1,"value_max":0.6},
                    {"type":"numeric","name":"y","property":"cie-y","access":1}
                ]},
                {"type":"composite","name":"color_hs","property":"palette","access":1,"features":[
                    {"type":"numeric","name":"hue","property":"hue-deg","access":1,"value_min":0,"value_max":300,"value_step":60},
                    {"type":"numeric","name":"saturation","property":"sat.pct","access":1}
                ]}
            ]}
        ]},
        {"type":"composite","name":"environment","property":"air.data","features":[
            {"type":"numeric","name":"temperature","property":"T\\room","access":1,"unit":"°C","value_min":-9.75,"value_max":15.25,"value_step":0.5},
            {"type":"numeric","name":"humidity","property":"relative","access":1,"unit":"%","value_step":0.1}
        ]},
        {"type":"numeric","name":"battery","property":"charge.pct","access":1,"unit":"%","value_max":90},
        {"type":"numeric","name":"power","property":"grid.draw","access":1,"unit":"W","value_max":100},
        {"type":"binary","name":"occupancy","property":"someone","access":1,"value_on":true,"value_off":false},
        {"type":"binary","name":"contact","property":"seal","access":1,"value_on":false,"value_off":true}
    ]}
}])";

class TelemetryFixture {
  public:
    TelemetryFixture() : adapter_(client, catalog_) {
        require(
            catalog_.update({"zigbee2mqtt/bridge/devices",
                             {catalog_payload.begin(), catalog_payload.end()}}),
            "The catalog must accept the synthetic panel");
        driver_ =
            adapter_.creator()({37, "0x000000000000000a", "zigbee", "Panel"});
        require(driver_ != nullptr, "The Zigbee creator must return a driver");
        auto &driver = dynamic_cast<UniversalDeviceDriver &>(*driver_);
        for (const auto *capability :
             {"on_off", "brightness", "color", "temperature", "humidity",
              "battery", "power", "presence", "contact"})
            driver.addCapability(capability);
    }

    bool report(std::string_view payload) {
        return adapter_.applyTelemetry(
            *driver_,
            {"zigbee2mqtt/test/panel", {payload.begin(), payload.end()}});
    }

    Device &device() { return driver_->device(); }

    test::ZigbeeClient client;

  private:
    Zigbee2MqttCatalog catalog_;
    Zigbee2Mqtt adapter_;
    std::unique_ptr<IDeviceDriver> driver_;
};

void checkLight(TelemetryFixture &panel) {
    auto &device = panel.device();
    using props::light::Brightness;
    using props::light::State;

    require(panel.report(R"({"lamp.panel":{"relay":"ON","level\"pct":0}})") &&
                device.get(State) == true && device.get(Brightness) == 0,
            "ON and minimum brightness must be read from their exact paths");
    require(
        panel.report(R"({"lamp.panel":{"relay":"OFF","level\"pct":191}})") &&
            device.get(State) == false && device.get(Brightness) == 75,
        "OFF and intermediate brightness must update the same properties");
    require(!panel.report(
                R"({"lamp":{"panel":{"level\"pct":0}},"brightness":3})") &&
                device.get(Brightness) == 75,
            "A dotted key must not be split or replaced by a conventional key");
    require(panel.report(R"({"lamp.panel":{"level\"pct":254}})") &&
                device.get(Brightness) == 100,
            "Maximum standard Zigbee brightness must convert to 100 percent");
    const auto before = device.getProperties();
    const auto full = R"({"lamp.panel":{"level\"pct":255}})";
    require(panel.report(full) && panel.report(full) &&
                device.getProperties() == before,
            "Brightness 255 and repeated equal reports must count as accepted");
    for (const auto *payload : {R"({"lamp.panel":{"level\"pct":256}})",
                                R"({"lamp.panel":{"level\"pct":-1}})",
                                R"({"lamp.panel":{"level\"pct":83.5}})"})
        require(!panel.report(payload) && device.getProperties() == before,
                "Invalid brightness must preserve the previous reading");
}

void checkColor(TelemetryFixture &panel) {
    using props::light::Rgb;
    auto &device = panel.device();
    require(
        panel.report(R"({"lamp.panel":{"palette":{"r":12,"g":34,"b":56}}})") &&
            device.get(Rgb) == Color{12, 34, 56},
        "RGB telemetry must retain all three channels");

    const auto mixed = R"(,"lamp.panel":{"palette":{"r":20,"g":40,"b":60,
        "cie.x":0.30,"cie-y":0.60,"hue-deg":240,"sat.pct":100}}})";
    require(
        panel.report(std::string(R"({"color_mode":"hs")") + mixed) &&
            device.get(Rgb) == Color{0, 0, 255},
        "Explicit HS must select the matching custom fields before XY and RGB");
    require(
        panel.report(std::string(R"({"color_mode":"xy")") + mixed) &&
            device.get(Rgb) == Color{0, 255, 0},
        "Explicit XY must select the matching custom fields before HS and RGB");

    const auto before = device.getProperties();
    for (
        const auto *payload :
        {R"({"color_mode":"hs","lamp.panel":{"palette":{"hue-deg":210,"sat.pct":100}}})",
         R"({"color_mode":"xy","lamp.panel":{"palette":{"cie.x":0.64,"cie-y":0.33}}})",
         R"({"color_mode":"xy","lamp.panel":{"palette":{"cie.x":0.55,"cie-y":0.55}}})",
         R"({"lamp.panel":{"palette":{"r":256,"g":34,"b":56}}})"})
        require(!panel.report(payload) && device.getProperties() == before,
                "Invalid geometry, RGB range, or catalog component limits must "
                "preserve color");
}

void checkSensors(TelemetryFixture &panel) {
    auto &device = panel.device();
    using namespace props;
    const auto sensors = [&] {
        return device.get(climate::Temperature) == -1.25 &&
               device.get(climate::Humidity) == 42.3 &&
               device.get(security::Battery) == 82 &&
               device.get(power::PowerWatts) == 12.75;
    };

    require(panel.report(R"({"air.data":{"T\\room":-1.25,"relative":42.3},
          "charge.pct":81.6,"grid.draw":12.75,"someone":true,"seal":false})") &&
                sensors() && device.get(security::Presence) == true &&
                device.get(security::Contact) == true,
            "Sensors must report Celsius, percent, watts, rounded battery and "
            "inverted contact");
    require(panel.report(R"({"air.data":{"T\\room":-1.0,"relative":"20.1"},
          "charge.pct":90.4,"grid.draw":100.5,"someone":false,"seal":true})") &&
                sensors() && device.get(security::Presence) == false &&
                device.get(security::Contact) == false,
            "Valid boolean fields must apply despite invalid sibling type, "
            "range or step");
    require(!panel.report(R"({"air.data":{"T\\room":15.75,"relative":100.1},
          "someone":"true","seal":0})") &&
                sensors() && device.get(security::Presence) == false &&
                device.get(security::Contact) == false,
            "A report without any usable field must preserve all readings");
}
} // namespace

void checkZigbeeTelemetry() {
    TelemetryFixture panel;
    checkLight(panel);
    checkColor(panel);
    checkSensors(panel);
    panel.client.requireUnused();
}
