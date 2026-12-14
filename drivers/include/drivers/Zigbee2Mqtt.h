#pragma once

#include "common/DeviceId.h"
#include "drivers/DeviceCreator.h"
#include "mqtt/MqttTypes.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace smart_home::mqtt {
class IMqttClient;
}

namespace smart_home {

class Zigbee2MqttCatalog;
struct Zigbee2MqttCandidate;

/**
 * @brief Проверенное поле телеметрии одного канала.
 * @details Владеет строками и значением. Применяется только с тем же
 * экземпляром каталога до следующей замены снимка. Ссылки из методов
 * чтения действуют до перемещения или уничтожения записи.
 */
class Zigbee2MqttUpdate {
  public:
    /// @brief Ключ для поиска драйвера в инвентаре протокола zigbee.
    const std::string &physicalId() const noexcept { return physical_id_; }
    /// @brief ID возможности из CapabilityCatalog.
    const std::string &capabilityId() const noexcept { return capability_id_; }
    /// @brief Значение в шкале локального свойства.
    const Value &value() const noexcept { return value_; }
    /// @brief Признак сохранённого брокером сообщения MQTT.
    bool retained() const noexcept { return retained_; }

  private:
    friend class Zigbee2Mqtt;
    Zigbee2MqttUpdate() = default;
    const Zigbee2MqttCatalog *catalog_ = nullptr;
    std::uint64_t revision_ = 0;
    std::uint64_t route_generation_ = 0;
    std::string physical_id_;
    std::string capability_id_;
    Value value_;
    bool retained_ = false;
};

/// @brief Назначение исходящей публикации.
enum class Zigbee2MqttOperation {
    Set,         ///< Установить значение.
    RequestState ///< Запросить отчёт об актуальном состоянии.
};

/// @brief Результат публикации. Поля принадлежат записи и переживают драйвер.
struct Zigbee2MqttCompletion {
    mqtt::MqttDeliveryToken token;    ///< Токен использованного MQTT-клиента.
    DeviceId local_id;                ///< Локальный ID при отправке.
    std::string capability_id;        ///< ID возможности из CapabilityCatalog.
    Zigbee2MqttOperation operation;   ///< Вид запроса к мосту.
    mqtt::MqttOperationStatus status; ///< Completed означает получение PUBACK.
};

/**
 * @brief Связывает драйверы Zigbee с MQTT-очередью и JSON-телеметрией.
 * @details Вызывающий код владеет подключением, подпиской на темы устройств
 * и маршрутизацией входящих сообщений. Он сериализует обращения к этому
 * объекту, созданным драйверам и их цифровым двойникам.
 */
class Zigbee2Mqtt {
  public:
    /**
     * @brief Получает MQTT-клиент без передачи владения.
     * @param client Клиент, который должен жить дольше адаптера.
     */
    explicit Zigbee2Mqtt(mqtt::IMqttClient &client) noexcept;
    /**
     * @brief Использует актуальные маршруты и права из каталога моста.
     * @param client MQTT-клиент приложения.
     * @param catalog Каталог того же моста. Доступ к нему сериализуется
     * вместе с вызовами адаптера. Оба объекта должны жить дольше адаптера.
     * @details Приложение отвечает за готовность соединения, подписку,
     * состояние моста и регистрацию устройств. Создание драйвера возможно
     * до получения каталога. Для отправки нужен готовый маршрут.
     */
    Zigbee2Mqtt(mqtt::IMqttClient &client,
                const Zigbee2MqttCatalog &catalog) noexcept;
    /// @brief Для текущего маршрута возвращает номер готового соединения или
    /// ноль при недоступности. Вызывается синхронно, ссылка только на время
    /// вызова.
    using ConnectionFor =
        std::function<mqtt::MqttConnectionId(const Zigbee2MqttCandidate &)>;
    /**
     * @brief Проверяет готовность перед каждой отправкой, в том числе /get.
     * @details Клиент и каталог заимствуются на весь срок жизни адаптера.
     * Функция хранится по значению, её зависимости должны оставаться живыми.
     * Отправка требует поддержки publishInConnection() у клиента.
     * @throws std::invalid_argument Если функция отсутствует.
     */
    Zigbee2Mqtt(mqtt::IMqttClient &client, const Zigbee2MqttCatalog &catalog,
                ConnectionFor connection_for);
    Zigbee2Mqtt(mqtt::IMqttClient &, const Zigbee2MqttCatalog &&,
                ConnectionFor) = delete;
    Zigbee2Mqtt(mqtt::IMqttClient &, const Zigbee2MqttCatalog &&) = delete;
    Zigbee2Mqtt(const Zigbee2Mqtt &) = delete;
    Zigbee2Mqtt &operator=(const Zigbee2Mqtt &) = delete;

    /**
     * @brief Возвращает создателя для протокола zigbee.
     * @details Создание драйвера не требует соединения и не работает с сетью.
     * Адаптер должен жить дольше создателя и всех созданных им драйверов.
     */
    DeviceCreator creator();

