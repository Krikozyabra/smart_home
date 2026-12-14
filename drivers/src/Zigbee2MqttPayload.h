#pragma once

#include "devices/types/Value.h"

#include <string>

namespace smart_home {
struct Zigbee2MqttBinding;
}

namespace smart_home::zigbee2mqtt {

// Значение и права проверяет вызывающий код. Без привязки используются
// фиксированные поля ручного режима.
std::string setPayload(const std::string &capability_id, const Value &value,
                       const Zigbee2MqttBinding *binding);

std::string getPayload(const Zigbee2MqttBinding &binding);

} // namespace smart_home::zigbee2mqtt
