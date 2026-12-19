#include "mqtt/MosquittoClient.h"
#include "MosquittoApi.h"
#include "MosquittoGlobal.h"
#include "ConnectionState.h"
#include "MessageQueue.h"
#include "OperationTracker.h"
#include "logging/Logging.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace smart_home::mqtt {
namespace {
using detail::OperationKind;
using detail::SubscriptionState;
using Failure = MqttConnectionFailure;
using State = MqttConnectionState;
using Status = MqttOperationStatus;

void checkSetup(int rc, const char* message) {
    if (rc != MOSQ_ERR_SUCCESS) throw MqttConnectionException(message, rc, Failure::Fatal);
}
Failure classifyTransportError(int rc) noexcept {
    switch (rc) {
    case MOSQ_ERR_NO_CONN:
    case MOSQ_ERR_CONN_REFUSED:
    case MOSQ_ERR_CONN_LOST:
    case MOSQ_ERR_ERRNO:
    case MOSQ_ERR_EAI:
    case MOSQ_ERR_LOOKUP:
    case MOSQ_ERR_KEEPALIVE:
    case MOSQ_ERR_TIMEOUT:
        return Failure::Temporary;
    default:
        return Failure::Fatal;
    }
}
void validQoS(MqttQoS qos) {
    if (static_cast<unsigned int>(qos) > 2)
        throw std::invalid_argument("Invalid MQTT QoS.");
}
std::string validTopic(std::string_view text, bool filter) {
    if (text.empty() || text.size() > 65535 || text.find('\0') != std::string_view::npos ||
        mosquitto_validate_utf8(text.data(), static_cast<int>(text.size())) != MOSQ_ERR_SUCCESS)
        throw std::invalid_argument("Invalid MQTT topic or filter.");
    std::string topic(text);
    const int rc = filter ? mosquitto_sub_topic_check(topic.c_str())
                          : mosquitto_pub_topic_check(topic.c_str());
    if (rc != MOSQ_ERR_SUCCESS) throw std::invalid_argument("Invalid MQTT topic or wildcard filter.");
    return topic;
}
void validTimeout(std::chrono::milliseconds timeout) {
    if (timeout.count() < 0) throw std::invalid_argument("Negative MQTT operation timeout.");
}
}

class MosquittoClient::Impl {
public:
    ~Impl() { stop(); }

