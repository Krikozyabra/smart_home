/** @file VoiceOrchestrator.h
 * @brief Обработка событий голосового хода на потоке реактора.
 */
#pragma once

#include "DeviceController.h"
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
     * @pre Все четыре зависимости живут дольше оркестратора.
     */
    VoiceOrchestrator(voice::VoicePipeline &pipeline, DeviceController &devices,
                      events::EventBus &bus, cli::ICliOutputSink &output);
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
    void onError(const voice::VoiceErrorEvent &event);
    voice::VoicePipeline &pipeline_;
    DeviceController &devices_;
    cli::ICliOutputSink &output_;
    std::optional<std::uint64_t> question_turn_;
    events::Subscription turn_, timeout_, error_, home_changed_;
};
} // namespace smart_home::runtime
