/** @file MqttErrors.h
 * @brief Исключения транспорта MQTT без секретных данных в диагностике.
 */
#pragma once

#include "mqtt/MqttTypes.h"

#include <stdexcept>
#include <string>

namespace smart_home::mqtt {

/** @brief Ошибка локальной библиотеки или лимита ресурсов клиента. */
class MqttException : public std::runtime_error {
public:
    /** @brief Создаёт исключение.
     * @param message Безопасное описание без адресов, паролей и содержимого сообщений.
     * @param code Код библиотеки; 0 для собственных ошибок клиента.
     */
    explicit MqttException(const std::string& message, int code = 0)
        : std::runtime_error(message), code_(code) {}
    /** @brief Возвращает код ошибки. @return Код библиотеки либо 0. */
    int errorCode() const noexcept { return code_; }
private:
    int code_;
};

/** @brief Не удалось подключиться; категория определяет уместность автоматического повтора. */
class MqttConnectionException : public MqttException {
public:
    /** @brief Создаёт исключение отказа брокера.
     * @param code Код CONNACK (1–5).
     */
    explicit MqttConnectionException(int code)
        : MqttConnectionException("MQTT broker rejected the connection.", code,
            code == 3 ? MqttConnectionFailure::Temporary : MqttConnectionFailure::Fatal) {}
    /** @brief Создаёт исключение подключения для сбоя транспорта или тайм-аута.
     * @param message Безопасное описание без данных подключения.
     * @param code Код CONNACK, библиотеки либо 0 для собственной ошибки клиента.
     * @param failure Категория, независимо от числового пространства кодов.
     */
    MqttConnectionException(const std::string& message, int code, MqttConnectionFailure failure)
        : MqttException(message, code), failure_(failure) {}
    /** @brief Возвращает категорию сбоя. @return Допустимость автоматического повтора. */
    MqttConnectionFailure failure() const noexcept { return failure_; }
private:
    MqttConnectionFailure failure_;
};

} // namespace smart_home::mqtt
