#pragma once

#include "actions/BuiltinActions.h"
#include "actions/MqttActions.h"
#include "mqtt/interfaces/IMqttClient.h"

#include <ctime>
#include <functional>
#include <memory>

namespace smart_home::actions::detail {

using Clock = std::function<std::time_t()>;
using MqttClientFactory = std::function<std::unique_ptr<mqtt::IMqttClient>()>;

void registerBuiltinActions(ActionRegistry &registry, const Clock &now);
void registerMqttActions(ActionRegistry &registry,
                         const MqttActionConfig &config,
                         const MqttClientFactory &makeClient);

} // namespace smart_home::actions::detail
