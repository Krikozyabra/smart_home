#include "ZigbeeRuntime.h"
#include "DeviceController.h"
#include "logging/Logging.h"

#include <algorithm>
#include <utility>

namespace smart_home::runtime {
using namespace std::chrono_literals;
using mqtt::MqttConnectionFailure;
using mqtt::MqttConnectionState;
using Kind = Zigbee2MqttTopicKind;
using Level = logging::Level;

namespace {
// Штатный logger уже выводит запись в stderr. При выключенном уровне
// диагностику состояния моста всё равно должен увидеть оператор консоли.
void diagnose(cli::ICliOutputSink &output, Level level,
              std::string_view message, logging::Context context = {}) {
    if (logging::enabled(level))
        logging::log(level, "ZigbeeRuntime", message, context);
    else
        output.writeError(message);
}

std::size_t sizeOf(const mqtt::MqttMessage &msg) {
    return msg.topic.size() + msg.payload.size();
}

Zigbee2MqttCatalog makeCatalog(const std::optional<ZigbeeSettings> &settings,
                               const std::vector<DeviceRecord> &inventory) {
    if (!settings)
        return Zigbee2MqttCatalog{};
    try {
        return Zigbee2MqttCatalog(settings->bridge, inventory);
    } catch (const std::invalid_argument &error) {
        throw ZigbeeConfigurationError(error.what());
    }
}
} // namespace

ZigbeeRuntime::ZigbeeRuntime(mqtt::IMqttClient &client,
                             const std::optional<ZigbeeSettings> &settings,
                             const std::vector<DeviceRecord> &inventory)
    : client_(client), enabled_(settings.has_value()),
      settings_(settings.value_or(ZigbeeSettings{})),
      catalog_(makeCatalog(settings, inventory)),
      adapter_(client, catalog_,
               [this](const auto &device) { return connectionFor(device); }),
      filter_(catalog_.topics().subscriptionFilter()),
      retry_seconds_(settings_.mqtt.reconnectDelayInitial) {}

ZigbeeRuntime::~ZigbeeRuntime() noexcept { shutdown(); }

void ZigbeeRuntime::warn(Time now, Output &output, std::string_view message,
                         logging::Context context) {
    // Ключами служат только константные строки диагностики, без входных данных.
    auto &next = warnings_[message];
    if (now < next)
        return;
    next = now + 5s;
    diagnose(output, Level::Warn, message, context);
}

void ZigbeeRuntime::start() {
    if (enabled_ && !stopped_)
        connectAsync();
}

void ZigbeeRuntime::connectAsync() {
    connecting_ = std::async(std::launch::async, [this] {
        try {
            client_.connect(settings_.mqtt);
            return MqttConnectionFailure::None;
        } catch (const mqtt::MqttConnectionException &error) {
            return error.failure();
        } catch (const mqtt::MqttException &) {
            return client_.connectionSnapshot().failure ==
                           MqttConnectionFailure::Fatal
                       ? MqttConnectionFailure::Fatal
                       : MqttConnectionFailure::Temporary;
        } catch (...) {
            return MqttConnectionFailure::Fatal;
        }
    });
}

bool ZigbeeRuntime::connected(Time now, Output &output) {
    if (failed_)
        return false;
    if (retry_) {
        if (now >= retry_at_) {
            connectAsync();
            retry_ = false;
        }
        return false;
    }
    if (connecting_.valid()) {
        if (connecting_.wait_for(0ms) != std::future_status::ready)
            return false;
        const auto failure = connecting_.get();
        if (failure == MqttConnectionFailure::Temporary) {
            retry_ = true;
            retry_at_ = now + std::chrono::seconds(retry_seconds_);
            retry_seconds_ =
                std::min(retry_seconds_ * 2, settings_.mqtt.reconnectDelayMax);
            warn(now, output, "Zigbee: broker unavailable, retry scheduled.");
            return false;
        }
        failed_ = failure == MqttConnectionFailure::Fatal;
    }

    const auto snapshot = client_.connectionSnapshot();
    if (failed_ || snapshot.failure == MqttConnectionFailure::Fatal) {
        failed_ = true;
        invalidate(now);
        constexpr auto message =
            "Zigbee: MQTT connection refused or TLS failure, retries stopped.";
        diagnose(output, Level::Error, message);
        return false;
    }
    const auto id = snapshot.state == MqttConnectionState::Connected
                        ? snapshot.connectionId
                        : 0;
    if (id != connection_) {
        invalidate(now);
        connection_ = id;
        subscribed_ = rejected_ = refresh_ = false;
        subscribe_at_ = now;
        if (!id)
            output.writeError("Zigbee: MQTT connection lost.");
    }
    return id != 0;
}

void ZigbeeRuntime::collect(Output &output, Time now) {
    if (subscription_ &&
        client_.waitForOperation(*subscription_, 0ms).status != Status::Pending)
        subscription_.reset();
    for (const auto &result : adapter_.pollCompletions()) {
        if (result.status == Status::Completed)
            continue;
        const auto operation =
            result.capability_id +
            (result.operation == Zigbee2MqttOperation::Set ? ".set" : ".get");
        diagnose(output, Level::Error,
                 "Zigbee: device " + std::to_string(result.local_id) + " " +
                     operation + " publication not acknowledged.",
                 {result.local_id, operation});
    }
    const auto oldest = adapter_.oldestPending();
    if (oldest && now - *oldest >= settings_.mqtt.connectTimeout)
        warn(now, output,
             "Zigbee: waiting for MQTT publication acknowledgement.");
}

void ZigbeeRuntime::subscribe(Time now, Output &output) {
    const auto sub = client_.subscriptionSnapshot(filter_);
    const auto status =
        sub.connectionId == connection_ ? sub.result.status : Status::Unknown;
    if (status == Status::Rejected) {
        if (!rejected_)
            warn(now, output, "Zigbee: MQTT subscription rejected.");
        rejected_ = true;
        subscribed_ = false;
        return;
    }
    if (subscription_ || status == Status::Pending) {
        subscribed_ = false;
        return;
    }
    if (!refresh_ && status == Status::Completed) {
        if (!subscribed_ && sub.result.grantedQoS == 0)
            warn(now, output, "Zigbee: subscription QoS reduced to 0.");
        subscribed_ = true;
        return;
    }
    subscribed_ = false;
    if (now < subscribe_at_)
        return;
    subscribe_at_ = now + 1s;
    try {
        subscription_ = client_.subscribeInConnection(
            connection_, filter_, mqtt::MqttQoS::AtLeastOnce);
        refresh_ = false;
        wait_since_ = now;
    } catch (const mqtt::MqttException &) {
        warn(now, output, "Zigbee: subscription unavailable, retry scheduled.");
    }
}

void ZigbeeRuntime::invalidate(Time now) {
    adapter_.suspendRoutes();
    catalog_.reset();
    online_ = reconciled_ = ready_ = false;
    addresses_.clear();
    offline_.clear();
    departed_.clear();
    missing_.clear();
    pending_.clear();
    early_availability_.clear();
    bytes_ = 0;
    wait_since_ = now;
}

void ZigbeeRuntime::lost(Time now, Output &output) {
    const bool transport_loss = client_.droppedMessages() != drops_;
    invalidate(now);
    client_.discardQueuedMessages();
    drops_ = client_.droppedMessages();
    refresh_ = true;
    subscribed_ = false;
    constexpr auto message =
        "Zigbee: incoming messages lost, requesting a new catalog.";
    // Потери в транспортной очереди журналирует сам MQTT-клиент.
    if (transport_loss)
        output.writeError(message);
    else
        warn(now, output, message);
}

mqtt::MqttConnectionId
ZigbeeRuntime::connectionFor(const Zigbee2MqttCandidate &route) const {
    if (!ready_ || !subscribed_ || stopped_ ||
        offline_.count(route.ieee_address) ||
        departed_.count(route.ieee_address) ||
        client_.droppedMessages() != drops_)
        return 0;
    const auto current = client_.connectionSnapshot();
    return current.state == MqttConnectionState::Connected &&
                   current.connectionId == connection_
               ? connection_
               : 0;
}

void ZigbeeRuntime::replaceCatalog(const Message &message, Time now,
                                   Output &output) {
    const bool replacing = catalog_.state() == Zigbee2MqttCatalog::State::Ready;
    ready_ = reconciled_ = false;
    adapter_.suspendRoutes();
    if (!catalog_.update(message)) {
        // Отказ документа не меняет полученный статус моста и не разрешает
        // ручной scan по предыдущему снимку.
        pending_.clear();
        early_availability_.clear();
        bytes_ = 0;
        wait_since_ = now;
        warn(now, output, "Zigbee: invalid catalog, routes suspended.");
        return;
    }
    addresses_.clear();
    departed_.clear();
    std::set<Field> missing;
    std::set<std::string> offline;
    for (const auto &candidate : catalog_.candidates()) {
        addresses_[candidate.friendly_name] = candidate.ieee_address;
        if (offline_.count(candidate.ieee_address))
            offline.insert(candidate.ieee_address);
        const bool preserved = catalog_.preservesRoute(
            catalog_.topics().deviceTopics(candidate.friendly_name).state);
        for (const auto &[id, binding] : candidate.capabilities) {
            Field field{candidate.physical_id, id};
            if (binding.requestable && (!preserved || missing_.count(field)))
                missing.insert(std::move(field));
        }
    }
    missing_.swap(missing);
    offline_.swap(offline);
    for (const auto &status : early_availability_)
        availability(status);
    early_availability_.clear();
    bytes_ = 0;
    pending_.erase(
        std::remove_if(
            pending_.begin(), pending_.end(),
            [&](const Message &msg) {
                const auto name =
                    catalog_.topics().classify(msg.topic)->friendly_name;
                if (!addresses_.count(name) ||
                    (replacing && !catalog_.preservesRoute(msg.topic)))
                    return true;
                bytes_ += sizeOf(msg);
                return false;
            }),
        pending_.end());
    reconcile_at_ = now;
}

void ZigbeeRuntime::availability(const Message &message) {
    const auto topic = catalog_.topics().classify(message.topic);
    const auto it = addresses_.find(topic->friendly_name);
    const auto online = catalog_.online(message);
    if (it == addresses_.end() || !online)
        return;
    if (*online)
        offline_.erase(it->second);
    else
        offline_.insert(it->second);
}

void ZigbeeRuntime::receive(Message message, Time now, Output &output) {
    if (message.connectionId != connection_)
        return;
    const auto topic = catalog_.topics().classify(message.topic);
    if (!topic)
        return;
    switch (topic->kind) {
    case Kind::BridgeDevices:
        replaceCatalog(message, now, output);
        return;
    case Kind::BridgeState: {
        if (auto online = catalog_.online(message)) {
            if (*online)
                online_ = true;
            else {
                invalidate(now);
                warn(now, output, "Zigbee: bridge offline.");
            }
        }
        return;
    }
    case Kind::BridgeEvent:
        if (auto event = catalog_.deviceLeave(message)) {
            for (const auto &[name, ieee] : addresses_)
                if (event->ieee_address.empty() ? name == event->friendly_name
                                                : ieee == event->ieee_address)
                    departed_.insert(ieee);
        }
        return;
    case Kind::DeviceAvailability:
        if (catalog_.state() == Zigbee2MqttCatalog::State::Ready) {
            availability(message);
            return;
        }
        break;
    case Kind::DeviceState:
        if (catalog_.state() == Zigbee2MqttCatalog::State::Ready) {
            const auto it = addresses_.find(topic->friendly_name);
            if (it == addresses_.end() || departed_.count(it->second) ||
                offline_.count(it->second))
                return;
        }
        break;
    }
    if (message.payload.size() > settings_.bridge.max_state_bytes)
        return;
    if (pending_.size() + early_availability_.size() >=
            settings_.mqtt.receiveQueueCapacity ||
        sizeOf(message) > settings_.mqtt.receiveQueueBytes - bytes_) {
        lost(now, output);
        return;
    }
    bytes_ += sizeOf(message);
    if (topic->kind == Kind::DeviceAvailability)
        early_availability_.push_back(std::move(message));
    else
        pending_.push_back(std::move(message));
}

void ZigbeeRuntime::apply(DeviceController &devices, Output &output, Time now) {
    if (!subscribed_ || !online_ ||
        catalog_.state() != Zigbee2MqttCatalog::State::Ready)
        return;
    if (!reconciled_) {
        if (now < reconcile_at_ || !devices.reconcileZigbee(output))
            return;
        reconciled_ = true;
    }
    const auto current = client_.connectionSnapshot();
    if (current.state != MqttConnectionState::Connected ||
        current.connectionId != connection_ ||
        client_.droppedMessages() != drops_)
        return;
    if (!ready_) {
        ready_ = true;
        output.writeLine("Zigbee: ready, " +
                         std::to_string(catalog_.candidates().size()) +
                         " routes.");
    }
    if (pending_.empty())
        return;
    const auto count =
        std::min(settings_.bridge.messages_per_tick, pending_.size());
    // При отказе в резервировании возвращаем ту же порцию в начало FIFO.
    std::vector<Message> batch;
    batch.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        batch.push_back(std::move(pending_.front()));
        bytes_ -= sizeOf(batch.back());
        pending_.pop_front();
    }
    if (!devices.applyZigbee(batch, output, [&](const auto &update) {
            missing_.erase({update.physicalId(), update.capabilityId()});
        })) {
        for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
            bytes_ += sizeOf(*it);
            pending_.push_front(std::move(*it));
        }
    }
}

