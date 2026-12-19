#include "VadStateMachine.h"
#include "oww/IOpenWakeWord.h"

#include <algorithm>
#include <cmath>

namespace smart_home::voice::detail {
namespace {

using oww::FrameSamples;
static_assert(FrameSamples == CaptureRateHz * FrameDurationMs / 1000);

std::size_t preRollLimit(const VoiceConfig &config, std::size_t samples) {
    const auto requested =
        static_cast<std::size_t>(config.vad_pre_roll_ms / FrameDurationMs);
    const auto onset = static_cast<std::size_t>(config.vad_onset_frames);
    const auto full_frames = samples / FrameSamples;
    // Keep space for the beginning of the confirmed speech if the requested
    // pre-roll and onset together exceed the configured utterance cap.
    return std::min(requested, full_frames - std::min(full_frames, onset));
}

} // namespace

VadStateMachine::VadStateMachine(const VoiceConfig &config)
    : pcm_(static_cast<std::size_t>(config.max_utterance_seconds) *
           CaptureRateHz),
      pre_roll_limit_frames_(preRollLimit(config, pcm_.size())),
      threshold_(config.vad_energy_threshold),
      onset_frames_(config.vad_onset_frames),
      hangover_ms_(config.vad_silence_hangover_ms) {}

void VadStateMachine::reset() noexcept {
    history_head_ = history_frames_ = utterance_size_ = 0;
    loud_frames_ = silent_ms_ = 0;
}

void VadStateMachine::remember(const audio::PcmSamples &frame) {
    if (pre_roll_limit_frames_ == 0)
        return;
    const auto slot =
        (history_head_ + history_frames_) % pre_roll_limit_frames_;
    std::copy(frame.begin(), frame.end(), pcm_.begin() + slot * FrameSamples);
    if (history_frames_ < pre_roll_limit_frames_)
        ++history_frames_;
    else
        history_head_ = (history_head_ + 1) % pre_roll_limit_frames_;
}

void VadStateMachine::append(const audio::PcmSamples &frame) {
    const auto count = std::min(frame.size(), pcm_.size() - utterance_size_);
    std::copy_n(frame.begin(), count, pcm_.begin() + utterance_size_);
    utterance_size_ += count;
}

void VadStateMachine::restoreHistory() {
    history_head_ = 0;
    history_frames_ =
        std::min(pre_roll_limit_frames_, utterance_size_ / FrameSamples);
    const auto retained = history_frames_ * FrameSamples;
    if (retained > 0 && retained < utterance_size_)
        std::move(pcm_.begin() + utterance_size_ - retained,
                  pcm_.begin() + utterance_size_, pcm_.begin());
    utterance_size_ = 0;
    loud_frames_ = 0;
}

VadStateMachine::Result VadStateMachine::consume(const audio::PcmSamples &frame,
                                                 std::size_t first,
                                                 std::size_t last) {
    double squares = 0.0;
    for (auto i = first; i < last; ++i) {
        const double normalized = frame[i] / 32768.0;
        squares += normalized * normalized;
    }
    const bool speech =
        first < last && std::sqrt(squares / (last - first)) >= threshold_;
    if (loud_frames_ < onset_frames_) {
        if (!speech) {
            if (loud_frames_ > 0)
                restoreHistory();
            remember(frame);
            return Result::Continue;
        }
        if (loud_frames_ == 0) {
            utterance_size_ = history_frames_ * FrameSamples;
            std::rotate(pcm_.begin(),
                        pcm_.begin() + history_head_ * FrameSamples,
                        pcm_.begin() + utterance_size_);
        }
        append(frame);
        if (++loud_frames_ < onset_frames_)
            return Result::Continue;
        return utterance_size_ == pcm_.size() ? Result::Truncated
                                              : Result::SpeechStarted;
    }

    append(frame);
    if (utterance_size_ == pcm_.size())
        return Result::Truncated;
    silent_ms_ = speech ? 0 : silent_ms_ + FrameDurationMs;
    return silent_ms_ >= hangover_ms_ ? Result::Complete : Result::Continue;
}

} // namespace smart_home::voice::detail
