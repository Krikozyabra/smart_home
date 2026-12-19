/** @file VoiceRuntimeStack.h
 * @brief Владение моделями, аудиоустройствами и голосовым конвейером.
 */
#pragma once

#include "RuntimeConfig.h"
#include "audio/AlsaAudioCapture.h"
#include "audio/AlsaAudioPlayback.h"
#include "nlu/CascadeNluEngine.h"
#include "oww/OpenWakeWordDetector.h"
#include "stt/SherpaSttRecognizer.h"
#include "tts/SileroTtsSynthesizer.h"
#include "voice/VoicePipeline.h"

namespace smart_home::runtime {
/// Реальные устройства и модели живут дольше заимствующего их конвейера.
class VoiceRuntimeStack {
  public:
    /** @param settings Проверенные настройки PCM и моделей.
     * @param reactor Реактор доставки голосовых событий.
     * @param bus Шина, переданная конвейеру вместе с реактором.
     * @pre Реактор и шина живут дольше стека.
     * @throws std::exception При ошибке инициализации адаптеров или моделей.
     */
    VoiceRuntimeStack(const VoiceSettings &settings, events::Reactor &reactor,
                      events::EventBus &bus);
    /// @return Конвейер, доступный до разрушения стека. Жизненным циклом
    /// управляет поток реактора.
    voice::VoicePipeline &pipeline() { return pipeline_; }
    /// Сохраняет подтверждённые фразы после остановки конвейера.
    /// Ошибку записи получает вызывающий код до освобождения StateLock.
    void flushCommandPool() { nlu_.flushCommandPool(); }

  private:
    audio::AlsaAudioCapture capture_;
    audio::AlsaAudioPlayback playback_;
    oww::OpenWakeWordDetector oww_;
    stt::SherpaSttRecognizer stt_;
    nlu::CascadeNluEngine nlu_;
    tts::SileroTtsSynthesizer tts_;
    voice::VoicePipeline pipeline_;
};
} // namespace smart_home::runtime