void ZigbeeRuntime::requestMissing(DeviceController &devices, Time now,
                                   Output &output) {
    if (!ready_ || !pending_.empty() || missing_.empty() || now < get_at_)
        return;
    get_at_ = now + 100ms;
    for (auto it = missing_.begin(); it != missing_.end(); ++it) {
        const auto *route = catalog_.find(it->first);
        const auto id = adapter_.activeDeviceId(it->first);
        if (!route || !id || !connectionFor(*route))
            continue;
        const std::string capability = it->second;
        missing_.erase(it);
        try {
            devices.requestZigbeeState(*id, capability);
        } catch (const std::exception &) {
            warn(now, output, "Zigbee: state request failed.",
                 {*id, capability + ".get"});
        }
        break;
    }
}

void ZigbeeRuntime::tick(DeviceController &devices, Output &output, Time now) {
    if (!enabled_ || stopped_)
        return;
    try {
        const bool active = connected(now, output);
        collect(output, now);
        if (!active)
            return;
        if (client_.droppedMessages() != drops_)
            lost(now, output);
        subscribe(now, output);
        for (std::size_t i = 0;
             !refresh_ && i < settings_.bridge.messages_per_tick; ++i) {
            Message message;
            if (!client_.tryRead(message))
                break;
            // Между чтением состояния и tryRead мог пройти весь reconnect.
            // Не теряем первый retained нового соединения.
            if (message.connectionId > connection_ && !connected(now, output))
                break;
            receive(std::move(message), now, output);
        }
        if (client_.droppedMessages() != drops_) {
            lost(now, output);
            return;
        }
        const auto current = client_.connectionSnapshot();
        if (current.state != MqttConnectionState::Connected ||
            current.connectionId != connection_)
            return;
        apply(devices, output, now);
        requestMissing(devices, now, output);
        if (!ready_ && !rejected_ &&
            now - wait_since_ >= settings_.mqtt.connectTimeout) {
            wait_since_ = now;
            if (!subscribed_)
                warn(now, output, "Zigbee: waiting for SUBACK.");
            else if (!online_)
                warn(now, output, "Zigbee: waiting for bridge online.");
            else if (catalog_.state() != Zigbee2MqttCatalog::State::Ready) {
                warn(now, output,
                     "Zigbee: waiting for catalog, refreshing subscription.");
                refresh_ = true;
            } else
                warn(now, output,
                     "Zigbee: waiting for catalog reconciliation.");
        }
    } catch (const std::exception &) {
        ready_ = reconciled_ = false;
        adapter_.suspendRoutes();
        reconcile_at_ = now + 1s;
        warn(now, output, "Zigbee: processing failed, routes suspended.");
    }
}

void ZigbeeRuntime::shutdown() noexcept {
    if (!enabled_ || stopped_)
        return;
    stopped_ = true;
    if (connecting_.valid())
        connecting_.wait();
    client_.disconnect();
}

std::size_t ZigbeeRuntime::stop(Output &output) {
    if (!enabled_ || stopped_)
        return 0;
    shutdown();
    const auto count = pending_.size() + early_availability_.size() +
                       client_.discardQueuedMessages();
    const auto now = Clock::now();
    invalidate(now);
    try {
        collect(output, now);
    } catch (const std::exception &) {
        warn(now, output,
             "Zigbee: failed to collect final MQTT acknowledgements.");
    }
    if (count) {
        const auto message = "Zigbee: discarded " + std::to_string(count) +
                             " unapplied messages at shutdown.";
        diagnose(output, Level::Warn, message);
    }
    return count;
}
} // namespace smart_home::runtime
