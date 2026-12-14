#pragma once

#include "TestUtil.h"
#include "mqtt/interfaces/IMqttClient.h"

#include <map>
#include <optional>
#include <vector>

namespace smart_home::test {

// Управляемое подтверждение публикаций. Терминальный результат, как у
// MosquittoClient, освобождает слот только после чтения.
class ZigbeeClient : public mqtt::IMqttClient {
  public:
    bool connected = true;
    std::size_t limit = 256;
    std::vector<mqtt::MqttMessage> publications;
    std::vector<mqtt::MqttDeliveryToken> waits;
    std::map<mqtt::MqttDeliveryToken, mqtt::MqttOperationStatus> operations;
    std::optional<mqtt::MqttDeliveryToken> fail_wait;

    void connect(const mqtt::MqttConfig &) override { recordCall(__func__); }
    void disconnect() noexcept override { recordCall(__func__); }

    bool isConnected() const noexcept override {
        recordCall(__func__);
        return connected;
    }

    mqtt::MqttConnectionState state() const noexcept override {
        recordCall(__func__);
        return connected ? mqtt::MqttConnectionState::Connected
                         : mqtt::MqttConnectionState::Disconnected;
    }

    mqtt::MqttDeliveryToken publish(std::string_view topic,
                                    const std::vector<std::uint8_t> &payload,
                                    mqtt::MqttQoS qos, bool retain) override {
        recordCall(__func__);
        if (!connected)
            throw mqtt::MqttException("Disconnected", 1);
        if (operations.size() >= limit)
            throw mqtt::MqttException("Pending operation limit", 2);
        publications.push_back({std::string(topic), payload, qos, retain});
        const auto token = publications.size();
        operations.emplace(token, mqtt::MqttOperationStatus::Pending);
        return token;
    }

    mqtt::MqttOperationResult
    waitForOperation(mqtt::MqttDeliveryToken token,
                     std::chrono::milliseconds timeout) override {
        recordCall(__func__);
        require(timeout.count() == 0, "Polling must never wait for PUBACK");
        waits.push_back(token);
        if (fail_wait == token)
            throw mqtt::MqttException("Polling failed", 3);
        const auto found = operations.find(token);
        if (found == operations.end())
            return {};
        const auto status = found->second;
        if (status != mqtt::MqttOperationStatus::Pending)
            operations.erase(found);
        return {status};
    }

    void requireUnused() const {
        require(first_call_.empty(),
                "Unexpected MQTT client call: " + std::string(first_call_));
    }

    mqtt::MqttDeliveryToken subscribe(std::string_view,
                                      mqtt::MqttQoS) override {
        recordCall(__func__);
        throw std::logic_error("Unexpected subscription");
    }
    mqtt::MqttDeliveryToken unsubscribe(std::string_view) override {
        recordCall(__func__);
        throw std::logic_error("Unexpected unsubscription");
    }
    bool tryRead(mqtt::MqttMessage &) override {
        recordCall(__func__);
        throw std::logic_error("Unexpected read");
    }
    bool readFor(std::chrono::milliseconds, mqtt::MqttMessage &) override {
        recordCall(__func__);
        throw std::logic_error("Unexpected blocking read");
    }
    bool waitForDelivery(mqtt::MqttDeliveryToken,
                         std::chrono::milliseconds) override {
        recordCall(__func__);
        throw std::logic_error("Expected waitForOperation");
    }
    std::uint64_t droppedMessages() const noexcept override {
        recordCall(__func__);
        return 0;
    }

  private:
    void recordCall(std::string_view name) const noexcept {
        if (first_call_.empty())
            first_call_ = name;
    }
    mutable std::string_view first_call_;
};

} // namespace smart_home::test