    void connect(const MqttConfig& config) {
        config.validate();
        std::lock_guard<std::mutex> control(controlMutex_);
        if (transport_) throw std::logic_error("MQTT client is already started; disconnect first.");
        config_ = config;
        MqttConnectionId previousConnection;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = false;
            connack_ = 0;
            connection_.state = State::Connecting;
            connection_.failure = Failure::None;
            transportError_ = 0;
            previousConnection = connection_.id();
            operations_.reset(config.maxPendingOperations, config.maxSubscriptions,
                              config.maxPendingPublishBytes);
            desired_.clear();
            lastDropWarning_ = {};
            lastLossWarning_ = {};
        }
        queue_.reset(config.receiveQueueCapacity, config.receiveQueueBytes);
        try {
            transport_ = std::make_unique<Transport>(*this, config);
            int protocol = MQTT_PROTOCOL_V311;
            checkSetup(transport_->opts_set(MOSQ_OPT_PROTOCOL_VERSION, &protocol),
                       "Cannot set MQTT protocol version.");
            if (config.username)
                checkSetup(transport_->username_pw_set(config.username->c_str(),
                    config.password ? config.password->c_str() : nullptr),
                    "Cannot configure MQTT authentication.");
            if (config.tls) {
                const auto& tls = *config.tls;
                checkSetup(transport_->tls_set(tls.caFile.c_str(), nullptr,
                    tls.clientCertFile.empty() ? nullptr : tls.clientCertFile.c_str(),
                    tls.clientKeyFile.empty() ? nullptr : tls.clientKeyFile.c_str()),
                    "Cannot configure MQTT TLS certificates.");
                checkSetup(transport_->tls_opts_set(tls.verifyPeer ? 1 : 0, "tlsv1.2", nullptr),
                      "Cannot configure MQTT TLS verification.");
                checkSetup(transport_->tls_insecure_set(!tls.verifyPeer),
                      "Cannot configure MQTT hostname verification.");
            }
            checkSetup(transport_->threaded_set(true), "Cannot configure MQTT network thread.");
            worker_ = std::thread([this, previousConnection] { networkLoop(previousConnection); });
            std::unique_lock<std::mutex> lock(mutex_);
            const bool completed = changed_.wait_for(lock, config.connectTimeout, [&] {
                return connection_.state == State::Connected || connection_.state == State::ConnectionFailed;
            });
            if (!completed)
                throw MqttConnectionException("MQTT connection timed out.", transportError_, Failure::Temporary);
            if (connection_.state != State::Connected) {
                if (connack_ != 0) throw MqttConnectionException(connack_);
                throw MqttConnectionException("MQTT connection failed.", transportError_, connection_.failure);
            }
        } catch (const MqttConnectionException& error) {
            stopLocked();
            std::lock_guard<std::mutex> lock(mutex_);
            connection_.state = State::ConnectionFailed;
            connection_.failure = error.failure();
            throw;
        } catch (...) {
            stopLocked();
            std::lock_guard<std::mutex> lock(mutex_);
            connection_.state = State::ConnectionFailed;
            connection_.failure = Failure::Fatal;
            throw;
        }
    }

    void stop() noexcept {
        std::lock_guard<std::mutex> control(controlMutex_);
        stopLocked();
    }
    MqttConnectionSnapshot snapshot() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return connection_.snapshot();
    }
    MqttSubscriptionSnapshot subscriptionSnapshot(std::string_view filter) const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = desired_.find(filter);
        return it == desired_.end() || !it->second.qos
            ? MqttSubscriptionSnapshot{connection_.id(), {}}
            : it->second.snapshot;
    }
    MqttDeliveryToken publish(std::string_view text, const std::vector<std::uint8_t>& payload,
                             MqttQoS qos, bool retain, std::optional<MqttConnectionId> expected = {}) {
        validQoS(qos);
        const auto topic = validTopic(text, false);
        std::lock_guard<std::mutex> control(controlMutex_);
        std::lock_guard<std::mutex> submission(submissionMutex_);
        if (payload.size() > config_.maxPayloadBytes)
            throw std::invalid_argument("MQTT payload exceeds configured limit.");
        return submit(OperationKind::Publish, payload.size(), false, expected, nullptr, {}, [&](int* mid) {
            return transport_->publish(mid, topic.c_str(), static_cast<int>(payload.size()),
                payload.empty() ? nullptr : payload.data(), static_cast<int>(qos), retain);
        });
    }
    MqttDeliveryToken subscription(std::string_view text, std::optional<MqttQoS> qos,
                                   std::optional<MqttConnectionId> expected = {}) {
        if (qos) validQoS(*qos);
        const auto filter = validTopic(text, true);
        std::lock_guard<std::mutex> control(controlMutex_);
        std::lock_guard<std::mutex> submission(submissionMutex_);
        SubscriptionState* entry;
        bool created = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            requireConnected(expected);
            auto it = desired_.find(filter);
            if (it == desired_.end() && desired_.size() >= config_.maxSubscriptions)
                throw MqttException("MQTT subscription filter limit exceeded.");
            auto result = desired_.try_emplace(filter);
            entry = &result.first->second;
            created = result.second;
        }
        try {
            return submitSubscription(filter, *entry, qos, false, expected);
        } catch (...) {
            if (created) {
                std::lock_guard<std::mutex> lock(mutex_);
                desired_.erase(filter);
            }
            throw;
        }
    }
    MqttOperationResult wait(MqttDeliveryToken token, std::chrono::milliseconds timeout) {
        validTimeout(timeout);
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait_for(lock, timeout, [&] {
            return operations_.peek(token).status != Status::Pending;
        });
        return operations_.take(token);
    }
    detail::MessageQueue& queue() noexcept { return queue_; }
    const detail::MessageQueue& queue() const noexcept { return queue_; }

