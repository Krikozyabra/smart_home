#include "voice/VoicePipeline.h"
#include "Testing.h"
#include "TtsPhraseCache.h"
#include "VadStateMachine.h"
#include "logging/Logging.h"
#include "nlu/RussianText.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace smart_home::voice {
namespace {

using Clock = std::chrono::steady_clock;
using Millis = std::chrono::milliseconds;
constexpr Millis FrameDuration{detail::FrameDurationMs};
constexpr auto PollInterval = FrameDuration / 2;

// Число отсчётов, строго предшествующих границе. Метка ALSA относится
// к уже собранному кадру, а не к его первому отсчёту.
std::size_t samplesBefore(Clock::time_point frame_start,
                          Clock::time_point boundary) {
    using Sample = std::chrono::duration<std::int64_t,
                                         std::ratio<1, detail::CaptureRateHz>>;
    const auto offset =
        std::clamp(boundary - frame_start, Clock::duration::zero(),
                   Clock::duration(FrameDuration));
    return static_cast<std::size_t>(std::chrono::ceil<Sample>(offset).count());
}

struct CaptureCursor {
    bool selectSession(std::uint64_t session_id) {
        if (session == session_id)
            return false;
        session = session_id;
        last.reset();
        return true;
    }

    bool alreadyRead(std::uint64_t sequence) const {
        return last && sequence <= *last;
    }

    // Only called for a sequence greater than last, so adding one is safe.
    bool advance(std::uint64_t sequence) {
        const bool contiguous = sequence == (last ? *last + 1 : 0);
        last = sequence;
        return contiguous;
    }

    void discard(const audio::AudioSnapshot &snapshot) {
        selectSession(snapshot.session_id);
        if (!snapshot.frames.empty())
            last = snapshot.frames.back().sequence;
    }

    std::optional<std::uint64_t> session;
    std::optional<std::uint64_t> last;
};

struct Listener {
    explicit Listener(const VoiceConfig &config) : vad(config) {}

    detail::VadStateMachine vad;
    CaptureCursor cursor;
    VoiceState phase = VoiceState::ListeningWakeWord;
    Clock::time_point onset_deadline = Clock::time_point::max();
    std::optional<std::uint64_t> question_turn;
    std::uint64_t synced_playback = 0;
};

struct TurnReply {
    bool spoken;
    bool expect_clarification;
    bool allow_cancel;
};

std::uint64_t nextTurnId() {
    static std::atomic<std::uint64_t> last{0};
    auto previous = last.load(std::memory_order_relaxed);
    do {
        if (previous == std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("voice: turn identifiers exhausted");
    } while (!last.compare_exchange_weak(previous, previous + 1,
                                         std::memory_order_relaxed));
    return previous + 1;
}

std::string exceptionMessage(std::exception_ptr error) {
    try {
        std::rethrow_exception(error);
    } catch (const std::exception &exception) {
        return exception.what();
    } catch (...) {
        return "Unknown voice dependency error";
    }
}

} // namespace

class VoicePipeline::Impl {
  public:
    Impl(VoiceConfig config, audio::IAudioCapture &capture,
         audio::IAudioPlayback &playback, oww::IOpenWakeWord &wake_word,
         stt::ISttRecognizer &stt, nlu::INluEngine &nlu,
         tts::ITtsSynthesizer &tts, events::Reactor &reactor,
         events::EventBus &bus)
        : config_(std::move(config)), capture_(capture), playback_(playback),
          wake_word_(wake_word), stt_(stt), nlu_(nlu), tts_(tts),
          reactor_(reactor), bus_(bus) {
        validateConfig(config_);
    }

