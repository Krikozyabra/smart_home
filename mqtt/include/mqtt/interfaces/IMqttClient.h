/** @file IMqttClient.h
 * @brief Независимый от Mosquitto интерфейс чтения и записи MQTT.
 */
#pragma once

#include "mqtt/MqttConfig.h"
#include "mqtt/MqttErrors.h"
#include "mqtt/MqttTypes.h"

#include <chrono>
#include <string_view>

namespace smart_home::mqtt {

/** @brief Клиент MQTT с очередью входящих сообщений и отслеживанием подтверждений.
 * @details Методы потокобезопасны. connect/disconnect и отправка запросов сериализованы.
 * Чтение и ожидание подтверждений можно выполнять в других потоках. Перед уничтожением
 * объекта вызывающий код должен завершить собственные потоки, использующие этот объект.
 */
class IMqttClient {
public:
    /** @brief Освобождает интерфейс. */
    virtual ~IMqttClient() = default;
    /** @brief Подключается и ожидает успешный CONNACK.
     * @param config Настройки брокера.
     * @throws std::invalid_argument Некорректная конфигурация.
     * @throws std::logic_error Клиент уже запущен.
     * @throws MqttConnectionException Отказ брокера.
     * @throws MqttException Ошибка библиотеки либо тайм-аут.
     * @details connectTimeout ограничивает ожидание CONNACK, а не системное разрешение DNS.
     */
    virtual void connect(const MqttConfig& config) = 0;
    /** @brief Останавливает переподключение, будит читателей и присоединяет сетевой поток.
     * @details Повторный вызов допустим. Неподтверждённые операции отменяются; очередь
     * можно дочитать. Системные DNS/TLS операции могут увеличить время завершения.
     */
    virtual void disconnect() noexcept = 0;
    /** @brief Проверяет подключение. @return true после успешного CONNACK. */
    virtual bool isConnected() const noexcept = 0;
    /** @brief Получает состояние. @return Текущее состояние подключения. */
    virtual MqttConnectionState state() const noexcept = 0;
    /** @brief Атомарно читает состояние и номер соединения.
     * @return Собственный снимок; номер живёт до следующего успешного CONNACK.
     * Реализации без учёта соединений возвращают номер 0.
     */
    virtual MqttConnectionSnapshot connectionSnapshot() const noexcept { return {state()}; }
    /** @brief Получает состояние последнего запроса подписки на фильтр.
     * @param topicFilter Точный фильтр, переданный при подписке.
     * @return Собственный снимок; результат не расходует токен и доступен повторно.
     * Нет намерения подписки или реализации — Unknown. При потере связи — Cancelled.
     */
    virtual MqttSubscriptionSnapshot subscriptionSnapshot([[maybe_unused]] std::string_view topicFilter) const noexcept {
        return {connectionSnapshot().connectionId, {}};
    }
    /** @brief Отправляет запрос публикации, не дожидаясь подтверждения.
     * @param topic Непустая тема без NUL и подстановок.
     * @param payload Произвольные байты; библиотека копирует их до возврата.
     * @param qos Уровень QoS 0, 1 или 2.
     * @param retain Сохранить сообщение на брокере.
     * @return Собственный токен для waitForOperation или waitForDelivery.
     * @throws std::invalid_argument Некорректная тема, QoS или размер.
     * @throws MqttException Нет соединения, превышен лимит или ошибка библиотеки.
     */
    virtual MqttDeliveryToken publish(std::string_view topic,
        const std::vector<std::uint8_t>& payload,
        MqttQoS qos = MqttQoS::AtMostOnce, bool retain = false) = 0;
    /** @brief Принимает запрос публикации только в указанном соединении.
     * @param connectionId Ненулевой номер из предшествующего снимка.
     * @param topic Непустая тема без NUL и подстановок.
     * @param payload Полезная нагрузка, копируется до возврата.
     * @param qos Уровень QoS 0, 1 или 2.
     * @param retain Сохранить сообщение на брокере.
     * @return Собственный токен операции.
     * @throws std::invalid_argument Некорректная тема, QoS или размер.
     * @throws MqttException Соединение изменилось, операция не поддерживается или публикация не принята.
     * @details Проверка номера и передача запроса выполняются до открытия нового сеанса.
     * Протокольные повторы уже принятых публикаций подчиняются обычным правилам QoS.
     */
    virtual MqttDeliveryToken publishInConnection([[maybe_unused]] MqttConnectionId connectionId,
        [[maybe_unused]] std::string_view topic, [[maybe_unused]] const std::vector<std::uint8_t>& payload,
        [[maybe_unused]] MqttQoS qos = MqttQoS::AtMostOnce, [[maybe_unused]] bool retain = false) {
        throw MqttException("MQTT connection-scoped publication is not supported.");
    }
    /** @brief Запрашивает подписку; успешный возврат не означает успешный SUBACK.
     * @param topicFilter Фильтр; допускаются корректные '+' и '#'.
     * @param qos Запрошенный максимум QoS.
     * @return Токен SUBACK; результат содержит фактически разрешённый QoS.
     * @throws std::invalid_argument Некорректный фильтр или QoS.
     * @throws MqttException Нет соединения, превышен лимит или ошибка библиотеки.
     */
    virtual MqttDeliveryToken subscribe(std::string_view topicFilter,
        MqttQoS qos = MqttQoS::AtMostOnce) = 0;
    /** @brief Принимает запрос подписки только в указанном соединении.
     * @param connectionId Ненулевой номер из предшествующего снимка.
     * @param topicFilter Непустой корректный MQTT-фильтр.
     * @param qos Запрошенный максимум QoS.
     * @return Токен SUBACK; при принятии запроса запоминается намерение подписки.
     * @throws std::invalid_argument Некорректный фильтр или QoS.
     * @throws MqttException Соединение изменилось, операция не поддерживается или подписка не принята.
     */
    virtual MqttDeliveryToken subscribeInConnection([[maybe_unused]] MqttConnectionId connectionId,
        [[maybe_unused]] std::string_view topicFilter, [[maybe_unused]] MqttQoS qos = MqttQoS::AtMostOnce) {
        throw MqttException("MQTT connection-scoped subscription is not supported.");
    }
    /** @brief Запрашивает отписку; требуется активное соединение.
     * @param topicFilter Фильтр подписки.
     * @return Токен UNSUBACK.
     * @throws std::invalid_argument Некорректный фильтр.
     * @throws MqttException Нет соединения, превышен лимит или ошибка библиотеки.
     */
    virtual MqttDeliveryToken unsubscribe(std::string_view topicFilter) = 0;
    /** @brief Читает сообщение без ожидания.
     * @param[out] outMessage Сообщение; при false не изменяется.
     * @return true при наличии сообщения.
     */
    virtual bool tryRead(MqttMessage& outMessage) = 0;
    /** @brief Отбрасывает сообщения, уже помещённые во входящую очередь.
     * @return Количество отброшенных сообщений; счётчик droppedMessages не меняется.
     * @details MosquittoClient очищает очередь атомарно относительно записи и чтения.
     */
    virtual std::size_t discardQueuedMessages() noexcept {
        std::size_t discarded = 0;
        try {
            MqttMessage message;
            while (tryRead(message)) ++discarded;
        } catch (...) {}
        return discarded;
    }
    /** @brief Читает сообщение с ограничением времени.
     * @param timeout Неотрицательная длительность ожидания.
     * @param[out] outMessage Сообщение; при false не изменяется.
     * @return true при получении; false после тайм-аута или остановки.
     * @throws std::invalid_argument Отрицательный тайм-аут.
     */
    virtual bool readFor(std::chrono::milliseconds timeout, MqttMessage& outMessage) = 0;
    /** @brief Ожидает результат операции; терминальный результат читается один раз.
     * @param token Токен этой реализации клиента.
     * @param timeout Неотрицательная длительность ожидания.
     * @return Результат; Pending при тайм-ауте сохраняет токен для повторного ожидания.
     * @throws std::invalid_argument Отрицательный тайм-аут.
     * @details Для публикации QoS 0 Completed означает отправку, QoS 1 — PUBACK,
     * QoS 2 — PUBCOMP. Это не подтверждение обработки сообщения подписчиком.
     */
    virtual MqttOperationResult waitForOperation(MqttDeliveryToken token,
        std::chrono::milliseconds timeout) = 0;
    /** @brief Ожидает завершение публикации и читает результат один раз.
     * @param token Токен публикации.
     * @param timeout Неотрицательная длительность ожидания.
     * @return true для Completed; false для остальных результатов.
     * @throws std::invalid_argument Отрицательный тайм-аут.
     */
    virtual bool waitForDelivery(MqttDeliveryToken token,
        std::chrono::milliseconds timeout) = 0;
    /** @brief Возвращает количество потерянных входящих сообщений.
     * @return Счётчик переполнений, больших сообщений и ошибок копирования после connect.
     */
    virtual std::uint64_t droppedMessages() const noexcept = 0;
};

} // namespace smart_home::mqtt
