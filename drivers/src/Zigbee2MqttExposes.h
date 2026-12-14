#pragma once

#include "drivers/Zigbee2MqttCatalog.h"

struct json_object;

namespace smart_home::zigbee2mqtt {

// По endpoint, затем по ID возможности. Пустой endpoint означает общие поля.
using Channels =
    std::map<std::string, std::map<std::string, Zigbee2MqttBinding>>;
Channels extractChannels(json_object *exposes);

} // namespace smart_home::zigbee2mqtt