    void start() {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        if (capture_worker_.joinable() || playback_worker_.joinable()) {
            if (!isStopping())
                return;
            throw std::logic_error(
                "voice: stop the failed pipeline before restarting");
        }
        validateFormats();

        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = false;
            cache_ready_ = false;
            failure_ = nullptr;
            playback_revision_ = 0;
        }
        const char *stage = "start";
        try {
            playback_worker_ = std::thread([this] { runPlayback(); });
            {
                std::unique_lock<std::mutex> lock(mutex_);
                changed_.wait(lock,
                              [this] { return cache_ready_ || failure_; });
                if (failure_)
                    std::rethrow_exception(failure_);
            }
            stage = "capture";
            capture_.startContinuous();
            capture_started_.store(true);

            stage = "start";
            std::lock_guard<std::mutex> lock(mutex_);
            capture_worker_ = std::thread([this] { runCapture(); });
            running_ = true;
            state_.store(VoiceState::ListeningWakeWord);
        } catch (...) {
            recordFailure(stage, std::current_exception());
            shutdown();
            throw;
        }
    }

    void stop() noexcept {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        shutdown();
        state_.store(VoiceState::Stopped);
    }

    VoiceState state() const noexcept { return state_.load(); }

    void updateHomeContext(nlu::HomeContextSnapshot snapshot) {
        auto next = std::make_shared<const nlu::HomeContextSnapshot>(
            std::move(snapshot));
        std::lock_guard<std::mutex> lock(mutex_);
        home_.swap(next);
    }

    void
    setPendingClarification(std::optional<nlu::PendingClarification> pending) {
        auto next = pending
                        ? std::make_shared<const Pending>(std::move(pending))
                        : nullptr;
        std::lock_guard<std::mutex> lock(mutex_);
        pending_.swap(next);
    }

    void setAmbiguityPolicy(nlu::AmbiguityPolicy policy) {
        std::lock_guard<std::mutex> lock(mutex_);
        next_policy_ = policy;
    }

