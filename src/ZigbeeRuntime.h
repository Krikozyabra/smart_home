/** @file ZigbeeRuntime.h
 * @brief Жизненный цикл одного моста Zigbee2MQTT на потоке реактора.
 */
#pragma once

#include "RuntimeConfig.h"
#include "drivers/Zigbee2Mqtt.h"
#include "drivers/Zigbee2MqttCatalog.h"
#include "logging/Logging.h"
#include "mqtt/interfaces/IMqttClient.h"

#include <deque>
#include <future>
#include <set>

namespace smart_home::cli {
class ICliOutputSink;
}

namespace smart_home::runtime {
class DeviceController;

/// Некорректная привязка настроек моста к сохранённому инвентарю.
class ZigbeeConfigurationError : public std::invalid_argument {
  public:
    using std::invalid_argument::invalid_argument;
};

/**
 * @brief Владеет каталогом, адаптером, очередью и задачей начального
 * подключения.
 * @details Вызовы последовательны на потоке реактора. Только connect работает
 * в отдельной задаче, которая не обращается к драйверам и консоли.
 */
class ZigbeeRuntime {
  public:
    using Clock = std::chrono::steady_clock;

    /**
     * @param client Выделенный клиент, переживающий объект.
     * @param settings Проверенные настройки копируются. Без них доступно
     * только локальное чтение восстановленных устройств.
     * @param inventory Записи инвентаря на время проверки привязок.
     * @throws ZigbeeConfigurationError Неоднозначные или неполные привязки.
     */
    ZigbeeRuntime(mqtt::IMqttClient &client,
                  const std::optional<ZigbeeSettings> &settings,
                  const std::vector<DeviceRecord> &inventory);
    /// Завершает начальное подключение и отключает клиент при аварийном выходе.
    ~ZigbeeRuntime() noexcept;

    /// @return Адаптер для контроллера. Драйверы и создатели уничтожаются
    /// раньше.
    Zigbee2Mqtt &adapter() noexcept { return adapter_; }

    /** @brief Запускает первую попытку в фоне. Вызывается один раз.
     * @throws std::system_error Не удалось запустить задачу.
     */
    void start();

    /** @brief Обслуживает токены, приём и отложенные операции без ожидания
     * сети.
     * @details Контроллер и вывод заимствуются на время одного прохода.
     * @param devices Контроллер с создателем данного адаптера.
     * @param output Приёмник статуса и ошибок.
     * @param now Монотонное время начала прохода.
     */
    void tick(DeviceController &devices, cli::ICliOutputSink &output,
              Clock::time_point now = Clock::now());

    /** @brief После отмены таймера закрывает соединение и собирает результаты.
     * @return Число сообщений, отброшенных при остановке. Повтор возвращает 0.
     * @param output Приёмник диагностики на время вызова.
     */
    std::size_t stop(cli::ICliOutputSink &output);

  private:
    using Message = mqtt::MqttMessage;
    using Output = cli::ICliOutputSink;
    using Time = Clock::time_point;
    using Field = std::pair<std::string, std::string>;
    using Status = mqtt::MqttOperationStatus;

    void connectAsync();
    bool connected(Time now, Output &output);
    void collect(Output &output, Time now);
    void subscribe(Time now, Output &output);
    void invalidate(Time now);
    void lost(Time now, Output &output);
    void receive(Message message, Time now, Output &output);
    void replaceCatalog(const Message &message, Time now, Output &output);
    void availability(const Message &message);
    void apply(DeviceController &devices, Output &output, Time now);
    void requestMissing(DeviceController &devices, Time now, Output &output);
    mqtt::MqttConnectionId
    connectionFor(const Zigbee2MqttCandidate &route) const;
    void warn(Time now, Output &output, std::string_view message,
              logging::Context context = {});
    void shutdown() noexcept;

    mqtt::IMqttClient &client_;
    const bool enabled_;
    const ZigbeeSettings settings_;
    Zigbee2MqttCatalog catalog_;
    Zigbee2Mqtt adapter_;
    const std::string filter_;

    std::future<mqtt::MqttConnectionFailure> connecting_;
    bool retry_ = false, failed_ = false, stopped_ = false;
    unsigned int retry_seconds_ = 1;
    Time retry_at_{}, wait_since_{}, subscribe_at_{}, reconcile_at_{},
        get_at_{};
    std::map<std::string_view, Time> warnings_;
    mqtt::MqttConnectionId connection_ = 0;
    std::optional<mqtt::MqttDeliveryToken> subscription_;
    std::uint64_t drops_ = 0;
    bool subscribed_ = false, refresh_ = false, rejected_ = false;
    bool online_ = false, reconciled_ = false, ready_ = false;

    // Имя в теме меняется независимо от IEEE. Доступность относится ко всем
    // каналам.
    std::map<std::string, std::string> addresses_;
    std::set<std::string> offline_, departed_;
    std::set<Field> missing_;
    std::deque<Message> pending_;
    std::vector<Message> early_availability_;
    std::size_t bytes_ = 0;
};
} // namespace smart_home::runtime
