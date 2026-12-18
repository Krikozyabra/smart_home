/** @file MqttActions.h
 * @brief Настройки и регистрация сервисных действий MQTT.
 */
#pragma once

#include "actions/ActionRegistry.h"
#include "mqtt/MqttConfig.h"

namespace smart_home::actions {

/** @brief Параметры отдельных MQTT-соединений для погоды и музыки. */
struct MqttActionConfig {
    mqtt::MqttConfig broker; ///< Параметры брокера. Клиент использует
                             ///< сгенерированный ID и чистую сессию.
    std::string
        weather_topic;       ///< Точная тема погоды. Пустая отключает действие.
    std::string music_topic; ///< Точная тема плеера. Пустая отключает действия.
};

/** @brief Проверяет настройки без открытия соединения.
 * @param config Настройки брокера и тем.
 * @throws std::invalid_argument Некорректные настройки или отсутствие обеих
 * тем.
 * @throws mqtt::MqttException Ошибка инициализации библиотеки MQTT.
 */
void validateConfig(const MqttActionConfig &config);

/** @brief Регистрирует включённые действия, копируя настройки.
 * @param registry Реестр до запуска обработчиков.
 * @param config Настройки брокера и тем. Соединение создаётся при вызове.
 * @throws std::invalid_argument Некорректные настройки или конфликт
 * идентификаторов.
 * @throws mqtt::MqttException Ошибка инициализации библиотеки MQTT.
 */
void registerMqttActions(ActionRegistry &registry,
                         const MqttActionConfig &config);

} // namespace smart_home::actions