    void completeTurn(std::uint64_t id, std::string text, bool clarify,
                      bool allow_cancel) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || active_turn_ != id || turn_reply_ ||
            Clock::now() >= turn_deadline_)
            return;
        const bool spoken = !text.empty();
        if (spoken)
            enqueueLocked(std::move(text));
        turn_reply_ =
            TurnReply{spoken, spoken && clarify, allow_cancel && !clarify};
        changed_.notify_all();
    }

    void resolveGuess(std::uint64_t id, bool confirmed) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || decision_turn_ != id || decision_ ||
            Clock::now() >= decision_deadline_)
            return;
        decision_ = confirmed;
        changed_.notify_all();
    }

    std::function<Clock::time_point()> window_now = Clock::now;

    void speak(std::string text) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_ && !text.empty())
            enqueueLocked(std::move(text));
    }

  private:
    using Pending = std::optional<nlu::PendingClarification>;

    void validateFormats() const {
        const auto in = capture_.getConfig();
        if (in.sample_rate_hz != detail::CaptureRateHz ||
            in.channels != audio::Channels::Mono ||
            in.frame_duration != FrameDuration)
            throw std::invalid_argument(
                "voice: capture must be 16000 Hz mono with 80 ms frames");

        const auto out = playback_.getConfig();
        if (out.channels != audio::Channels::Mono || out.sample_rate_hz <= 0 ||
            out.sample_rate_hz != tts_.getConfig().sample_rate_hz)
            throw std::invalid_argument("voice: playback must be mono at the "
                                        "configured TTS sample rate");
    }

    bool isStopping() {
        std::lock_guard<std::mutex> lock(mutex_);
        return stopping_;
    }

    void setState(VoiceState state) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!stopping_)
            state_.store(state);
    }

    void requestStopLocked() {
        stopping_ = true;
        running_ = false;
        active_turn_.reset();
        turn_reply_.reset();
        pending_.reset();
        playback_queue_.clear();
    }

    bool recordFailure(const char *stage, std::exception_ptr error) noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (failure_)
                return false;
            failure_ = error;
            requestStopLocked();
            state_.store(VoiceState::Failed);
        }
        changed_.notify_all();
        try {
            reactor_.post(bus_,
                          VoiceErrorEvent{stage, exceptionMessage(error)});
        } catch (...) {
            logging::log(logging::Level::Error, "voice",
                         "Could not post voice failure", {-1, stage});
        }
        return true;
    }

    void stopAudio() noexcept {
        playback_.stop();
        if (capture_started_.exchange(false)) {
            try {
                capture_.stopContinuous();
            } catch (...) {
                recordFailure("capture", std::current_exception());
            }
        }

        std::unique_lock<std::mutex> lock(mutex_);
        while (!changed_.wait_for(lock, PollInterval,
                                  [this] { return !playing_; })) {
            // stop() only cancels an active play(). Cover the race where
            // shutdown requested cancellation just before play() entered it.
            lock.unlock();
            playback_.stop();
            lock.lock();
        }
    }

    void shutdown() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            requestStopLocked();
        }
        changed_.notify_all();
        if (capture_worker_.joinable() || playback_worker_.joinable())
            stopAudio();
        if (capture_worker_.joinable())
            capture_worker_.join();
        if (playback_worker_.joinable())
            playback_worker_.join();
    }

    void failWorker(const char *stage) noexcept {
        if (recordFailure(stage, std::current_exception()))
            stopAudio();
    }

    void enqueueLocked(std::string text) {
        playback_queue_.push_back(std::move(text));
        ++playback_revision_;
        changed_.notify_all();
    }

    bool playbackActiveLocked() const {
        return playback_busy_ || !playback_queue_.empty();
    }

    void finishAudioCall() {
        std::lock_guard<std::mutex> lock(mutex_);
        playing_ = false;
        changed_.notify_all();
    }

    void play(const audio::PcmSamples &pcm) {
        if (pcm.empty())
            return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_)
                return;
            playing_ = true;
        }
        try {
            playback_.play(pcm.data(), pcm.size());
        } catch (...) {
            finishAudioCall();
            throw;
        }
        finishAudioCall();
    }

    void runPlayback() noexcept {
        const char *stage = "tts";
        try {
            detail::TtsPhraseCache cache(tts_, config_.cached_phrases);
            std::unique_lock<std::mutex> lock(mutex_);
            cache_ready_ = true;
            changed_.notify_all();
            for (;;) {
                changed_.wait(lock, [this] {
                    return stopping_ || !playback_queue_.empty();
                });
                if (stopping_)
                    return;
                playback_busy_ = true;
                auto text = std::move(playback_queue_.front());
                playback_queue_.pop_front();
                lock.unlock();

                stage = "tts";
                const auto *pcm = cache.find(text);
                audio::PcmSamples synthesized;
                if (!pcm && !isStopping()) {
                    synthesized = cache.synthesize(text);
                    pcm = &synthesized;
                }
                stage = "playback";
                if (pcm)
                    play(*pcm);

                lock.lock();
                playback_busy_ = false;
                if (playback_queue_.empty())
                    playback_finished_at_ = Clock::now();
                changed_.notify_all();
            }
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                playback_busy_ = false;
            }
            failWorker(stage);
        }
    }

    bool echoPendingLocked(const Listener &listener) const {
        return config_.half_duplex_playback &&
               playback_revision_ != listener.synced_playback;
    }

    bool echoPending(const Listener &listener) {
        std::lock_guard<std::mutex> lock(mutex_);
        return echoPendingLocked(listener);
    }

    bool canConsume(const Listener &listener) {
        std::lock_guard<std::mutex> lock(mutex_);
        return !stopping_ && !echoPendingLocked(listener);
    }

    void discardBuffered(Listener &listener, const char *&stage) {
        stage = "capture";
        capture_.rethrowIfFailed();
        listener.cursor.discard(capture_.snapshot());
    }

    void resetWakeWord(const char *&stage) {
        stage = "wake_word";
        wake_word_.reset();
    }

    template <typename Ready>
    bool waitWithCaptureCheck(std::unique_lock<std::mutex> &lock,
                              Clock::time_point deadline, Ready ready,
                              const char *&stage) {
        while (!stopping_ && !ready() && Clock::now() < deadline) {
            changed_.wait_until(lock,
                                std::min(deadline, Clock::now() + PollInterval),
                                [&] { return stopping_ || ready(); });
            if (!stopping_ && !ready()) {
                lock.unlock();
                stage = "capture";
                capture_.rethrowIfFailed();
                lock.lock();
            }
        }
        return !stopping_;
    }

    bool waitForPlayback(Listener &listener, const char *&stage) {
        setState(VoiceState::Speaking);
        std::unique_lock<std::mutex> lock(mutex_);
        const auto idle = [this] { return !playbackActiveLocked(); };
        while (
            waitWithCaptureCheck(lock, Clock::time_point::max(), idle, stage)) {
            const auto revision = playback_revision_;
            const auto guard = Millis{config_.half_duplex_playback
                                          ? config_.post_playback_guard_ms
                                          : 0};
            const auto guard_end = playback_finished_at_ + guard;
            const auto new_playback = [this, revision] {
                return playback_revision_ != revision;
            };
            lock.unlock();
            discardBuffered(listener, stage);
            lock.lock();
            if (!waitWithCaptureCheck(lock, guard_end, new_playback, stage))
                return false;
            if (new_playback())
                continue;

            lock.unlock();
            if (guard > Millis::zero())
                discardBuffered(listener, stage);
            resetWakeWord(stage);
            lock.lock();
            if (!stopping_ && !new_playback()) {
                listener.synced_playback = revision;
                return true;
            }
        }
        return false;
    }

    void beginListening(Listener &listener) {
        listener.vad.reset();
        if (listener.question_turn) {
            listener.onset_deadline =
                Clock::now() + Millis{config_.clarify_listen_timeout_ms};
            listener.phase = VoiceState::WaitingClarifyOnset;
        } else {
            listener.onset_deadline = Clock::time_point::max();
            listener.phase = VoiceState::ListeningWakeWord;
        }
        setState(listener.phase);
    }

    void expireClarification(Listener &listener, const char *&stage) {
        if (listener.question_turn) {
            setPendingClarification(std::nullopt);
            stage = "reactor";
            reactor_.post(bus_,
                          VoiceClarifyTimedOutEvent{*listener.question_turn});
            listener.question_turn.reset();
        }
    }

    void expireOnset(Listener &listener, const char *&stage) {
        if (listener.phase != VoiceState::WaitingSpeechOnset &&
            listener.phase != VoiceState::WaitingClarifyOnset)
            return;
        if (Clock::now() >= listener.onset_deadline) {
            expireClarification(listener, stage);
            resetWakeWord(stage);
            beginListening(listener);
        }
    }

    void discontinuity(Listener &listener, const char *&stage) {
        resetWakeWord(stage);
        listener.vad.reset();
        if (listener.phase == VoiceState::CapturingSpeech) {
            // PCM on opposite sides of a gap does not form one utterance.
            listener.phase = listener.question_turn
                                 ? VoiceState::WaitingClarifyOnset
                                 : VoiceState::ListeningWakeWord;
            if (!listener.question_turn)
                listener.onset_deadline = Clock::time_point::max();
            setState(listener.phase);
        }
    }

    void waitForNextFrame(const Listener &listener) {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto next_poll = Clock::now() + PollInterval;
        const bool waiting_onset =
            listener.phase == VoiceState::WaitingSpeechOnset ||
            listener.phase == VoiceState::WaitingClarifyOnset;
        changed_.wait_until(lock,
                            waiting_onset
                                ? std::min(listener.onset_deadline, next_poll)
                                : next_poll,
                            [this, &listener] {
                                return stopping_ || echoPendingLocked(listener);
                            });
    }

    std::optional<TurnReply> offerTurn(VoiceTurnCompletedEvent event,
                                       const char *&stage) {
        event.policy = nlu_.ambiguityPolicy();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_)
                return std::nullopt;
            active_turn_ = event.turn_id;
            turn_deadline_ =
                Clock::now() + Millis{config_.turn_response_timeout_ms};
            event.response_deadline = turn_deadline_;
        }
        stage = "reactor";
        reactor_.post(bus_, std::move(event));

        std::unique_lock<std::mutex> lock(mutex_);
        waitWithCaptureCheck(
            lock, turn_deadline_, [this] { return turn_reply_.has_value(); },
            stage);
        active_turn_.reset();
        return std::exchange(turn_reply_, std::nullopt);
    }

    nlu::NluResult interpret(const std::string &transcript) {
        std::shared_ptr<const nlu::HomeContextSnapshot> home;
        std::shared_ptr<const Pending> pending;
        std::optional<nlu::AmbiguityPolicy> policy;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            home = home_;
            pending = pending_;
            policy = std::exchange(next_policy_, std::nullopt);
        }
        if (policy)
            nlu_.setAmbiguityPolicy(*policy);
        const Pending empty;
        return nlu_.interpret(transcript, *home, pending ? *pending : empty);
    }

    CancelOutcome listenForCancel(Listener &listener, const char *&stage) {
        auto &vad = listener.vad;
        vad.reset();
        const auto start = window_now();
        const auto end = start + std::chrono::seconds(5);
        setState(VoiceState::WaitingCancelOnset);
        while (canConsume(listener)) {
            stage = "capture";
            capture_.rethrowIfFailed();
            const auto now = window_now();
            const auto snapshot = capture_.snapshot();
            if (listener.cursor.selectSession(snapshot.session_id))
                return CancelOutcome::Interrupted;
            for (const auto &frame : snapshot.frames) {
                if (listener.cursor.alreadyRead(frame.sequence))
                    continue;
                if (!canConsume(listener) ||
                    !listener.cursor.advance(frame.sequence) ||
                    frame.samples.size() != oww::FrameSamples)
                    return CancelOutcome::Interrupted;
                // Первым считается первый громкий кадр серии, даже если
                // последующие кадры подтвердили начало уже после границы.
                const bool stamped = frame.published_at != Clock::time_point{};
                const auto stamp = stamped ? frame.published_at : now;
                std::size_t first = 0, last = frame.samples.size();
                if (!vad.hasOnset()) {
                    if (stamped) {
                        const auto frame_start = stamp - FrameDuration;
                        first = samplesBefore(frame_start, start);
                        last = samplesBefore(frame_start, end);
                        if (first == frame.samples.size())
                            continue;
                    }
                    if (!last || (!stamped && stamp >= end))
                        return CancelOutcome::Elapsed;
                }
                using Result = detail::VadStateMachine::Result;
                const auto result = vad.consume(frame.samples, first, last);
                if (!vad.hasOnset() && stamp >= end)
                    return CancelOutcome::Elapsed;
                if (result == Result::Truncated)
                    return CancelOutcome::Interrupted;
                if (result == Result::SpeechStarted)
                    setState(VoiceState::CapturingSpeech);
                if (result != Result::Complete)
                    continue;
                stage = "stt";
                setState(VoiceState::ProcessingTurn);
                const auto text = nlu::normalizeRussianText(
                    stt_.recognize(vad.data(), vad.size()).text);
                if (text.empty() || !canConsume(listener))
                    return CancelOutcome::Interrupted;
                if (text == "отмени")
                    return CancelOutcome::Cancelled;
                if (stamp >= end)
                    return CancelOutcome::Elapsed;
                vad.reset();
                setState(VoiceState::WaitingCancelOnset);
                stage = "capture";
            }
            // Дождаться кадра, закрывающего окно. При зависшем захвате
            // отсутствие данных нельзя использовать для обучения.
            if (!vad.hasOnset() && now >= end + 3 * FrameDuration)
                return CancelOutcome::Interrupted;
            waitForNextFrame(listener);
        }
        return CancelOutcome::Interrupted;
    }

    // Только поток захвата обращается к guess_ и вызывает методы NLU.
    void finishGuess(CancelOutcome outcome, const char *&stage) {
        const auto [turn, guess] = *guess_;
        bool confirmed = false;
        if (outcome == CancelOutcome::Elapsed) {
            setState(VoiceState::ProcessingTurn);
            std::unique_lock<std::mutex> lock(mutex_);
            if (stopping_)
                outcome = CancelOutcome::Interrupted;
            else {
                decision_turn_ = turn;
                decision_deadline_ =
                    Clock::now() + Millis{config_.turn_response_timeout_ms};
                decision_.reset();
                lock.unlock();
                stage = "reactor";
                reactor_.post(
                    bus_, VoiceCancelEvent{turn, outcome, decision_deadline_});
                lock.lock();
                try {
                    if (waitWithCaptureCheck(
                            lock, decision_deadline_,
                            [this] { return decision_.has_value(); }, stage))
                        confirmed = decision_.value_or(false);
                } catch (...) {
                    // Исход уже опубликован. Снять догадку до обработки ошибки
                    // захвата, чтобы runCapture не отправил второе событие.
                    if (!lock.owns_lock())
                        lock.lock();
                    decision_turn_.reset();
                    lock.unlock();
                    guess_.reset();
                    nlu_.resolveGuess(guess, false);
                    throw;
                }
                decision_turn_.reset();
            }
        }
        guess_.reset();
        stage = "nlu";
        nlu_.resolveGuess(guess, confirmed);
        if (outcome != CancelOutcome::Elapsed) {
            stage = "reactor";
            reactor_.post(bus_, VoiceCancelEvent{turn, outcome});
        }
    }

    void processTurn(Listener &listener, bool truncated, const char *&stage) {
        setState(VoiceState::ProcessingTurn);
        stage = "stt";
        auto result = stt_.recognize(listener.vad.data(), listener.vad.size());
        if (isStopping())
            return;

        bool spoken = true;
        bool allow_cancel = false;
        if (result.text.empty()) {
            expireClarification(listener, stage);
            speak(detail::UnheardPhrase);
        } else {
            stage = "nlu";
            auto meaning = interpret(result.text);
            const auto id = nextTurnId();
            if (meaning.guess)
                guess_.emplace(id, meaning.guess->id);
            if (isStopping())
                return;
            stage = "reactor";
            const auto reply = offerTurn(
                {id, std::move(result.text), std::move(meaning), truncated},
                stage);
            if (isStopping())
                return;
            spoken = reply && reply->spoken;
            allow_cancel = reply && reply->allow_cancel;
            if (reply && reply->expect_clarification) {
                listener.question_turn = id;
            } else {
                listener.question_turn.reset();
                setPendingClarification(std::nullopt);
            }
        }

        if (spoken || echoPending(listener)) {
            if (!waitForPlayback(listener, stage))
                return;
        } else {
            discardBuffered(listener, stage);
            resetWakeWord(stage);
        }
        if (guess_) {
            const auto outcome = allow_cancel ? listenForCancel(listener, stage)
                                              : CancelOutcome::Interrupted;
            finishGuess(outcome, stage);
            resetWakeWord(stage);
        }
        beginListening(listener);
    }

    void consumeSnapshot(Listener &listener, const char *&stage) {
        stage = "capture";
        capture_.rethrowIfFailed();
        const auto snapshot = capture_.snapshot();
        if (listener.cursor.selectSession(snapshot.session_id))
            discontinuity(listener, stage);

        for (const auto &frame : snapshot.frames) {
            if (!canConsume(listener))
                return;
            if (listener.cursor.alreadyRead(frame.sequence))
                continue;
            if (!listener.cursor.advance(frame.sequence))
                discontinuity(listener, stage);
            expireOnset(listener, stage);
            stage = "capture";
            if (frame.samples.size() != oww::FrameSamples)
                throw std::runtime_error(
                    "voice: capture returned a frame of unexpected size");

            if (listener.phase == VoiceState::ListeningWakeWord) {
                listener.vad.remember(frame.samples);
                stage = "wake_word";
                if (wake_word_.processFrame(frame.samples) >=
                    config_.wake_threshold) {
                    listener.onset_deadline =
                        Clock::now() + Millis{config_.vad_onset_timeout_ms};
                    listener.phase = VoiceState::WaitingSpeechOnset;
                    setState(listener.phase);
                }
                continue;
            }

            stage = "capture";
            using Result = detail::VadStateMachine::Result;
            const auto result = listener.vad.consume(frame.samples);
            if (result == Result::SpeechStarted) {
                listener.phase = VoiceState::CapturingSpeech;
                setState(listener.phase);
            } else if (result == Result::Complete ||
                       result == Result::Truncated) {
                processTurn(listener, result == Result::Truncated, stage);
                return;
            }
        }
    }

    void runCapture() noexcept {
        const char *stage = "capture";
        try {
            Listener listener(config_);
            while (!isStopping()) {
                if (echoPending(listener)) {
                    if (!waitForPlayback(listener, stage))
                        break;
                    beginListening(listener);
                }
                expireOnset(listener, stage);
                consumeSnapshot(listener, stage);
                waitForNextFrame(listener);
            }
        } catch (...) {
            failWorker(stage);
        }
        if (guess_) {
            try {
                finishGuess(CancelOutcome::Interrupted, stage);
            } catch (...) {
                failWorker(stage);
            }
        }
    }

    const VoiceConfig config_;
    audio::IAudioCapture &capture_;
    audio::IAudioPlayback &playback_;
    oww::IOpenWakeWord &wake_word_;
    stt::ISttRecognizer &stt_;
    nlu::INluEngine &nlu_;
    tts::ITtsSynthesizer &tts_;
    events::Reactor &reactor_;
    events::EventBus &bus_;

    // Workers never acquire the lifecycle mutex, so stop() can hold it across
    // joins.
    std::mutex lifecycle_mutex_;
    std::thread capture_worker_;
    std::thread playback_worker_;
    std::atomic<bool> capture_started_{false};
    std::atomic<VoiceState> state_{VoiceState::Stopped};

    // Shared control state. Model calls and audio I/O run outside this mutex.
    std::mutex mutex_;
    std::condition_variable changed_;
    bool stopping_ = true;
    bool running_ = false;
    bool cache_ready_ = false;
    std::exception_ptr failure_;
    std::shared_ptr<const nlu::HomeContextSnapshot> home_ =
        std::make_shared<const nlu::HomeContextSnapshot>();
    std::shared_ptr<const Pending> pending_;
    std::optional<nlu::AmbiguityPolicy> next_policy_;

    std::optional<std::uint64_t> active_turn_;
    Clock::time_point turn_deadline_;
    std::optional<TurnReply> turn_reply_;
    std::optional<std::pair<std::uint64_t, std::uint64_t>> guess_;
    std::optional<std::uint64_t> decision_turn_;
    Clock::time_point decision_deadline_;
    std::optional<bool> decision_;

    std::deque<std::string> playback_queue_;
    bool playback_busy_ = false;
    bool playing_ = false;
    // The listener acknowledges this revision after the queue drains and echo
    // expires.
    std::uint64_t playback_revision_ = 0;
    Clock::time_point playback_finished_at_;
};

