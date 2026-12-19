/** @file VoiceOrchestrator.h
 * @brief Обработка событий голосового хода на потоке реактора.
 */
#pragma once

#include "ActionPlanExecutor.h"
#include "voice/VoicePipeline.h"

namespace smart_home::runtime {
/// Владеет подписками на события. Создание, вызовы и разрушение выполняются на
/// потоке реактора.
class VoiceOrchestrator {
  public:
    /** @param pipeline Конвейер, которым управляет оркестратор.
     * @param devices Контроллер для выполнения плана и получения снимка дома.
     * @param bus Шина доставки событий на потоке реактора.
     * @param output Приёмник диагностики и статусов сохранения.
     * @param reactor Реактор для событий и срока выполнения сервисов.
     * @param settings Реестр и сценарии текущего запуска.
     * @pre Все зависимости живут дольше оркестратора.
     */
    VoiceOrchestrator(voice::VoicePipeline &pipeline, DeviceController &devices,
                      events::EventBus &bus, cli::ICliOutputSink &output,
                      events::Reactor &reactor, const ActionSettings &settings);
    ~VoiceOrchestrator();
    /** @brief Передаёт начальный снимок и запускает обработку аудио.
     * @pre Вызывается один раз после создания оркестратора.
     * @throws std::exception При ошибке получения снимка или запуска конвейера.
     */
    void start();
    /// Завершает работу потоков конвейера и снимает подписки. Допускает
    /// повторный вызов.
    void stop() noexcept;

  private:
    void onTurn(const voice::VoiceTurnCompletedEvent &event);
    void onCancel(const voice::VoiceCancelEvent &event);
    void onWrite(const PropertyWriteEvent &event);
    void onReports(const PropertyReportBatch &batch);
    void onSave(bool succeeded);
    void retryUndo();
    void decide();
    void onError(const voice::VoiceErrorEvent &event);
    voice::VoicePipeline &pipeline_;
    DeviceController &devices_;
    cli::ICliOutputSink &output_;
    ActionPlanExecutor executor_;
    std::optional<VoiceExecution> guess_;
    // Отменённые сетевые записи ждут только подтверждения для компенсации.
    // В обучение и журнал следующей команды они не попадают.
    std::optional<VoiceExecution> late_undo_;
    std::optional<std::uint64_t> question_turn_;
    std::uint64_t last_turn_ = 0;
    events::Subscription turn_, timeout_, error_, home_changed_, cancel_,
        write_, reports_, saved_;
};
} // namespace smart_home::runtime
