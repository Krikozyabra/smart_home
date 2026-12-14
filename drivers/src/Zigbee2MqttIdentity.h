#pragma once

#include "drivers/Zigbee2MqttConfig.h"

#include <string>
#include <string_view>

namespace smart_home::zigbee2mqtt {

// Возвращает пустую строку для некорректного IEEE.
std::string normalizeIeee(std::string_view address);
std::string channelKey(const std::string &ieee, std::string_view endpoint);
bool isCanonicalKey(std::string_view key);
bool isManualKey(std::string_view key);
void validateLegacyBindings(const Zigbee2MqttConfig &config);

} // namespace smart_home::zigbee2mqtt
