/** @file VoicePipeline.h
 * @brief Управление асинхронным голосовым циклом.
 */
#pragma once

#include "audio/IAudioCapture.h"
#include "audio/IAudioPlayback.h"
#include "events/Reactor.h"
#include "nlu/INluEngine.h"
#include "oww/IOpenWakeWord.h"
#include "stt/ISttRecognizer.h"
#include "tts/ITtsSynthesizer.h"
#include "voice/VoiceConfig.h"
#include "voice/VoiceTypes.h"

#include <memory>
#include <optional>

namespace smart_home::voice {

namespace detail {
struct VoiceTestAccess;
}

/**
 * @brief Связывает захват, распознавание и озвучивание через события реактора.
 * @details Зависимости принадлежат вызывающему и живут дольше конвейера.
 * На время работы конвейер единолично управляет аудиоустройствами и моделями.
 * Публичные методы потокобезопасны. start() и stop() вызываются вне рабочих
 * потоков конвейера. Перед уничтожением экземпляра внешние
 * вызовы должны завершиться. Уже опубликованные в очередь реактора события
 * могут быть доставлены после остановки.
 */
class VoicePipeline {
  public:
    /**
     * @brief Проверяет настройки и сохраняет ссылки на зависимости.
     * @throws std::invalid_argument Некорректная конфигурация Voice.
     */
    VoicePipeline(VoiceConfig config, audio::IAudioCapture &capture,
                  audio::IAudioPlayback &playback,
                  oww::IOpenWakeWord &wake_word, stt::ISttRecognizer &stt,
                  nlu::INluEngine &nlu, tts::ITtsSynthesizer &tts,
                  events::Reactor &reactor, events::EventBus &bus);
    ~VoicePipeline() noexcept; ///< Останавливает и присоединяет рабочие потоки.

    VoicePipeline(const VoicePipeline &) = delete;
    VoicePipeline &operator=(const VoicePipeline &) = delete;

    /**
     * @brief Проверяет форматы, дожидается предсинтеза фраз и запускает захват.
     * @details Повтор во время работы безопасен. После сбоя рабочего потока
     * вызовите stop() перед повторным запуском. start() и stop() сериализуются.
     * @throws std::invalid_argument Несовместимый формат захвата или вывода.
     * @throws std::logic_error После сбоя ещё не вызван stop().
     * @throws std::exception Ошибка запуска устройства, потока или TTS.
     */
    void start();

    /**
     * @brief Прерывает захват и воспроизведение, очищает очередь и ждёт потоки.
     * @details Повтор безопасен. Уже начатые синхронные вызовы моделей
     * завершаются перед возвратом.
     */
    void stop() noexcept;

    /** @brief Публикует снимок для следующего вызова NLU, передавая владение.
     */
    void updateHomeContext(nlu::HomeContextSnapshot snapshot);

    /** @brief Обновляет данные уточнения для следующего вызова NLU. */
    void
    setPendingClarification(std::optional<nlu::PendingClarification> pending);

    /** @brief Передаёт рабочему потоку политику для следующего вызова NLU. */
    void setAmbiguityPolicy(nlu::AmbiguityPolicy policy);

    /**
     * @brief Завершает текущий ход и ставит непустой ответ UTF-8 в очередь.
     * @details При expect_clarification после озвучивания вопроса ожидается
     * ответ без ключевого слова. Передайте его контекст через
     * setPendingClarification() до completeTurn(). Для исполнимой догадки
     * allow_cancel открывает пять секунд на отмену после ответа, в том числе
     * пустого. Уточнение имеет приоритет. Учитывается только первый ответ
     * с текущим идентификатором, полученный до тайм-аута.
     */
    void completeTurn(std::uint64_t turn_id, std::string reply_text,
                      bool expect_clarification = false,
                      bool allow_cancel = false);

    /** @brief Передаёт решение для VoiceCancelEvent с исходом Elapsed.
     * @details Поток NLU применяет первое своевременное решение для turn_id.
     * Чужое, просроченное или повторное решение игнорируется. Без решения
     * до указанного в событии срока догадка отбрасывается.
     */
    void resolveGuess(std::uint64_t turn_id, bool confirmed);

    /**
     * @brief Ставит объявление UTF-8 в очередь воспроизведения.
     * @details Пустой текст и вызов вне запущенного цикла пропускаются.
     */
    void speak(std::string text);

    /** @return Состояние на момент вызова. */
    VoiceState state() const noexcept;

  private:
    friend struct detail::VoiceTestAccess;
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace smart_home::voice
