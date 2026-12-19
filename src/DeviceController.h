/** @file DeviceController.h
 * @brief Обнаружение устройств и выполнение консольных и голосовых команд.
 */
#pragma once

#include "RuntimeStore.h"
#include "cli/DeviceOperation.h"
#include "discovery/DiscoveryService.h"
#include "discovery/Zigbee2MqttDiscovery.h"
#include "events/EventBus.h"
#include "execution/CommandDispatcher.h"

#ifdef SMART_HOME_HAS_VOICE
#include "VoiceExecution.h"
#include "nlu/NluTypes.h"
#endif

#include <functional>
#include <unordered_map>

namespace smart_home::runtime {

/// Уведомление после завершения всей логической операции в потоке реактора.
struct HomeChangedEvent {};

/// Управляет драйверами и выполняет команды последовательно на потоке реактора.
/// Все методы заимствуют приёмник вывода только на время вызова.
class DeviceController {
  public:
    /** @param store Хранилище, которое должно пережить контроллер.
     * @param bus Шина реактора, которая должна пережить контроллер.
     * @param adapter Заимствованный адаптер с каталогом. Для восстановления
     * Zigbee необходим даже без подключения и должен пережить контроллер.
     * @param discover_zigbee Включить обнаружение по каталогу адаптера.
     * @throws std::invalid_argument Если обнаружение включено без адаптера
     * с каталогом.
     * @throws std::exception При ошибке восстановления драйверов или графа.
     */
    DeviceController(RuntimeStore &store, events::EventBus &bus,
                     Zigbee2Mqtt *adapter = nullptr,
                     bool discover_zigbee = false);
    /// Выводит устройства инвентаря и назначенные им комнаты.
    void list(cli::ICliOutputSink &output);
    /// Показывает локальные свойства и доступные операции устройства.
    /// @throws std::invalid_argument Если указанный DeviceId отсутствует в
    /// графе.
    void show(DeviceId id, cli::ICliOutputSink &output);
    /// Обнаруживает устройства и запрашивает сохранение изменений графа.
    void scan(cli::ICliOutputSink &output);
    /** @brief Сверяет текущий каталог Zigbee и назначает комнаты.
     * @pre В контроллере включено обнаружение Zigbee.
     * @param output Приёмник состояния снимка.
     * @return false, если слот снимка занят. В этом случае инвентарь, граф
     * и свойства остаются прежними.
     * @throws std::exception При ошибке сверки. Маршруты закрываются,
     * частично применённые изменения остаются в RAM.
     */
    bool reconcileZigbee(cli::ICliOutputSink &output);
    /** @brief Применяет ограниченную вызывающим кодом порцию телеметрии.
     * @pre В контроллере включено обнаружение Zigbee.
     * @param messages Сообщения текущего маршрута в порядке приёма.
     * @param output Приёмник состояния снимка.
     * @param on_report Синхронный обработчик каждого принятого поля, включая
     * повторы. Ссылка на поле заимствуется на время вызова. Обработчик не
     * вызывает методы контроллера.
     * @return false, если слот снимка занят. В этом случае свойства не
     * меняются и обработчик не вызывается.
     * @throws std::exception При нарушении инварианта маршрута или ошибке
     * обработчика. Уже применённые значения участвуют в снимке.
     */
    bool applyZigbee(
        const std::vector<mqtt::MqttMessage> &messages,
        cli::ICliOutputSink &output,
        const std::function<void(const Zigbee2MqttUpdate &)> &on_report = {});
    /** @brief Запрашивает актуальное показание без изменения свойств.
     * @param id Локальный ID зарегистрированного устройства Zigbee.
     * @param capability_id ID возможности с действующим правом GET.
     * @throws std::exception При недоступном маршруте или отказе отправки.
     */
    void requestZigbeeState(DeviceId id, const std::string &capability_id);
    /// @throws std::runtime_error Если очередь снимков заполнена.
    void save(cli::ICliOutputSink &output);
    /// Выполняет проверенную операцию для одного устройства и выводит
    /// результат.
    void device(DeviceId id, const cli::DeviceOperation &operation,
                cli::ICliOutputSink &output);
    /** @brief Выполняет операцию по возрастанию DeviceId с отдельным ответом
     * для каждой цели.
     * @throws std::invalid_argument Если в комнате нет устройств указанной
     * категории.
     */
    void group(std::string_view room, std::string_view category,
               const cli::DeviceOperation &operation,
               cli::ICliOutputSink &output);
    /// @return Удалось ли передать снимок в зарезервированный слот хранилища.
    bool prepareSave(persistence::Reservation &slot,
                     cli::ICliOutputSink &output);
#ifdef SMART_HOME_HAS_VOICE
    /** @return Снимок с собственными копиями имён, связей, значений и ревизий.
     * @throws std::runtime_error Если устройству графа не соответствует
     * драйвер.
     */
    nlu::HomeContextSnapshot homeContext();
    /// Выполняет операцию дома внутри текущего пакета и возвращает её реплику.
    using ApplyHomeAction = std::function<std::string(const nlu::NluAction &)>;
    struct VoiceBatchReply {
        std::string text;
        bool succeeded;
        std::size_t save_position = 0;
    };
    struct VoiceUndoReply {
        std::string text;
        bool busy = false;
    };
    /** @brief Резервирует общий слот снимка и передаёт операции дома
     * исполнителю.
     * @param actions Полный план для предварительной оценки изменений.
     * @param output Приёмник диагностики и состояния снимка.
     * @param execute Вызывается синхронно при доступном резерве или чтении.
     * Нельзя сохранять полученный обработчик после возврата из execute.
     * @param guess Необязательный журнал, заполняется во время выполнения.
     * @return Реплика о сохранении, отказе из-за очереди или пустая строка.
     * @throws std::invalid_argument При неизвестной операции, вопросе или
     * отказе.
     */
    VoiceBatchReply
    runVoiceBatch(const std::vector<nlu::NluAction> &actions,
                  cli::ICliOutputSink &output,
                  const std::function<void(const ApplyHomeAction &)> &execute,
                  VoiceExecution *guess = nullptr);
    /// Восстанавливает актуальные цели в обратном порядке одним пакетом.
    /// Возвращает отчёт о восстановлении, конфликтах и статусе сохранения.
    VoiceUndoReply undoVoiceBatch(const VoiceExecution &guess,
                                  cli::ICliOutputSink &output);
#endif

