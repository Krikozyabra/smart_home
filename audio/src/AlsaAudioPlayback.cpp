#include "audio/AlsaAudioPlayback.h"
#include "PcmSink.h"
#include "StopSignal.h"
#ifdef SMART_HOME_AUDIO_TESTING
#include "Testing.h"
#endif

#include <alsa/asoundlib.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <limits>
#include <mutex>
#include <poll.h>
#include <stdexcept>
#include <utility>

namespace smart_home::audio {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto NoProgressTimeout = std::chrono::seconds(5);
constexpr int DrainPollMs = 20;

int remainingMillis(Clock::time_point deadline) {
    const auto remaining =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
    if (remaining.count() <= 0)
        throw std::runtime_error(
            "audio: playback made no progress for 5 seconds");
    return static_cast<int>(remaining.count());
}

[[noreturn]] void playbackError(const char *operation, int error) {
    throw std::runtime_error(std::string("audio ALSA ") + operation + ": " +
                             snd_strerror(error));
}

} // namespace

struct AlsaAudioPlayback::Impl {
    Impl(PlaybackConfig settings, std::unique_ptr<detail::PcmSink> backend)
        : config(std::move(settings)), sink(std::move(backend)) {
        if (!sink)
            throw std::invalid_argument("audio: null PCM sink");
    }

    bool write(const std::int16_t *pcm, std::size_t frames,
               std::size_t channels) {
        auto deadline = Clock::now() + NoProgressTimeout;
        while (frames > 0 && !signal.requested()) {
            const auto timeout_ms = remainingMillis(deadline);
            const auto written = sink->write(pcm, frames);
            if (written > 0) {
                const auto count = static_cast<std::size_t>(written);
                if (count > frames)
                    throw std::runtime_error(
                        "audio: PCM sink wrote too many frames");
                pcm += count * channels;
                frames -= count;
                deadline = Clock::now() + NoProgressTimeout;
            } else if (written == 0 || written == -EAGAIN) {
                sink->waitWritable(signal.descriptor(), timeout_ms);
            } else if (written != -EINTR) {
                playbackError("write playback PCM", static_cast<int>(written));
            }
        }
        return !signal.requested();
    }

    bool drain() {
        const auto deadline = Clock::now() + NoProgressTimeout;
        while (!signal.requested()) {
            const auto timeout_ms = remainingMillis(deadline);
            const auto result = sink->drain();
            if (result == 0)
                return true;
            if (result == -EINTR)
                continue;
            if (result != -EAGAIN)
                playbackError("drain playback PCM", result);

            // A writable PCM may still be draining. Pace drain retries and
            // keep the cancellation descriptor live between them.
            pollfd stop{signal.descriptor(), POLLIN, 0};
            if (::poll(&stop, 1, std::min(timeout_ms, DrainPollMs)) < 0 &&
                errno != EINTR)
                playbackError("poll playback stop", -errno);
        }
        return false;
    }

    void markInactive() noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        active = false;
    }

    const PlaybackConfig config;
    std::unique_ptr<detail::PcmSink> sink;
    std::mutex mutex;
    detail::StopSignal signal;
    bool active = false;
};

AlsaAudioPlayback::AlsaAudioPlayback(PlaybackConfig config) {
    validatePlaybackConfig(config);
    auto sink = detail::makeAlsaSink(config);
    impl_ = std::make_unique<Impl>(std::move(config), std::move(sink));
}

AlsaAudioPlayback::AlsaAudioPlayback(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

AlsaAudioPlayback::~AlsaAudioPlayback() = default;

PlaybackConfig AlsaAudioPlayback::getConfig() const { return impl_->config; }

void AlsaAudioPlayback::play(const std::int16_t *pcm,
                             std::size_t sample_count) {
    if (sample_count == 0)
        return;
    auto &impl = *impl_;
    const auto channels = static_cast<std::size_t>(impl.config.channels);
    if (!pcm || sample_count % channels != 0 ||
        sample_count > static_cast<std::size_t>(
                           std::numeric_limits<std::ptrdiff_t>::max()) /
                           sizeof(*pcm))
        throw std::invalid_argument("audio: invalid playback PCM buffer");
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        if (impl.active)
            throw std::logic_error("audio: playback is already active");
        impl.signal.reset();
        impl.active = true;
    }

    try {
        impl.sink->prepare();
        if (!impl.write(pcm, sample_count / channels, channels) ||
            !impl.drain())
            impl.sink->drop();
    } catch (...) {
        try {
            impl.sink->drop();
        } catch (...) {
        }
        impl.markInactive();
        throw;
    }
    impl.markInactive();
}

void AlsaAudioPlayback::stop() noexcept {
    auto &impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.mutex);
    if (impl.active)
        impl.signal.request();
}

#ifdef SMART_HOME_AUDIO_TESTING
std::unique_ptr<AlsaAudioPlayback>
detail::PlaybackTestAccess::create(PlaybackConfig config,
                                   std::unique_ptr<PcmSink> sink) {
    validatePlaybackConfig(config);
    return std::unique_ptr<AlsaAudioPlayback>(
        new AlsaAudioPlayback(std::make_unique<AlsaAudioPlayback::Impl>(
            std::move(config), std::move(sink))));
}
#endif

} // namespace smart_home::audio
