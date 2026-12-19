#pragma once

#include "audio/AudioTypes.h"
#include "voice/VoiceConfig.h"

namespace smart_home::voice::detail {

inline constexpr int CaptureRateHz = 16000;
inline constexpr int FrameDurationMs = 80;

class VadStateMachine {
  public:
    enum class Result { Continue, SpeechStarted, Complete, Truncated };

    explicit VadStateMachine(const VoiceConfig &config);
    void reset() noexcept;
    void remember(const audio::PcmSamples &frame);
    // На границе окна проверяем начало речи только по отсчётам внутри
    // окна, сохраняя в буфере полный кадр для распознавания.
    Result consume(const audio::PcmSamples &frame, std::size_t first = 0,
                   std::size_t last = CaptureRateHz * FrameDurationMs / 1000);
    bool hasOnset() const noexcept { return loud_frames_ != 0; }
    const std::int16_t *data() const noexcept { return pcm_.data(); }
    std::size_t size() const noexcept { return utterance_size_; }

  private:
    void append(const audio::PcmSamples &frame);
    void restoreHistory();

    audio::PcmSamples pcm_;
    const std::size_t pre_roll_limit_frames_;
    const float threshold_;
    const int onset_frames_;
    const int hangover_ms_;
    std::size_t history_head_ = 0;
    std::size_t history_frames_ = 0;
    std::size_t utterance_size_ = 0;
    int loud_frames_ = 0;
    int silent_ms_ = 0;
};

} // namespace smart_home::voice::detail