  private:
    struct Effects {
        bool write = false;
        bool topology = false;
        bool save = false;
    };
    struct Batch {
        std::map<DeviceId, std::unordered_map<std::string, Value>>
            original_properties;
        void rememberProperties(IDeviceDriver &driver);
    };
    struct CommandResult {
        std::optional<Value> value;
        bool accepted_for_mqtt;
#ifdef SMART_HOME_HAS_VOICE
        std::optional<std::chrono::steady_clock::time_point> sent_at{};
#endif
    };
    enum class SaveStatus { None, Queued, Failed, Busy };
    SaveStatus runBatch(Effects effects, cli::ICliOutputSink &output,
                        const std::function<void(Batch &)> &execute);
    DiscoveryReport discover(const std::optional<std::string> &preferred_room);
    DiscoveryReport
    discoverZigbee(bool force, const std::optional<std::string> &preferred_room,
                   const std::vector<DeviceRecord> &previous);
    bool assignRooms(const std::optional<std::string> &preferred_room,
                     const std::vector<DeviceRecord> &previous);
    std::string_view category(DeviceId id) const;
    bool isZigbee(const IDeviceDriver &driver);
    CommandResult dispatch(Batch &batch, DeviceId id,
                           const cli::DeviceOperation &operation);
    void executeDevices(const std::vector<DeviceId> &targets,
                        const cli::DeviceOperation &operation,
                        cli::ICliOutputSink &output);

    RuntimeStore &store_;
    events::EventBus &bus_;
    DriverFactoryRegistry factories_;
    DeviceRegistry registry_;
    DeviceManager manager_;
    DiscoveryService discovery_;
    CommandDispatcher dispatcher_;
    Zigbee2Mqtt *zigbee_;
    std::optional<Zigbee2MqttDiscovery> zigbee_discovery_;
    bool initial_save_pending_ = false;
    std::uint64_t topology_revision_ = 0;
    std::uint64_t state_revision_ = 0;
};

} // namespace smart_home::runtime
