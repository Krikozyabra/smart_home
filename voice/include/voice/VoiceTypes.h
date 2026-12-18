/** @file VoiceTypes.h
 * @brief Состояния голосового цикла и события на потоке реактора.
 */
#pragma once

#include "nlu/NluTypes.h"

#include <chrono>
#include <cstdint>
#include <string>

namespace smart_home::voice {

/** @brief Текущая фаза голосового конвейера. */
enum class VoiceState {
    Stopped,             ///< Конвейер остановлен.
    ListeningWakeWord,   ///< Работает детектор ключевого слова.
    WaitingSpeechOnset,  ///< Ожидается начало запроса после ключевого слова.
    CapturingSpeech,     ///< VAD записывает подтверждённую речь.
    ProcessingTurn,      ///< Инференс или ожидание ответа от приложения.
    Speaking,            ///< Вывод речи и выдержка защитной паузы.
    WaitingClarifyOnset, ///< Ожидается ответ на вопрос без ключевого слова.
    Failed               ///< Сбой завершил рабочие потоки.
};

/** @brief Итог интерпретации с данными для выполнения хода приложением. */
struct VoiceTurnCompletedEvent {
    std::uint64_t turn_id;          ///< Идентификатор для completeTurn().
    std::string transcript;         ///< Текст, возвращённый STT в UTF-8.
    nlu::NluResult nlu_result;      ///< Собственный результат интерпретации.
    bool truncated_by_max_duration; ///< PCM достиг предельной длительности.
    /// Абсолютный срок completeTurn(), включая ожидание в очереди реактора.
    std::chrono::steady_clock::time_point response_deadline{};
};

/** @brief На озвученный вопрос не получен распознанный ответ. */
struct VoiceClarifyTimedOutEvent {
    std::uint64_t turn_id; ///< Идентификатор хода, в котором задан вопрос.
};

/** @brief Первая ошибка запуска оборудования или выполнения конвейера. */
struct VoiceErrorEvent {
    std::string stage;   ///< Этап: start, capture, wake_word, stt, nlu, tts,
                         ///< playback или reactor.
    std::string message; ///< Диагностика исходного исключения.
};

} // namespace smart_home::voice