private:
    class Transport final : public mosqpp::mosquittopp {
    public:
        Transport(Impl& owner, const MqttConfig& config)
            : mosqpp::mosquittopp(config.clientId.empty() ? nullptr : config.clientId.c_str(),
                                config.cleanSession), owner_(owner) {}
        void on_connect(int rc) override {
            owner_.callback([&] { owner_.connected(rc); });
        }
        void on_disconnect(int rc) override {
            owner_.callback([&] { owner_.disconnected(rc); });
        }
        void on_publish(int mid) override {
            owner_.callback([&] { owner_.acknowledge(OperationKind::Publish, mid, {Status::Completed, -1}); });
        }
        void on_subscribe(int mid, int count, const int* granted) override {
            owner_.callback([&] {
                const bool ok = count == 1 && granted && granted[0] >= 0 && granted[0] <= 2;
                owner_.acknowledge(OperationKind::Subscribe, mid,
                    {ok ? Status::Completed : Status::Rejected, ok ? granted[0] : -1});
            });
        }
        void on_unsubscribe(int mid) override {
            owner_.callback([&] { owner_.acknowledge(OperationKind::Unsubscribe, mid, {Status::Completed, -1}); });
        }
        void on_message(const mosquitto_message* message) override {
            // Keep allocation failures inside the callback boundary. Empty payloads
            // have a null pointer; never perform pointer arithmetic on that pointer.
            try { owner_.received(message); }
            catch (...) { owner_.queue_.recordDrop(); owner_.warnDrop(); }
        }
    private:
        Impl& owner_;
    };

    template<class F> void callback(F&& action) noexcept {
        try { action(); }
        catch (...) { failLocal(); }
    }
    void requireConnected(std::optional<MqttConnectionId> expected) const {
        if (stopping_ || connection_.state != State::Connected)
            throw MqttException("MQTT client is not connected.");
        if (expected && *expected != connection_.id())
            throw MqttException("MQTT connection changed before the operation.");
    }
    template<class F> MqttDeliveryToken submit(OperationKind kind, std::size_t bytes,
        bool restoring, std::optional<MqttConnectionId> expected, SubscriptionState* subscription,
        std::optional<MqttQoS> qos, F&& send) {
        MqttDeliveryToken token;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!restoring) requireConnected(expected);
            else if (stopping_ || connection_.state != State::Connecting)
                throw MqttException("MQTT restoration was stopped.");
            token = operations_.begin(kind, bytes, restoring);
        }
        int mid = 0;
        // No client lock crosses this call: an ACK can run synchronously or race
        // its return on another thread. OperationTracker stages early ACKs.
        const int rc = send(&mid);
        std::lock_guard<std::mutex> lock(mutex_);
        if (rc != MOSQ_ERR_SUCCESS) {
            operations_.abort(token);
            throw MqttException("Cannot submit MQTT operation.", rc);
        }
        SubscriptionState previous;
        if (subscription) {
            previous = *subscription;
            const auto result = operations_.peek(token);
            *subscription = {qos, token, {connection_.id(), result}};
        }
        try { operations_.registerMid(token, mid, qos ? subscription : nullptr); }
        catch (...) {
            if (subscription) *subscription = previous;
            operations_.abort(token);
            throw;
        }
        changed_.notify_all();
        return token;
    }
    MqttDeliveryToken submitSubscription(const std::string& filter, SubscriptionState& entry,
        std::optional<MqttQoS> qos, bool restoring, std::optional<MqttConnectionId> expected = {}) {
        return submit(qos ? OperationKind::Subscribe : OperationKind::Unsubscribe,
            0, restoring, expected, &entry, qos, [&](int* mid) {
                return qos ? transport_->subscribe(mid, filter.c_str(), static_cast<int>(*qos))
                           : transport_->unsubscribe(mid, filter.c_str());
            });
    }
    void acknowledge(OperationKind kind, int mid, MqttOperationResult result) {
        std::lock_guard<std::mutex> lock(mutex_);
        operations_.acknowledge(kind, mid, result);
        changed_.notify_all();
    }
    void connected(int rc) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) return;
            connack_ = rc;
            if (rc != 0) {
                if (rc == 3) transportError_ = MOSQ_ERR_CONN_REFUSED;
                else failLocked(Failure::Fatal);
                return;
            }
            connection_.acceptConnack();
        }
        // Public requests can only modify the set of filters while Connected.
        // The network worker has already passed the submission barrier.
        for (auto& [filter, entry] : desired_) {
            try { submitSubscription(filter, entry, entry.qos, true); }
            catch (const MqttException& error) {
                if (classifyTransportError(error.errorCode()) != Failure::Temporary) throw;
                disconnected(error.errorCode());
                return;
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!stopping_) connection_.state = State::Connected;
            changed_.notify_all();
        }
        logging::log(logging::Level::Info, "Mqtt", "Connected to MQTT broker.");
    }
    void cancelSubscriptions() noexcept {
        for (auto& item : desired_)
            if (item.second.qos)
                item.second.snapshot = {connection_.id(), {Status::Cancelled, -1}};
    }
    void failLocked(Failure failure) noexcept {
        connection_.state = State::ConnectionFailed;
        connection_.failure = failure;
        operations_.cancel(true);
        cancelSubscriptions();
        changed_.notify_all();
    }
    void failLocal() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!stopping_) failLocked(Failure::Fatal);
    }
    void disconnected(int rc) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || connection_.state == State::ConnectionFailed) return;
        transportError_ = rc == MOSQ_ERR_SUCCESS ? MOSQ_ERR_NO_CONN : rc;
        connection_.state = State::Connecting;
        connection_.failure = Failure::Temporary;
        operations_.cancel(false);
        cancelSubscriptions();
        changed_.notify_all();
    }
    bool networkStopped() const noexcept { return stopping_ || connection_.state == State::ConnectionFailed; }
    void networkLoop(MqttConnectionId previousConnection) noexcept {
        const auto initialConnection = previousConnection;
        auto delay = std::chrono::seconds(config_.reconnectDelayInitial);
        const auto maxDelay = std::chrono::seconds(config_.reconnectDelayMax);
        bool first = true;
        try {
            while (true) {
                {
                    // Wait out a request accepted on the former socket. New requests
                    // see Connecting and reject until the worker receives CONNACK.
                    std::lock_guard<std::mutex> submission(submissionMutex_);
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (networkStopped()) break;
                    connack_ = 0;
                    transportError_ = 0;
                }
                int rc = first ? transport_->connect_async(config_.host.c_str(), config_.port,
                                    config_.keepaliveSeconds)
                               : transport_->reconnect_async();
                first = false;
                if (rc == MOSQ_ERR_SUCCESS || rc == MOSQ_ERR_CONN_PENDING) {
                    while (true) {
                        rc = transport_->loop(100, 1);
                        std::lock_guard<std::mutex> lock(mutex_);
                        if (networkStopped() || rc != MOSQ_ERR_SUCCESS) break;
                        if (transportError_ != 0) {
                            rc = transportError_;
                            break;
                        }
                    }
                }
                std::unique_lock<std::mutex> lock(mutex_);
                if (networkStopped()) break;
                transportError_ = rc;
                const auto failure = classifyTransportError(rc);
                if (failure == Failure::Fatal || connection_.id() == initialConnection) {
                    failLocked(failure);
                    break;
                }
                const bool connectionLost = connection_.id() != previousConnection;
                if (connectionLost) {
                    previousConnection = connection_.id();
                    delay = std::chrono::seconds(config_.reconnectDelayInitial);
                }
                connection_.state = State::Connecting;
                connection_.failure = failure;
                operations_.cancel(false);
                cancelSubscriptions();
                changed_.notify_all();
                const auto now = std::chrono::steady_clock::now();
                if (connectionLost && now - lastLossWarning_ >= std::chrono::seconds(5)) {
                    lastLossWarning_ = now;
                    lock.unlock();
                    logging::log(logging::Level::Warn, "Mqtt", "MQTT connection lost; reconnecting.");
                    lock.lock();
                }
                changed_.wait_for(lock, delay, [&] { return networkStopped(); });
                delay = std::min(delay * 2, maxDelay);
            }
        } catch (...) { failLocal(); }
        queue_.stop();
        if (transport_->disconnect() == MOSQ_ERR_SUCCESS) transport_->loop(0, 1);
    }
    void received(const mosquitto_message* message) {
        MqttMessage copy;
        copy.received_at = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_ || !connection_.tag(copy)) return;
        }
        if (!message || !message->topic || message->payloadlen < 0 ||
            static_cast<std::size_t>(message->payloadlen) > config_.maxPayloadBytes ||
            (message->payloadlen && !message->payload)) {
            queue_.recordDrop();
            warnDrop();
            return;
        }
        copy.topic = message->topic;
        copy.qos = static_cast<MqttQoS>(message->qos);
        copy.retain = message->retain;
        if (message->payloadlen > 0) {
            const auto* bytes = static_cast<const std::uint8_t*>(message->payload);
            copy.payload.assign(bytes, bytes + message->payloadlen);
        }
        if (!queue_.push(std::move(copy))) warnDrop();
    }
    void warnDrop() noexcept {
        const auto now = std::chrono::steady_clock::now();
        bool warn = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (now - lastDropWarning_ >= std::chrono::seconds(5)) {
                lastDropWarning_ = now;
                warn = true;
            }
        }
        if (warn) logging::log(logging::Level::Warn, "Mqtt", "Incoming MQTT message dropped by receive limits.");
    }
    void stopLocked() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
            connection_.state = State::Disconnecting;
            operations_.cancel(true);
            cancelSubscriptions();
            changed_.notify_all();
        }
        queue_.stop();
        if (worker_.joinable()) worker_.join();
        transport_.reset();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            connection_.state = State::Disconnected;
            connection_.failure = Failure::None;
            changed_.notify_all();
        }
    }

    // Construction/destruction order is intentional: runtime before Transport,
    // and Transport is destroyed (including its base) before runtime cleanup.
    detail::MosquittoGlobal runtime_;
    mutable std::mutex mutex_;
    std::mutex controlMutex_;
    std::mutex submissionMutex_;
    std::condition_variable changed_;
    detail::ConnectionState connection_;
    bool stopping_ = true;
    int connack_ = 0;
    int transportError_ = 0;
    MqttConfig config_;
    detail::MessageQueue queue_;
    detail::OperationTracker operations_;
    // nullopt is an unsubscribe intent, replayed even for a persistent session.
    std::map<std::string, SubscriptionState, std::less<>> desired_;
    std::chrono::steady_clock::time_point lastDropWarning_{};
    std::chrono::steady_clock::time_point lastLossWarning_{};
    std::unique_ptr<Transport> transport_;
    std::thread worker_;
};

