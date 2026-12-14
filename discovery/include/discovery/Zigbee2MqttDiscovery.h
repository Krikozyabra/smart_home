#pragma once

#include "discovery/DiscoveryService.h"
#include "drivers/Zigbee2Mqtt.h"

#include <cstdint>
#include <optional>

namespace smart_home {

/**
 * @brief Согласует маршруты одного адаптера с инвентарём и реестром.
 * @details Вызывающий код сериализует доступ к каталогу, адаптеру,
 * обнаружению и устройствам. Все зависимости заимствованы до уничтожения
 * объекта. На один адаптер создаётся один экземпляр обнаружения.
 */
class Zigbee2MqttDiscovery {
  public:
    /**
     * @brief Закрывает маршруты адаптера до успешной сверки.
     * @param adapter Адаптер с каталогом, чей creator зарегистрирован для
     * zigbee.
     * @param manager Менеджер регистрации устройств.
     * @param inventory Инвентарь этого менеджера.
     * @param registry Реестр этого менеджера.
     * @throws std::invalid_argument Адаптер работает без каталога.
     */
    Zigbee2MqttDiscovery(Zigbee2Mqtt &adapter, DeviceManager &manager,
                         const IDeviceStorage &inventory,
                         DeviceRegistry &registry);
    /// @brief Закрывает маршруты, сохраняя зарегистрированные устройства.
    ~Zigbee2MqttDiscovery();
    Zigbee2MqttDiscovery(const Zigbee2MqttDiscovery &) = delete;
    Zigbee2MqttDiscovery &operator=(const Zigbee2MqttDiscovery &) = delete;

    /**
     * @brief Сверяет текущий снимок после обновления каталога или сбоя.
     * @return Отчёт DiscoveryService. Если состав уже зарегистрирован,
     * обновляются только маршруты, счётчики отчёта равны нулю.
     * @throws std::runtime_error Инвентарь и реестр расходятся.
     * @details Исключения менеджера и хранилищ передаются вызывающему.
     * При исключении или ошибке в отчёте маршруты остаются закрытыми.
     * Повторный вызов запускает полную регистрацию без ожидания сети.
     */
    DiscoveryReport reconcile();

    /// @brief Принудительно выполняет полное сканирование текущего снимка.
    /// Возвращаемый отчёт и обработка ошибок соответствуют reconcile().
    DiscoveryReport scanOnce();

    /**
     * @brief Применяет один отчёт ко всем его активным каналам через реестр.
     * @param message Заимствованное на время вызова сообщение MQTT.
     * @return true, если хотя бы одно поле принято, включая повтор.
     */
    bool applyTelemetry(const mqtt::MqttMessage &message) const;

  private:
    Zigbee2Mqtt &adapter_;
    const Zigbee2MqttCatalog &catalog_;
    const IDeviceStorage &inventory_;
    DeviceRegistry &registry_;
    DiscoveryService service_;
    std::optional<std::uint64_t> registered_revision_;
};

} // namespace smart_home
