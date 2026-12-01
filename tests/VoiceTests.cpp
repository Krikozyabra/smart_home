#include "TestUtil.h"
#include "voice/VoicePipeline.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

using namespace smart_home;
using namespace smart_home::voice;
using namespace std::chrono_literals;

namespace {

constexpr std::int16_t Wake = -32000;
constexpr char Fallback[] = u8"Я не рассл+ышал.";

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
        ++reads_;
        changed_.notify_all();
        return snapshot_;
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
    void repeat(std::size_t count, std::int16_t level) {
        std::lock_guard<std::mutex> lock(mutex_);
        appendLocked(count, level);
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
        while (!predicate() && std::chrono::steady_clock::now() < end)
            changed_.wait_for(lock, 20ms);
        return predicate();
    }

    audio::AudioConfig config;
    std::atomic<int> starts{0};
    std::atomic<int> stops{0};
    std::atomic<bool> failed{false};

  private:
    void appendLocked(std::size_t count, std::int16_t level) {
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
        next_ = 0;
    }

    mutable std::mutex mutex_;
    mutable std::condition_variable changed_;
    mutable std::size_t reads_ = 0;
    std::uint64_t next_ = 0;
    audio::AudioSnapshot snapshot_;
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

class Nlu final : public nlu::INluEngine {
  public:
    struct Request {
        std::string text;
        std::uint64_t revision;
        std::optional<nlu::PendingClarification> pending;
        nlu::AmbiguityPolicy policy;
    };

    nlu::NluResult interpret(
        std::string_view text, const nlu::HomeContextSnapshot &context,
        const std::optional<nlu::PendingClarification> &pending) override {
        if (failed)
            throw std::runtime_error("NLU failed");
        requests.add(
            {std::string(text), context.state_revision, pending, policy_});
        nlu::NluResult result;
        result.used_stage = nlu::NluStage::FastRouter;
        result.actions.emplace_back(nlu::RejectAction{u8"Пример"});
        return result;
    }
    void setAmbiguityPolicy(nlu::AmbiguityPolicy policy) noexcept override {
        policy_ = policy;
    }
    nlu::AmbiguityPolicy ambiguityPolicy() const noexcept override {
        return policy_;
    }

    Observations<Request> requests;
    std::atomic<bool> failed{false};

  private:
    nlu::AmbiguityPolicy policy_ = nlu::AmbiguityPolicy::Clarify;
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

VoiceConfig testConfig() {
    VoiceConfig config;
    config.vad_silence_hangover_ms = 160;
    config.post_playback_guard_ms = 0;
    return config;
}

class Harness {
  public:
    explicit Harness(VoiceConfig config = testConfig())
        : pipeline(std::move(config), capture, playback, wake, stt, nlu, tts,
                   reactor, bus),
          turn_sub(
              bus.subscribe<VoiceTurnCompletedEvent>([this](const auto &event) {
                  require(std::this_thread::get_id() == owner,
                          "turn bypassed Reactor thread");
                  turns.push_back(event);
              })),
          timeout_sub(bus.subscribe<VoiceClarifyTimedOutEvent>(
              [this](const auto &event) { timeouts.push_back(event); })),
          error_sub(bus.subscribe<VoiceErrorEvent>(
              [this](const auto &event) { errors.push_back(event); })) {}

    void awaitState(VoiceState expected) {
        require(capture.await([&] { return pipeline.state() == expected; }),
                "unexpected pipeline state, expected " +
                    std::to_string(static_cast<int>(expected)) + ", observed " +
                    std::to_string(static_cast<int>(pipeline.state())));
    }
    template <typename Event>
    void await(const std::vector<Event> &events, std::size_t count = 1) {
        const auto end = std::chrono::steady_clock::now() + 2s;
        while (events.size() < count && std::chrono::steady_clock::now() < end)
            reactor.step(50);
        require(events.size() == count,
                "unexpected number of posted voice events");
    }
    void command() { capture.add({Wake, 3200, 3200, 0, 0}); }
    void askQuestion() {
        command();
        await(turns);
        nlu::PendingClarification pending;
        pending.clarification_id = 7;
        pipeline.setPendingClarification(pending);
        pipeline.completeTurn(turns.front().turn_id, u8"Какую комнату?", true);
        awaitState(VoiceState::WaitingClarifyOnset);
    }