MosquittoClient::MosquittoClient() : impl_(std::make_unique<Impl>()) {}
MosquittoClient::~MosquittoClient() = default;
MosquittoClient::MosquittoClient(MosquittoClient&& other) noexcept = default;
MosquittoClient& MosquittoClient::operator=(MosquittoClient&& other) noexcept = default;

void MosquittoClient::connect(const MqttConfig& config) {
    if (!impl_) impl_ = std::make_unique<Impl>();
    impl_->connect(config);
}
void MosquittoClient::disconnect() noexcept { if (impl_) impl_->stop(); }
MqttConnectionState MosquittoClient::state() const noexcept {
    return connectionSnapshot().state;
}
bool MosquittoClient::isConnected() const noexcept { return state() == State::Connected; }
MqttConnectionSnapshot MosquittoClient::connectionSnapshot() const noexcept {
    return impl_ ? impl_->snapshot() : MqttConnectionSnapshot{};
}
MqttSubscriptionSnapshot MosquittoClient::subscriptionSnapshot(std::string_view filter) const noexcept {
    return impl_ ? impl_->subscriptionSnapshot(filter) : MqttSubscriptionSnapshot{};
}
MqttDeliveryToken MosquittoClient::publish(std::string_view topic,
    const std::vector<std::uint8_t>& payload, MqttQoS qos, bool retain) {
    if (!impl_) throw MqttException("MQTT client was moved from.");
    return impl_->publish(topic, payload, qos, retain);
}
MqttDeliveryToken MosquittoClient::publishInConnection(MqttConnectionId connectionId,
    std::string_view topic, const std::vector<std::uint8_t>& payload, MqttQoS qos, bool retain) {
    if (!impl_) throw MqttException("MQTT client was moved from.");
    return impl_->publish(topic, payload, qos, retain, connectionId);
}
MqttDeliveryToken MosquittoClient::subscribe(std::string_view filter, MqttQoS qos) {
    if (!impl_) throw MqttException("MQTT client was moved from.");
    return impl_->subscription(filter, qos);
}
MqttDeliveryToken MosquittoClient::subscribeInConnection(MqttConnectionId connectionId,
    std::string_view filter, MqttQoS qos) {
    if (!impl_) throw MqttException("MQTT client was moved from.");
    return impl_->subscription(filter, qos, connectionId);
}
MqttDeliveryToken MosquittoClient::unsubscribe(std::string_view filter) {
    if (!impl_) throw MqttException("MQTT client was moved from.");
    return impl_->subscription(filter, std::nullopt);
}
bool MosquittoClient::tryRead(MqttMessage& message) { return readFor(std::chrono::milliseconds(0), message); }
std::size_t MosquittoClient::discardQueuedMessages() noexcept {
    return impl_ ? impl_->queue().discard() : 0;
}
bool MosquittoClient::readFor(std::chrono::milliseconds timeout, MqttMessage& message) {
    validTimeout(timeout);
    return impl_ && impl_->queue().readFor(timeout, message);
}
MqttOperationResult MosquittoClient::waitForOperation(MqttDeliveryToken token,
    std::chrono::milliseconds timeout) {
    validTimeout(timeout);
    return impl_ ? impl_->wait(token, timeout) : MqttOperationResult{};
}
bool MosquittoClient::waitForDelivery(MqttDeliveryToken token, std::chrono::milliseconds timeout) {
    return waitForOperation(token, timeout).status == Status::Completed;
}
std::uint64_t MosquittoClient::droppedMessages() const noexcept {
    return impl_ ? impl_->queue().dropped() : 0;
}

} // namespace smart_home::mqtt