VoicePipeline::VoicePipeline(VoiceConfig config, audio::IAudioCapture &capture,
                             audio::IAudioPlayback &playback,
                             oww::IOpenWakeWord &wake_word,
                             stt::ISttRecognizer &stt, nlu::INluEngine &nlu,
                             tts::ITtsSynthesizer &tts,
                             events::Reactor &reactor, events::EventBus &bus)
    : impl_(std::make_unique<Impl>(std::move(config), capture, playback,
                                   wake_word, stt, nlu, tts, reactor, bus)) {}

VoicePipeline::~VoicePipeline() noexcept { stop(); }

void VoicePipeline::start() { impl_->start(); }
void VoicePipeline::stop() noexcept { impl_->stop(); }
VoiceState VoicePipeline::state() const noexcept { return impl_->state(); }

void VoicePipeline::updateHomeContext(nlu::HomeContextSnapshot snapshot) {
    impl_->updateHomeContext(std::move(snapshot));
}

void VoicePipeline::setPendingClarification(
    std::optional<nlu::PendingClarification> pending) {
    impl_->setPendingClarification(std::move(pending));
}

void VoicePipeline::setAmbiguityPolicy(nlu::AmbiguityPolicy policy) {
    impl_->setAmbiguityPolicy(policy);
}

void VoicePipeline::completeTurn(std::uint64_t turn_id, std::string reply_text,
                                 bool expect_clarification, bool allow_cancel) {
    impl_->completeTurn(turn_id, std::move(reply_text), expect_clarification,
                        allow_cancel);
}

void VoicePipeline::resolveGuess(std::uint64_t turn_id, bool confirmed) {
    impl_->resolveGuess(turn_id, confirmed);
}

void detail::VoiceTestAccess::setWindowClock(
    VoicePipeline &pipeline, std::function<Clock::time_point()> now) {
    pipeline.impl_->window_now = std::move(now);
}

void VoicePipeline::speak(std::string text) { impl_->speak(std::move(text)); }

} // namespace smart_home::voice
