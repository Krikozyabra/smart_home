/** @file RuntimeStore.h
 * @brief Рабочее состояние в RAM и фиксация поколений.
 */
#pragma once

#include "cli/ICliOutputSink.h"
#include "device_management/DeviceManager.h"
#include "ontology/LadybugOntologyStorage.h"
#include "persistence/DeviceStateStore.h"
#include "persistence/PersistenceConfig.h"
#include "persistence/SaveWorker.h"
#include "persistence/StateLock.h"
#include "platform/TemporaryDirectory.h"
#include "storage/SQLiteDeviceStorage.h"

#include <map>
#include <optional>

namespace smart_home::runtime {

using DeviceGraph = std::map<DeviceId, ontology::DeviceOntologyDetails>;
/// @return Собственные копии записей графа, упорядоченные по DeviceId.
DeviceGraph snapshotDevices(const ontology::IOntologyStorage &graph);

/// Владеет блокировкой, рабочим состоянием в RAM и потоком публикации
/// поколений. Снимок готовится на потоке реактора. Воркер получает только его
/// файлы.
class RuntimeStore {
  public:
    /** @param config Постоянный каталог, базовый каталог в RAM и ёмкость
     * очереди.
     * @throws std::exception При ошибке блокировки, чтения поколения или
     * открытия баз.
     */
    explicit RuntimeStore(const persistence::PersistenceConfig &config);
    /** @brief Восстанавливает драйверы и значения, проверяет согласованность
     * графа.
     * @pre Вызывается один раз на потоке реактора после регистрации фабрик.
     * @param manager Менеджер рабочего инвентаря этого хранилища.
     * @param registry Реестр, в который менеджер помещает восстановленные
     * драйверы.
     * @return Требуется ли сохранить изменения после миграции или заполнения
     * графа.
     * @throws std::exception При повреждении поколения или ошибке драйвера.
     */
    bool restore(DeviceManager &manager, DeviceRegistry &registry);
    /// @return Рабочий инвентарь. Ссылка действительна при жизни RuntimeStore.
    SQLiteDeviceStorage &inventory() { return inventory_; }
    /// @return Рабочий граф. Операции с графом допустимы до close().
    ontology::IOntologyStorage &graph() { return graph_; }
    /// @return Воркер очереди снимков, принадлежащий хранилищу.
    persistence::SaveWorker &worker() { return worker_; }
    /// @return Ревизия текущего состояния в RAM.
    persistence::Revision revision() const { return revision_; }
    /// Число отправленных снимков, ещё не получивших ответа на реакторе.
    std::size_t pendingSaves() const { return pending_saves_; }
    /// Продвигает ревизию после логического изменения на потоке реактора.
    void markChanged();
    /** @brief Готовит на потоке реактора снимок инвентаря, драйверов и графа.
     * @param slot Действующая резервация воркера этого хранилища.
     * @param registry Реестр драйверов рабочего инвентаря.
     * @param output Приёмник статуса подготовки, заимствованный на время
     * вызова.
     * @return true после передачи снимка воркеру. При ошибке подготовки
     * возвращает false и оставляет изменения в RAM для повторного сохранения.
     */
    bool prepare(persistence::Reservation &slot, DeviceRegistry &registry,
                 cli::ICliOutputSink &output);
    /// Учитывает результат фиксации на потоке реактора и сообщает его
    /// пользователю.
    void acknowledge(const persistence::SaveResult &result,
                     cli::ICliOutputSink &output);
    /// Сохраняет рабочие файлы при аварийном выходе до штатного close().
    void preserveWorkspace() { workspace_.preserve(); }
    /** @pre Воркер остановлен, все результаты переданы в acknowledge().
     * @param final_queued Финальный снимок удалось передать воркеру.
     * @param output Приёмник пути к рабочим файлам при отказе.
     * @return true после фиксации последней ревизии и успешного закрытия графа.
     */
    bool close(bool final_queued, cli::ICliOutputSink &output);

  private:
    persistence::StateLock lock_;
    std::optional<persistence::CommittedGeneration> saved_;
    platform::TemporaryDirectory workspace_;
    SQLiteDeviceStorage inventory_;
    persistence::DeviceStateStore database_;
    ontology::LadybugOntologyStorage graph_;
    persistence::SaveWorker worker_;
    persistence::Revision revision_, confirmed_;
    std::size_t pending_saves_ = 0;
    bool unsaved_ = false;
    bool last_save_success_ = true;
};

} // namespace smart_home::runtime
