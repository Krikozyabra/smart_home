#pragma once

#include "drivers/Zigbee2MqttConfig.h"
#include "drivers/Zigbee2MqttTopics.h"
#include "mqtt/MqttTypes.h"
#include "storage/DeviceRecord.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace smart_home {

/// @brief Ограничения компонента в исходной шкале моста.
struct Zigbee2MqttNumericScale {
    std::optional<double> value_min;  ///< Нижняя граница включительно.
    std::optional<double> value_max;  ///< Верхняя граница включительно.
    std::optional<double> value_step; ///< Шаг относительно начала шкалы.

    /// @brief Сравнивает объявленные ограничения при объединении полей.
    bool operator==(const Zigbee2MqttNumericScale &other) const noexcept {
        return value_min == other.value_min && value_max == other.value_max &&
               value_step == other.value_step;
    }
};

/// @brief Поля одного представления цвета с правами всех его компонентов.
struct Zigbee2MqttColorMode {
    /// @brief Имя компонента → точный ключ в объекте цвета.
    std::map<std::string, std::string> properties;
    bool writable = false;    ///< Можно записать все компоненты.
    bool requestable = false; ///< Можно запросить все компоненты через MQTT.
    /// @brief Ограничения по имени компонента (x, y, hue или saturation).
    std::map<std::string, Zigbee2MqttNumericScale> scales;

    /// @brief Сравнивает ключи, права и шкалы компонентов режима.
    bool operator==(const Zigbee2MqttColorMode &other) const {
        return properties == other.properties && writable == other.writable &&
               requestable == other.requestable && scales == other.scales;
    }
};

/// @brief Привязка возможности каталога к полю публикуемого состояния.
struct Zigbee2MqttBinding {
    /// @brief Ключи от корня JSON, без разбиения по точкам.
    std::vector<std::string> path;
    bool writable = false;    ///< Допустим /set хотя бы в одном представлении.
    bool requestable = false; ///< Допустим /get хотя бы в одном представлении.
    std::optional<double> value_min;  ///< Нижняя граница в шкале моста.
    std::optional<double> value_max;  ///< Верхняя граница в шкале моста.
    std::optional<double> value_step; ///< Шаг в шкале моста.
    /// @brief Для color содержит color_xy и/или color_hs с раздельными правами.
    std::map<std::string, Zigbee2MqttColorMode> color_modes;

    /// @brief Учитывает все поля, влияющие на разбор отчёта и команды.
    bool operator==(const Zigbee2MqttBinding &other) const {
        return path == other.path && writable == other.writable &&
               requestable == other.requestable &&
               value_min == other.value_min && value_max == other.value_max &&
               value_step == other.value_step &&
               color_modes == other.color_modes;
    }
};

/// @brief Данные одного устройства или канала. Все строки принадлежат записи.
struct Zigbee2MqttCandidate {
    std::string physical_id;  ///< Постоянный ключ инвентаря Zigbee.
    std::string ieee_address; ///< Адрес в нижнем регистре с префиксом 0x.
    std::string endpoint;     ///< Имя канала или пустая строка для общих полей.
    std::string friendly_name; ///< Полный суффикс текущей темы устройства.
    std::string default_name;  ///< Имя при первой регистрации, включая канал.
    /// @brief Привязки по уникальным ID из CapabilityCatalog в порядке ключа.
    std::map<std::string, Zigbee2MqttBinding> capabilities;
};

/**
 * @brief Локальный снимок bridge/devices одного моста.
 * @details Не открывает соединение и не изменяет инвентарь. Доступ
 * сериализует вызывающий код. Готовность каталога не подтверждает связь
 * с мостом или успешную регистрацию устройств.
 */
class Zigbee2MqttCatalog {
  public:
    /// @brief Результат последней обработки сообщения каталога.
    enum class State {
        Waiting, ///< Список ещё не получен.
        Ready,   ///< Получен корректный массив, в том числе пустой.
        Invalid  ///< Предыдущий снимок сохранён, отправка по нему запрещена.
    };

