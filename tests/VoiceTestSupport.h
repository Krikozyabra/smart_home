#pragma once

#include "../voice/src/Testing.h"
#include "TestUtil.h"
#include "voice/VoicePipeline.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <initializer_list>
#include <mutex>
#include <utility>
#include <vector>

namespace voice_test {
using namespace smart_home;
using namespace smart_home::voice;
using namespace std::chrono_literals;

constexpr std::int16_t Wake = -32000;
constexpr char Fallback[] = u8"Я не рассл+ышал.";

struct WindowClock {
    using Clock = std::chrono::steady_clock;
    std::atomic<int> ms{0};
    Clock::time_point at(int offset) const {
        return Clock::time_point{1s + std::chrono::milliseconds(offset)};
    }
    void attach(VoicePipeline &pipeline) {
        smart_home::voice::detail::VoiceTestAccess::setWindowClock(
            pipeline, [this] { return at(ms.load()); });
    }
};

template <typename Value> class Observations {
  public:
    void add(Value value) {
        std::lock_guard<std::mutex> lock(mutex_);
        values_.push_back(std::move(value));
        changed_.notify_all();
    }
    void await(std::size_t count) {
        std::unique_lock<std::mutex> lock(mutex_);
        require(changed_.wait_for(lock, 2s,
                                  [&] { return values_.size() >= count; }),
                "timed out waiting for a worker observation");
    }
    std::vector<Value> copy() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return values_;
    }

  private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<Value> values_;
};

class Capture final : public audio::IAudioCapture {
  public:
    audio::AudioConfig getConfig() const override { return config; }
    void startContinuous() override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++starts;
        newSessionLocked();
    }
    void stopContinuous() override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stops;
            changed_.notify_all();
        }
        rethrowIfFailed();
    }
    audio::PcmSamples recordFor(std::chrono::milliseconds) override {
        throw std::logic_error("unexpected one-shot recording");
    }
    audio::AudioSnapshot snapshot() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto result = snapshot_;
        for (const auto level : after_snapshot_)
            appendLocked(1, level);
        after_snapshot_.clear();
        ++reads_;
        changed_.notify_all();
        return result;
    }
    void rethrowIfFailed() const override {
        if (failed)
            throw std::runtime_error("capture failed");
    }
    void add(std::initializer_list<std::int16_t> levels) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto level : levels)
            appendLocked(1, level);
    }
    void addAfterNextSnapshot(std::initializer_list<std::int16_t> levels) {
        std::lock_guard<std::mutex> lock(mutex_);
        after_snapshot_.assign(levels);
    }
    void addAt(std::chrono::steady_clock::time_point stamp,
               std::initializer_list<std::int16_t> levels) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto level : levels) {
            appendLocked(1, level);
            snapshot_.frames.back().published_at = stamp;
            stamp += 80ms;
        }
    }
    void repeat(std::size_t count, std::int16_t level) {
        std::lock_guard<std::mutex> lock(mutex_);
        appendLocked(count, level);
    }
    void addTransition(std::chrono::steady_clock::time_point stamp,
                       std::size_t silent_samples, std::int16_t loud) {
        std::lock_guard<std::mutex> lock(mutex_);
        appendLocked(1, loud);
        auto &frame = snapshot_.frames.back();
        frame.published_at = stamp;
        std::fill_n(frame.samples.begin(), silent_samples, 0);
    }
    void skip() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++next_;
    }
    void newSession() {
        std::lock_guard<std::mutex> lock(mutex_);
        newSessionLocked();
    }
    void awaitSnapshot() {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto reads = reads_;
        require(changed_.wait_for(lock, 2s, [&] { return reads_ > reads; }),
                "timed out waiting for a capture snapshot");
    }
    template <typename Predicate> bool await(Predicate predicate) {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto end = std::chrono::steady_clock::now() + 2s;
        while (!predicate()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= end)
                return false;
            changed_.wait_until(lock, std::min(end, now + 20ms));
        }
        return true;
    }

    audio::AudioConfig config;
    std::atomic<int> starts{0};
    std::atomic<int> stops{0};
    std::atomic<bool> failed{false};

  private:
    void appendLocked(std::size_t count, std::int16_t level) const {
        for (std::size_t i = 0; i < count; ++i)
            snapshot_.frames.push_back(
                {next_++, audio::PcmSamples(oww::FrameSamples, level)});
        if (snapshot_.frames.size() > config.buffer_capacity_frames)
            snapshot_.frames.erase(snapshot_.frames.begin(),
                                   snapshot_.frames.end() -
                                       config.buffer_capacity_frames);
    }
    void newSessionLocked() {
        ++snapshot_.session_id;
        snapshot_.frames.clear();
        after_snapshot_.clear();
        next_ = 0;
    }

    mutable std::mutex mutex_;
    mutable std::condition_variable changed_;
    mutable std::size_t reads_ = 0;
    mutable std::uint64_t next_ = 0;
    mutable audio::AudioSnapshot snapshot_;
    mutable std::vector<std::int16_t> after_snapshot_;
};

