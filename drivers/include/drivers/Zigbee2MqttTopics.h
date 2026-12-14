#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace smart_home {

struct Zigbee2MqttConfig;

/** @brief Назначение входящей темы моста Zigbee2MQTT. */
enum class Zigbee2MqttTopicKind {
    BridgeDevices,      ///< Полный каталог моста.
    BridgeState,        ///< Доступность моста.
    BridgeEvent,        ///< Событие моста.
    DeviceState,        ///< Телеметрия устройства.
    DeviceAvailability, ///< Доступность устройства.
};

/** @brief Результат классификации входящей темы. Владеет строкой имени. */
struct Zigbee2MqttTopic {
    Zigbee2MqttTopicKind kind; ///< Назначение темы.
    std::string friendly_name; ///< Полное имя устройства. Для тем моста пусто.
};

/** @brief Полные темы устройства. Строки принадлежат результату. */
struct Zigbee2MqttDeviceTopics {
    std::string state;        ///< Приём телеметрии.
    std::string availability; ///< Приём сообщений о доступности.
    std::string set;          ///< Отправка управляющих команд.
    std::string get;          ///< Отправка запроса состояния.
};

/**
 * @brief Строит и классифицирует темы в пределах префикса одного моста.
 * @details Хранит собственную копию префикса. Константные операции допускают
 * параллельные вызовы. Входные строки заимствуются только на время вызова.
 */
class Zigbee2MqttTopics {
  public:
    static constexpr std::size_t max_topic_bytes =
        65535; ///< Предел MQTT-темы в байтах.

    /**
     * @brief Проверяет и копирует префикс из настроек.
     * @param config Настройки с префиксом моста.
     * @throws std::invalid_argument Некорректный префикс или тема моста.
     */
    explicit Zigbee2MqttTopics(const Zigbee2MqttConfig &config);

    /** @brief Возвращает фильтр `<base_topic>/#` собственной строкой. */
    std::string subscriptionFilter() const;

    /** @brief Возвращает полную тему каталога моста собственной строкой. */
    std::string bridgeDevicesTopic() const;

    /**
     * @brief Проверяет имя устройства и длину всех его тем.
     * @param friendly_name Полное имя, которое может содержать вложенные
     * уровни.
     * @return true для допустимого имени в пределах настроенного префикса.
     */
    bool isValidFriendlyName(std::string_view friendly_name) const noexcept;

    /**
     * @brief Формирует полные темы устройства.
     * @param friendly_name Имя целиком, с исходными пробелами и регистром.
     * @return Четыре темы, которыми владеет результат.
     * @throws std::invalid_argument Некорректное имя или превышение длины темы.
     */
    Zigbee2MqttDeviceTopics deviceTopics(std::string_view friendly_name) const;

    /**
     * @brief Определяет назначение по полной теме.
     * @param topic Тема входящего MQTT-сообщения.
     * @return Назначение и, для устройства, копия его полного имени.
     * Для неверных, неизвестных служебных тем и эха команд возвращает nullopt.
     */
    std::optional<Zigbee2MqttTopic> classify(std::string_view topic) const;

  private:
    std::string prefix_;
};

} // namespace smart_home
