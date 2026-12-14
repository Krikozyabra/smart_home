#pragma once

#include "devices/types/Value.h"

#include <optional>
#include <string>

struct json_object;

namespace smart_home {
struct Zigbee2MqttBinding;
}

namespace smart_home::zigbee2mqtt {

// Читает одно свойство из готового JSON. Без привязки используются поля
// ручного режима. Проверку значения по CapabilityCatalog выполняет вызывающий
// код.
std::optional<Value> decode(const std::string &id, json_object *root,
                            const Zigbee2MqttBinding *binding);

} // namespace smart_home::zigbee2mqtt
