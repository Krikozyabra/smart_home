#pragma once

#include <cstddef>
#include <map>
#include <string>

namespace smart_home::mqtt {
struct MqttConfig;
}

namespace smart_home {

/** @brief Настройки автообнаружения на одном мосте Zigbee2MQTT. */
struct Zigbee2MqttConfig {
    std::string base_topic = "zigbee2mqtt"; ///< Префикс MQTT-тем моста.
    /// @brief Лимит размера сообщения с каталогом в байтах.
    std::size_t max_catalog_bytes = 2 * 1024 * 1024;
    /// @brief Лимит размера сообщения с состоянием в байтах.
    std::size_t max_state_bytes = 64 * 1024;
    /// @brief Глубина JSON от 1 до 32, включая корневой контейнер.
    int max_json_depth = 32;
    /// @brief Лимит входящих сообщений за проход реактора.
    std::size_t messages_per_tick = 32;
    /// @brief Старый physical_id → канонический ключ IEEE с учётом endpoint.
    std::map<std::string, std::string> legacy_bindings{};
};

/**
 * @brief До подключения проверяет префикс, привязки старых ключей и лимиты.
 * @param config Настройки автообнаружения.
 * @throws std::invalid_argument Некорректный префикс, лимит или привязка.
 */
void validateConfig(const Zigbee2MqttConfig &config);

/**
 * @brief Проверяет также вместимость приёмной очереди и лимит нагрузки MQTT.
 * @param config Настройки автообнаружения.
 * @param mqtt_config Настройки клиента. Проверяются только лимиты приёма.
 * @details В лимит очереди входят байты точной темы каталога или максимально
 * длинной темы состояния и их полезной нагрузки. Ресурсы не открываются.
 * @throws std::invalid_argument Некорректная настройка или недостаточный лимит.
 */
void validateConfig(const Zigbee2MqttConfig &config,
                    const mqtt::MqttConfig &mqtt_config);

} // namespace smart_home