    /**
     * @brief Переводит адаптер под управление обнаружения и закрывает маршруты.
     * @return Заимствованный каталог адаптера для сверки.
     * @details После первого вызова отправка и приём требуют activateRoutes()
     * для текущего снимка. Повторный вызов отменяет прежнюю активацию и
     * результаты decodeTelemetry(). Локальное чтение остаётся доступным.
     * @throws std::invalid_argument У адаптера нет каталога.
     */
    const Zigbee2MqttCatalog &suspendRoutes();

    /**
     * @brief Открывает маршруты целиком после успешной регистрации.
     * @param routes Проверенные пары физического ключа и локального ID для
     * всех каналов текущего снимка. Адаптер владеет полученной таблицей.
     * @throws std::logic_error Нет готового каталога или вызова
     * suspendRoutes().
     * @throws std::invalid_argument Ключи расходятся с каталогом или ID
     * повторён.
     */
    void activateRoutes(std::map<std::string, DeviceId> routes);

    /// @brief Локальный ID активного маршрута. Без сверки или при смене
    /// снимка возвращает std::nullopt.
    std::optional<DeviceId>
    activeDeviceId(const std::string &physical_id) const;

    /// @brief Проверяет право записи и доступность маршрута на момент запроса
    /// без публикации. Драйвер заимствуется на время вызова.
    bool canWrite(const IDeviceDriver &driver,
                  const std::string &capability_id) const;

    /**
     * @brief Отправляет отдельный запрос /get без изменения локальных данных.
     * @param driver Драйвер данного адаптера, заимствованный на время вызова.
     * @param capability_id Зарегистрированная возможность с правом GET.
     * @throws std::invalid_argument Ручной режим, неизвестная возможность
     * или отсутствие права GET.
     * @throws std::runtime_error Нет актуального маршрута или привязки.
     * @details Ошибки publish передаются вызывающему. Подтверждение брокера
     * можно получить через pollCompletions(). Локальное .get не вызывает MQTT.
     */
    void requestState(const IDeviceDriver &driver,
                      const std::string &capability_id);

    /**
     * @brief Проверяет токены адаптера без ожидания и возвращает завершённые.
     * @return Собственные записи в порядке отправки. Pending остаётся в
     * адаптере. Терминальный результат, включая Unknown, выдаётся однократно.
     * @details В режиме каталога вызывайте регулярно, в том числе при
     * отсутствии новых команд и после отключения. Ручной режим по-прежнему
     * автоматически снимает готовые результаты перед следующей отправкой.
     */
    std::vector<Zigbee2MqttCompletion> pollCompletions();

    /// @return Время отправки самого раннего несобранного запроса или nullopt.
    std::optional<std::chrono::steady_clock::time_point>
    oldestPending() const noexcept;

    /**
     * @brief Разбирает один отчёт для всех каналов в точной теме каталога.
     * @param message Сообщение, заимствованное на время разбора.
     * @return Проверенные поля без изменения устройств. В ручном режиме,
     * при отсутствии маршрута или ошибке документа список пуст.
     * @details Каталог должен оставаться живым до применения результатов.
     * Регистрацию возможностей и приоритет сохранённых показаний проверяет
     * applyUpdate() при записи в конкретный драйвер.
     */
    std::vector<Zigbee2MqttUpdate>
    decodeTelemetry(const mqtt::MqttMessage &message) const;

    /**
     * @brief Применяет одно поле из decodeTelemetry() через метку каталога.
     * @param driver Драйвер данного адаптера, заимствованный на время вызова.
     * @param update Ранее разобранное поле того же снимка.
     * @return true для принятого значения, в том числе при повторе. Чужие
     * ключи, устаревшие привязки и незарегистрированные поля дают false.
     * Отчёт с retain не заменяет восстановленное или текущее значение.
     */
    bool applyUpdate(IDeviceDriver &driver,
                     const Zigbee2MqttUpdate &update) const;

    /**
     * @brief Разбирает сообщение и обновляет свойства одного драйвера.
     * @param driver Драйвер, созданный этим адаптером.
     * @param message MQTT-тема и JSON-полезная нагрузка.
     * @return true, если принято хотя бы одно поле поддерживаемой возможности.
     * @details Для нескольких каналов используйте decodeTelemetry() один раз
     * и applyUpdate() для каждого поля. Ошибочный JSON и значения
     * неизвестных либо недоступных возможностей пропускаются. Значимые поля
     * одного сообщения независимы.
     */
    bool applyTelemetry(IDeviceDriver &driver,
                        const mqtt::MqttMessage &message) const;

  private:
    bool routesReady() const noexcept;
    void send(DeviceId local_id, const std::string &physical_id,
              const std::string &capability_id, const Value *value);

    mqtt::IMqttClient &client_;
    const Zigbee2MqttCatalog *catalog_ = nullptr;
    ConnectionFor connection_for_;
    // До подключения обнаружения приложение само выбирает драйвер по ключу.
    std::optional<std::map<std::string, DeviceId>> routes_;
    std::optional<std::uint64_t> active_revision_;
    std::uint64_t route_generation_ = 0;
    struct Pending : Zigbee2MqttCompletion {
        std::chrono::steady_clock::time_point submitted;
    };
    std::vector<Pending> pending_;
};

} // namespace smart_home
