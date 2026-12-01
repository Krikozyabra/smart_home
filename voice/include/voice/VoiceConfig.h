/** @file VoiceConfig.h
 * @brief Настройки порогов, времени и кэша голосового конвейера.
 */
#pragma once

#include <string>
#include <vector>

namespace smart_home::voice {

/** @brief Параметры обработки кадров PCM16 длительностью 80 мс. */
struct VoiceConfig {
    float wake_threshold = 0.5f; ///< Порог OWW в (0, 1].
    float vad_energy_threshold =
        0.02f;                         ///< Порог нормализованного RMS в (0, 1].
    int vad_onset_frames = 2;          ///< Число кадров подряд для начала речи.
    int vad_pre_roll_ms = 240;         ///< Предзапись, кратно 80 мс.
    int vad_onset_timeout_ms = 5000;   ///< Ожидание начала речи после OWW, мс.
    int vad_silence_hangover_ms = 800; ///< Тишина для окончания речи, мс.
    int max_utterance_seconds = 30;    ///< Предел буфера высказывания, 1–30 с.
    int turn_response_timeout_ms = 5000;  ///< Ожидание ответа приложения, мс.
    int clarify_listen_timeout_ms = 5000; ///< Ожидание начала уточнения, мс.
    int post_playback_guard_ms = 160;     ///< Пауза после TTS, кратно 80 мс.
    bool half_duplex_playback =
        true; ///< false требует внешнего аппаратного AEC.
    std::vector<std::string> cached_phrases{
        "Я не рассл+ышал."}; ///< Фразы UTF-8.
};

/**
 * @brief Проверяет настройки без открытия ресурсов и запуска потоков.
 * @throws std::invalid_argument Некорректный порог, размер, время или фраза.
 */
void validateConfig(const VoiceConfig &config);

} // namespace smart_home::voice