    /**
     * @brief Проверяет настройки и сохранённые ключи протокола zigbee.
     * @param config Настройки копируются при создании.
     * @param inventory Снимок инвентаря на время вызова. По умолчанию пуст.
     * @throws std::invalid_argument Неверные настройки, пропущенная привязка
     * старого ключа или несколько записей для одного канала.
     */
    explicit Zigbee2MqttCatalog(
        const Zigbee2MqttConfig &config = {},
        const std::vector<DeviceRecord> &inventory = {});

    /**
     * @brief Принимает полный массив в точной теме bridge/devices.
     * @return true при замене снимка. Чужая тема возвращает false без
     * изменений. Ошибка документа даёт false и State::Invalid. Некорректные
     * записи и конфликтующие маршруты пропускаются внутри корректного массива.
     */
    bool update(const mqtt::MqttMessage &message);

    /// @brief Закрывает маршруты и переводит каталог в Waiting до нового
    /// списка. Кандидаты последнего снимка остаются доступны для сравнения.
    void reset() noexcept;

    /// @brief Можно ли сохранить отложенный отчёт этой точной темы после
    /// последнего update(). Требует тех же каналов, ключей, шкал и прав.
    bool preservesRoute(const std::string &topic) const;

    /// @brief Читает поле state сообщения моста или доступности устройства.
    /// @return true для online, false для offline, nullopt для неверных данных.
    /// Сообщение заимствуется только на время разбора с лимитами состояния.
    std::optional<bool> online(const mqtt::MqttMessage &message) const;

    /// @brief Адрес или имя из device_leave, принадлежащие результату.
    struct Leave {
        std::string ieee_address;  ///< Нормализованный IEEE, если передан.
        std::string friendly_name; ///< Имя для поиска при отсутствии IEEE.
    };

    /// @brief Разбирает событие ухода устройства из bridge/event.
    /// @return Копия идентификаторов или nullopt для остальных сообщений.
    std::optional<Leave> deviceLeave(const mqtt::MqttMessage &message) const;

    /// @brief Возвращает состояние последней сверки.
    State state() const noexcept { return state_; }

    /// @brief Номер состава устройств и возможностей внутри этого каталога.
    /// Смена темы, пути поля или прав без смены ID сохраняет номер.
    std::uint64_t registrationRevision() const noexcept {
        return registration_revision_;
    }

    /// @brief Ищет ключ только в готовом снимке. Указатель заимствован до
    /// следующей успешной замены или уничтожения каталога. При отсутствии
    /// маршрута, в том числе в состояниях Waiting и Invalid, возвращает
    /// nullptr.
    const Zigbee2MqttCandidate *
    find(std::string_view physical_id) const noexcept;

    /// @brief Темы именно этого моста. Ссылка действует до уничтожения
    /// каталога.
    const Zigbee2MqttTopics &topics() const noexcept { return topics_; }

    /// @brief Снимок по возрастанию physical_id. Ссылки на элементы действуют
    /// до следующей успешной замены или уничтожения каталога.
    const std::vector<Zigbee2MqttCandidate> &candidates() const noexcept {
        return candidates_;
    }

  private:
    friend class Zigbee2Mqtt;

    Zigbee2MqttTopics topics_;
    std::size_t max_bytes_;
    std::size_t max_state_bytes_;
    int max_depth_;
    std::map<std::string, std::string> legacy_keys_;
    State state_ = State::Waiting;
    std::uint64_t revision_ = 0;
    std::uint64_t registration_revision_ = 0;
    std::vector<Zigbee2MqttCandidate> candidates_;
    struct Route {
        std::vector<std::size_t> channels;
        bool preserved = false;
    };
    std::map<std::string, Route> by_topic_;
};

} // namespace smart_home