    Capture capture;
    Playback playback;
    WakeWord wake;
    Recognizer stt;
    Nlu nlu;
    Synthesizer tts;
    const std::thread::id owner = std::this_thread::get_id();
    events::Reactor reactor;
    events::EventBus bus;
    VoicePipeline pipeline;
    std::vector<VoiceTurnCompletedEvent> turns;
    std::vector<VoiceClarifyTimedOutEvent> timeouts;
    std::vector<VoiceErrorEvent> errors;
    events::Subscription turn_sub, timeout_sub, error_sub;
};

void validateConfiguration() {
    validateConfig(VoiceConfig{});
    const auto invalid = [](auto field, auto value) {
        VoiceConfig config;
        config.*field = value;
        expectException<std::invalid_argument>([&] { validateConfig(config); });
    };
    invalid(&VoiceConfig::wake_threshold,
            std::numeric_limits<float>::quiet_NaN());
    invalid(&VoiceConfig::wake_threshold, 0.0f);
    invalid(&VoiceConfig::vad_energy_threshold, 1.01f);
    invalid(&VoiceConfig::vad_energy_threshold,
            std::numeric_limits<float>::infinity());
    invalid(&VoiceConfig::vad_onset_frames, 0);
    invalid(&VoiceConfig::vad_pre_roll_ms, 161);
    invalid(&VoiceConfig::vad_pre_roll_ms, -80);
    invalid(&VoiceConfig::vad_onset_timeout_ms, 0);
    invalid(&VoiceConfig::vad_silence_hangover_ms, -1);
    invalid(&VoiceConfig::turn_response_timeout_ms, 0);
    invalid(&VoiceConfig::clarify_listen_timeout_ms, -1);
    invalid(&VoiceConfig::post_playback_guard_ms, 15);
    invalid(&VoiceConfig::max_utterance_seconds, 0);
    invalid(&VoiceConfig::max_utterance_seconds, 31);
    for (const char *phrase : {"", "\x80", "\xc0\xaf", "\xe2\x82",
                               "\xed\xa0\x80", "\xf4\x90\x80\x80"})
        invalid(&VoiceConfig::cached_phrases, std::vector<std::string>{phrase});
    VoiceConfig good;
    good.cached_phrases = {u8"Готово", u8"🔊"};
    good.vad_pre_roll_ms = good.post_playback_guard_ms = 0;
    good.wake_threshold = good.vad_energy_threshold = 1.0f;
    good.vad_silence_hangover_ms = 101;
    validateConfig(good);
}

void lifecycleAndFormats() {
    Harness h;
    require(h.capture.starts == 0 && h.tts.phrases.copy().empty() &&
                h.pipeline.state() == VoiceState::Stopped,
            "constructor started work");
    const auto invalidFormat = [&] {
        expectException<std::invalid_argument>([&] { h.pipeline.start(); });
        require(h.capture.starts == 0 && h.tts.phrases.copy().empty(),
                "invalid format started work");
    };
    h.capture.config.sample_rate_hz = 24000;
    invalidFormat();
    h.capture.config = {};
    h.capture.config.frame_duration = 40ms;
    invalidFormat();
    h.capture.config = {};
    h.capture.config.channels = audio::Channels::Stereo;
    invalidFormat();
    h.capture.config = {};
    h.playback.config.sample_rate_hz = 16000;
    invalidFormat();
    h.playback.config = {};
    h.playback.config.channels = audio::Channels::Stereo;
    invalidFormat();
    h.playback.config = {};
    h.pipeline.start();
    h.pipeline.start();
    h.command();
    h.await(h.turns);
    const auto first_id = h.turns.back().turn_id;
    h.pipeline.stop();
    h.pipeline.stop();
    require(h.capture.starts == 1 && h.capture.stops == 1,
            "lifecycle calls were not idempotent");
    h.pipeline.start();
    h.command();
    h.await(h.turns, 2);
    require(h.turns.back().turn_id > first_id && h.capture.starts == 2,
            "restart reused a turn id or did not capture");
}

void shortTurnAndPreRoll() {
    auto config = testConfig();
    config.vad_pre_roll_ms = 160;
    config.vad_energy_threshold = 0.03125f; // A constant PCM level of 1024.
    config.cached_phrases = {u8"Гот+ово.", u8"Гот+ово."};
    Harness h(config);
    h.pipeline.start();
    h.capture.add({10, Wake, 2000, 30});
    h.awaitState(VoiceState::WaitingSpeechOnset);
    h.capture.add({1024, 2000, 0, 3200, 0});
    h.awaitState(VoiceState::CapturingSpeech);
    require(h.stt.samples.copy().empty(), "a single quiet frame ended speech");
    nlu::HomeContextSnapshot snapshot;
    snapshot.state_revision = 52;
    h.pipeline.updateHomeContext(std::move(snapshot));
    h.pipeline.setAmbiguityPolicy(nlu::AmbiguityPolicy::Reject);
    h.capture.add({0});
    h.await(h.turns);

    const auto pcm = h.stt.samples.copy().front();
    const std::vector<std::int16_t> expected{2000, 30,   1024, 2000,
                                             0,    3200, 0,    0};
    require(pcm.size() == expected.size() * oww::FrameSamples,
            "unexpected short utterance length");
    for (std::size_t i = 0; i < expected.size(); ++i)
        require(pcm[i * oww::FrameSamples] == expected[i],
                "wrong pre-roll or utterance order");
    const auto request = h.nlu.requests.copy().front();
    require(request.revision == 52 &&
                request.policy == nlu::AmbiguityPolicy::Reject &&
                request.text == h.turns.front().transcript &&
                !request.pending &&
                h.turns.front().nlu_result.used_stage ==
                    nlu::NluStage::FastRouter &&
                !h.turns.front().truncated_by_max_duration,
            "NLU context or result was lost");

    const auto id = h.turns.front().turn_id;
    h.pipeline.completeTurn(id + 1, u8"Чужой ход.");
    require(h.pipeline.state() == VoiceState::ProcessingTurn,
            "unrelated turn id escaped ProcessingTurn");
    h.pipeline.completeTurn(id, u8"Гот+ово.");
    h.pipeline.completeTurn(id, u8"Повтор.");
    h.playback.finished.await(1);
    h.awaitState(VoiceState::ListeningWakeWord);
    require(
        h.tts.phrases.copy() ==
                std::vector<std::string>{Fallback, u8"Гот+ово."} &&
            h.playback.finished.copy() == std::vector<std::int16_t>{2},
        "reply did not reuse the cached PCM or accepted a duplicate response");
}

void longTurnAndLimit() {
    auto config = testConfig();
    config.vad_pre_roll_ms = 0;
    Harness h(config);
    h.pipeline.start();
    h.capture.add({Wake});
    h.capture.repeat(77, 3200); // 6.16 seconds of speech.
    h.awaitState(VoiceState::CapturingSpeech);
    require(h.stt.samples.copy().empty(), "long speech ended before silence");
    h.capture.add({0, 0});
    h.await(h.turns);
    require(h.stt.samples.copy().front().size() == 79 * oww::FrameSamples &&
                !h.turns.front().truncated_by_max_duration,
            "long utterance was truncated at a fixed window");
    h.pipeline.completeTurn(h.turns.front().turn_id, "", true);
    h.awaitState(VoiceState::ListeningWakeWord);
    require(h.playback.finished.copy().empty(), "empty reply was played");

    config.max_utterance_seconds = 1;
    config.vad_pre_roll_ms = 2000;
    Harness limited(config);
    limited.pipeline.start();
    limited.capture.repeat(15, 20);
    limited.capture.add({Wake, 4000, 4100});
    limited.awaitState(VoiceState::CapturingSpeech);
    limited.capture.add({4200});
    limited.await(limited.turns);
    const auto cut = limited.stt.samples.copy().front();
    require(
        limited.turns.front().truncated_by_max_duration &&
            cut.size() == 16000 && cut.back() == 4200,
        "RAM cap did not preserve the exact PCM limit or truncation marker");
}

void onsetAndTurnTimeouts() {
    auto config = testConfig();
    config.vad_onset_timeout_ms = 200;
    config.turn_response_timeout_ms = 250;
    Harness h(config);
    h.pipeline.start();
    h.capture.add({Wake, 0, 3200, 0}); // One loud frame cannot confirm onset.
    h.awaitState(VoiceState::WaitingSpeechOnset);
    h.awaitState(VoiceState::ListeningWakeWord);
    require(h.turns.empty() && h.stt.samples.copy().empty(),
            "onset timeout produced a turn");
    h.command();
    h.await(h.turns);
    h.awaitState(VoiceState::ListeningWakeWord);
    h.pipeline.completeTurn(h.turns.front().turn_id, u8"Слишком поздно.");
    h.capture.awaitSnapshot();
    require(h.tts.phrases.copy() == std::vector<std::string>{Fallback},
            "expired turn accepted a reply");
}

void clarificationWithLongAnswer() {
    Harness h;
    h.stt.script = {u8"команда", u8"на кухне"};
    h.pipeline.start();
    h.askQuestion();
    const auto oww_frames = h.wake.frames.copy();
    h.capture.repeat(71, 3000);
    h.awaitState(VoiceState::CapturingSpeech);
    h.capture.add({0, 0});
    h.await(h.turns, 2);
    const auto actual = h.nlu.requests.copy().back();
    require(actual.pending && actual.pending->clarification_id == 7 &&
                actual.text == u8"на кухне" &&
                h.stt.samples.copy().back().size() == 73 * oww::FrameSamples &&
                h.wake.frames.copy() == oww_frames,
            "clarification required a wake word or cut off a long answer");
    h.pipeline.completeTurn(h.turns.back().turn_id, u8"Готово.");
    h.awaitState(VoiceState::ListeningWakeWord);
    require(h.timeouts.empty(), "valid clarification timed out");
}

void clarificationExpires(bool no_transcript) {
    auto config = testConfig();
    config.clarify_listen_timeout_ms = no_transcript ? 5000 : 250;
    config.cached_phrases
        .clear(); // The built-in response still has to be cached.
    Harness h(config);
    if (no_transcript)
        h.stt.script = {u8"команда", "", ""};
    h.pipeline.start();
    h.askQuestion();
    if (no_transcript)
        h.capture.add({3200, 3200, 0, 0});
    h.await(h.timeouts);
    require(h.timeouts.front().turn_id == h.turns.front().turn_id &&
                h.nlu.requests.copy().size() == 1 && h.turns.size() == 1,
            "empty or missing clarification was interpreted, or canceled the "
            "wrong turn");
    h.awaitState(VoiceState::ListeningWakeWord);
    if (no_transcript) {
        h.command(); // Empty transcription outside clarification uses the same
                     // cache.
        h.playback.finished.await(3);
        h.awaitState(VoiceState::ListeningWakeWord);
        require(
            h.tts.phrases.copy() ==
                    std::vector<std::string>{Fallback, u8"Какую комнату?"} &&
                h.playback.finished.copy() ==
                    std::vector<std::int16_t>{2, 1, 1} &&
                h.timeouts.size() == 1,
            "fallback was not cached or emitted an unrelated timeout");
    } else {
        h.command();
        h.await(h.turns, 2);
        require(!h.nlu.requests.copy().back().pending,
                "expired clarification leaked into a new request");
    }
}

void playbackGuard() {
    auto config = testConfig();
    config.post_playback_guard_ms = 240;
    Harness h(config);
    h.playback.held = true;
    h.pipeline.start();
    h.capture.add({0});
    h.wake.frames.await(1);
    const auto initial_resets = h.wake.resets.load();
    h.pipeline.speak(u8"Первое.");
    h.playback.playing.await(1);
    h.pipeline.speak(u8"Второе.");
    h.awaitState(VoiceState::Speaking);
    h.command(); // Echo that would normally trigger a complete turn.
    h.playback.finishOne();
    h.playback.playing.await(2);
    require(h.wake.resets == initial_resets,
            "echo guard ended between queued replies");
    h.command();
    h.playback.finishOne();
    h.playback.finished.await(2);
    h.capture.awaitSnapshot(); // Past the initial playback skip, still within
                               // the guard.
    h.command();
    h.awaitState(VoiceState::ListeningWakeWord);
    require(h.wake.frames.copy() == std::vector<std::int16_t>{0} &&
                h.wake.resets == initial_resets + 1 &&
                h.stt.samples.copy().empty(),
            "captured echo reached OWW or VAD, or OWW reset at the wrong time");
    h.command();
    h.await(h.turns);
}

void externalAecKeepsListening() {
    auto config = testConfig();
    config.half_duplex_playback = false;
    Harness h(config);
    h.playback.held = true;
    h.pipeline.start();
    h.pipeline.speak(u8"Объявление.");
    h.playback.playing.await(1);
    h.command();
    h.await(h.turns);
    require(h.playback.finished.copy().empty(),
            "AEC mode suppressed input during an announcement");
    h.pipeline.completeTurn(h.turns.back().turn_id, "");
    h.awaitState(VoiceState::ListeningWakeWord);
    h.playback.finishOne();
    h.playback.finished.await(1);
}

void discontinuities() {
    Harness h;
    h.pipeline.start();
    h.capture.add({0});
    h.wake.frames.await(1);
    const auto initial_resets = h.wake.resets.load();
    h.capture.skip();
    h.capture.add({0});
    h.wake.frames.await(2);
    require(h.wake.resets == initial_resets + 1,
            "OWW was not reset on a sequence gap");
    h.capture.newSession();
    h.capture.add({0});
    h.wake.frames.await(3);
    require(h.wake.resets == initial_resets + 2,
            "OWW was not reset on a new capture session");
    h.capture.add({Wake, 2100, 2200});
    h.awaitState(VoiceState::CapturingSpeech);
    h.capture.skip();
    h.capture.add({3100, 3200, 0, 0});
    h.awaitState(VoiceState::ListeningWakeWord);
    require(h.stt.samples.copy().empty(),
            "PCM from opposite sides of a gap was joined");
}

void faults() {
    {
        Harness h;
        h.tts.failed = true;
        expectException<std::runtime_error>([&] { h.pipeline.start(); });
        h.await(h.errors);
        require(h.errors.front().stage == "tts" && h.capture.starts == 0 &&
                    h.pipeline.state() == VoiceState::Failed,
                "cache startup failure was not rolled back");
    }
    for (const std::string stage :
         {"capture", "wake_word", "stt", "nlu", "tts", "playback"}) {
        Harness h;
        h.pipeline.start();
        h.capture.failed = stage == "capture";
        h.wake.failed = stage == "wake_word";
        h.stt.failed = stage == "stt";
        h.nlu.failed = stage == "nlu";
        h.tts.failed = stage == "tts";
        h.playback.failed = stage == "playback";
        if (stage == "tts" || stage == "playback")
            h.pipeline.speak(u8"Сообщение.");
        else
            h.command();
        h.await(h.errors);
        require(h.pipeline.state() == VoiceState::Failed &&
                    h.errors.front().stage == stage &&
                    !h.errors.front().message.empty(),
                "worker failure lost its state or stage");
        h.pipeline.stop();
        h.reactor.step(0);
        require(h.capture.stops == 1 && h.errors.size() == 1 && h.turns.empty(),
                "worker failure was duplicated or failed to stop capture");
    }
}

void stopPlayback(bool start_race) {
    Harness h;
    h.playback.held = true;
    h.playback.defer_activation = start_race;
    h.pipeline.start();
    h.pipeline.speak(u8"Долгая речь.");
    if (start_race)
        h.playback.entered.await(1);
    else
        h.playback.playing.await(1);
    h.pipeline.speak(u8"В очереди.");
    const auto start = std::chrono::steady_clock::now();
    h.pipeline.stop();
    require(std::chrono::steady_clock::now() - start < 1s &&
                h.playback.interrupted == 1 &&
                h.playback.playing.copy().size() == 1 && h.capture.stops == 1 &&
                h.pipeline.state() == VoiceState::Stopped,
            "stop left playback active or played a queued announcement");
    h.pipeline.start();
    h.command();
    h.await(h.turns);
}

void stopDuringInference() {
    Harness h;
    h.pipeline.start();
    h.stt.hold(true);
    h.command();
    try {
        h.stt.samples.await(1);
    } catch (...) {
        h.stt.hold(false);
        throw;
    }
    auto stopped = std::async(std::launch::async, [&] { h.pipeline.stop(); });
    const bool capture_stopped =
        h.capture.await([&] { return h.capture.stops == 1; });
    const bool inference_joined =
        stopped.wait_for(0ms) == std::future_status::ready;
    h.stt.hold(false);
    stopped.get();
    h.reactor.step(0);
    require(capture_stopped && !inference_joined && h.turns.empty() &&
                h.nlu.requests.copy().empty() &&
                h.pipeline.state() == VoiceState::Stopped,
            "stop did not interrupt audio first or allowed another model call "
            "after shutdown");
}

} // namespace

int main() {
    try {
        validateConfiguration();
        lifecycleAndFormats();
        shortTurnAndPreRoll();
        longTurnAndLimit();
        onsetAndTurnTimeouts();
        clarificationWithLongAnswer();
        clarificationExpires(false);
        clarificationExpires(true);
        playbackGuard();
        externalAecKeepsListening();
        discontinuities();
        faults();
        stopPlayback(false);
        stopPlayback(true);
        stopDuringInference();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