class WakeWord final : public oww::IOpenWakeWord {
  public:
    const std::string &getModelPath() const noexcept override {
        return model_path_;
    }
    float processFrame(const std::int16_t *frame) override {
        if (failed)
            throw std::runtime_error("OWW failed");
        frames.add(frame[0]);
        return frame[0] == Wake ? 0.9f : 0.0f;
    }
    void reset() override { ++resets; }

    Observations<std::int16_t> frames;
    std::atomic<int> resets{0};
    std::atomic<bool> failed{false};

  private:
    std::string model_path_;
};

class Recognizer final : public stt::ISttRecognizer {
  public:
    const stt::SttConfig &getConfig() const noexcept override {
        return config_;
    }
    stt::SttResult recognize(const std::int16_t *pcm,
                             std::size_t count) override {
        if (failed)
            throw std::runtime_error("STT failed");
        samples.add(audio::PcmSamples(pcm, pcm + count));
        std::unique_lock<std::mutex> lock(mutex_);
        ready_.wait(lock, [this] { return !held_; });
        stt::SttResult result;
        if (script.empty()) {
            result.text = u8"команда";
        } else {
            result.text = std::move(script.front());
            script.pop_front();
        }
        return result;
    }
    void hold(bool held) {
        std::lock_guard<std::mutex> lock(mutex_);
        held_ = held;
        ready_.notify_all();
    }

    Observations<audio::PcmSamples> samples;
    std::deque<std::string> script;
    std::atomic<bool> failed{false};

  private:
    stt::SttConfig config_;
    std::mutex mutex_;
    std::condition_variable ready_;
    bool held_ = false;
};

class Synthesizer final : public tts::ITtsSynthesizer {
  public:
    const tts::TtsConfig &getConfig() const noexcept override {
        return config_;
    }

    tts::TtsAudio synthesize(std::string_view text) override {
        if (failed)
            throw std::runtime_error("TTS failed");
        phrases.add(std::string(text));
        tts::TtsAudio result;
        result.sample_rate_hz = config_.sample_rate_hz;
        result.samples_pcm16 = {static_cast<std::int16_t>(++calls_)};
        return result;
    }

    Observations<std::string> phrases;
    std::atomic<bool> failed{false};

  private:
    tts::TtsConfig config_;
    int calls_ = 0;
};

class Playback final : public audio::IAudioPlayback {
  public:
    audio::PlaybackConfig getConfig() const override { return config; }
    void play(const std::int16_t *pcm, std::size_t size) override {
        require(size == 1, "expected one fake TTS sample");
        if (failed)
            throw std::runtime_error("playback failed");
        std::unique_lock<std::mutex> lock(mutex_);
        entered.add(pcm[0]);
        if (defer_activation)
            changed_.wait(lock, [&] { return stops_ > 0; });
        active_ = true;
        playing.add(pcm[0]);
        changed_.wait(lock, [&] { return !held || allowed_ > 0 || !active_; });
        if (allowed_ > 0)
            --allowed_;
        active_ = false;
        finished.add(pcm[0]);
    }
    void stop() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stops_;
        if (active_)
            ++interrupted;
        active_ = false;
        changed_.notify_all();
    }
    void finishOne() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++allowed_;
        changed_.notify_all();
    }

    audio::PlaybackConfig config;
    bool held = false;
    bool defer_activation = false;
    Observations<std::int16_t> entered, playing, finished;
    std::atomic<int> interrupted{0};
    std::atomic<bool> failed{false};

  private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool active_ = false;
    int stops_ = 0;
    int allowed_ = 0;
};

inline VoiceConfig testConfig() {
    VoiceConfig config;
    config.vad_silence_hangover_ms = 160;
    config.post_playback_guard_ms = 0;
    return config;
}
} // namespace voice_test
