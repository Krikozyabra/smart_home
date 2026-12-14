#pragma once

#include "mqtt/MqttErrors.h"

#include <limits>

namespace smart_home::mqtt::detail {

// Все обращения, включая пометку сообщения, защищает мьютекс клиента.
// Состояние подключения может повториться между двумя наблюдениями, номер — нет.
class ConnectionState {
public:
    MqttConnectionState state = MqttConnectionState::Disconnected;
    MqttConnectionFailure failure = MqttConnectionFailure::None;

    void acceptConnack() {
        if (id_ == std::numeric_limits<MqttConnectionId>::max())
            throw MqttException("MQTT connection number space exhausted.");
        ++id_;
        failure = MqttConnectionFailure::None;
        // Connected выставляет клиент после восстановления фильтров.
    }
    MqttConnectionId id() const noexcept { return id_; }
    MqttConnectionSnapshot snapshot() const noexcept { return {state, id_, failure}; }
    bool tag(MqttMessage& message) const noexcept {
        if (state != MqttConnectionState::Connected) return false;
        message.connectionId = id_;
        return true;
    }
private:
    MqttConnectionId id_ = 0;
};

} // namespace smart_home::mqtt::detail
