/** @file PlaybackConfig.h
 * @brief Формат PCM и выходное устройство ALSA.
 */
#pragma once

#include "audio/AudioConfig.h"

namespace smart_home::audio {

/** @brief Неизменяемые после создания настройки воспроизведения PCM16. */
struct PlaybackConfig {
    std::string device_name = "default"; ///< Непустое имя PCM ALSA без NUL.
    int sample_rate_hz = 24000;          ///< Положительная точная частота, Гц.
    Channels channels = Channels::Mono; ///< Mono или interleaved Stereo (L, R).
};

/**
 * @brief Проверяет настройки без открытия устройства.
 * @throws std::invalid_argument Некорректное имя, частота или число каналов.
 */
void validatePlaybackConfig(const PlaybackConfig &config);

} // namespace smart_home::audio
