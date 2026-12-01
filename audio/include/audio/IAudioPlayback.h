/** @file IAudioPlayback.h
 * @brief Синхронное воспроизведение interleaved PCM16.
 */
#pragma once

#include "audio/PlaybackConfig.h"

#include <cstddef>
#include <cstdint>

namespace smart_home::audio {

/**
 * @brief Воспроизводит буфер signed PCM16 в порядке байтов хоста.
 * @details Одновременно доступен один вызов play(). stop() и getConfig()
 * допускаются из другого потока. Перед уничтожением завершите все вызовы.
 */
class IAudioPlayback {
  public:
    virtual ~IAudioPlayback() = default;

    /** @return Собственная копия неизменяемых настроек. */
    virtual PlaybackConfig getConfig() const = 0;

    /**
     * @brief Воспроизводит отсчёты до опустошения устройства или остановки.
     * @param pcm_data Заимствованный буфер, действительный до возврата.
     * @param sample_count Количество отсчётов всех каналов. Ноль — no-op.
     * @throws std::invalid_argument Ненулевой размер с nullptr, некратный
     * каналам или непредставимый размер.
     * @throws std::logic_error Воспроизведение уже выполняется.
     * @throws std::runtime_error Сбой устройства.
     */
    virtual void play(const std::int16_t *pcm_data,
                      std::size_t sample_count) = 0;

    /**
     * @brief Запрашивает немедленное прерывание активного play() без ожидания.
     * @details При успешном прерывании play() возвращается штатно. Если
     * активного воспроизведения нет, запрос не влияет на следующий play().
     */
    virtual void stop() noexcept = 0;
};

} // namespace smart_home::audio
