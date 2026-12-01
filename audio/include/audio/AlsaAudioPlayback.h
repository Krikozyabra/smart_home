/** @file AlsaAudioPlayback.h
 * @brief Реализация воспроизведения PCM16 через ALSA.
 */
#pragma once

#include "audio/IAudioPlayback.h"

#include <memory>

namespace smart_home::audio {
namespace detail {
struct PlaybackTestAccess;
}

/** @brief Выход ALSA с точным форматом и прерываемым ожиданием устройства. */
class AlsaAudioPlayback final : public IAudioPlayback {
  public:
    /**
     * @brief Проверяет настройки, открывает и настраивает ALSA PCM.
     * @throws std::invalid_argument Некорректные настройки.
     * @throws std::runtime_error Устройство недоступно или формат не
     * поддерживается.
     */
    explicit AlsaAudioPlayback(PlaybackConfig config = {});
    ~AlsaAudioPlayback() override;

    AlsaAudioPlayback(const AlsaAudioPlayback &) = delete;
    AlsaAudioPlayback &operator=(const AlsaAudioPlayback &) = delete;

    PlaybackConfig getConfig() const override; ///< См. IAudioPlayback.
    void play(const std::int16_t *pcm_data, std::size_t sample_count) override;
    void stop() noexcept override; ///< См. IAudioPlayback.

  private:
    struct Impl;
    explicit AlsaAudioPlayback(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
    friend struct detail::PlaybackTestAccess;
};

} // namespace smart_home::audio
