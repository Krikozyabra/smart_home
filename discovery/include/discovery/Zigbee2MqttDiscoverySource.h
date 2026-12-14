#pragma once

#include "discovery/interfaces/IDeviceDiscoverySource.h"

namespace smart_home {

class Zigbee2MqttCatalog;

/**
 * @brief Выдаёт устройства из последнего готового каталога Zigbee2MQTT.
 * @details Читает локальный снимок без работы с сетью. Вызывающий код
 * сериализует сканирование и обновление каталога.
 */
class Zigbee2MqttDiscoverySource final : public IDeviceDiscoverySource {
  public:
    /**
     * @brief Создаёт источник для одного моста.
     * @param catalog Заимствованный каталог. Он должен жить дольше источника.
     */
    explicit Zigbee2MqttDiscoverySource(
        const Zigbee2MqttCatalog &catalog) noexcept;
    Zigbee2MqttDiscoverySource(const Zigbee2MqttCatalog &&) = delete;

    /**
     * @brief Читает готовый снимок каталога.
     * @return Копии устройств по возрастанию физического ключа, с
     * упорядоченными ID возможностей. Успешно полученный пустой каталог даёт
     * пустой список.
     * @throws DiscoveryScanError Каталог ещё не получен или последний документ
     * повреждён.
     */
    std::vector<DiscoveredDevice> scan() override;

    /// @brief Возвращает имя класса. Представление действует до завершения
    /// программы.
    std::string_view get_class_name() const noexcept override;

  private:
    const Zigbee2MqttCatalog &catalog_;
};

} // namespace smart_home
