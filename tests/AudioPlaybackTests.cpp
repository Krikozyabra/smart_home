#include "TestUtil.h"
#include "Testing.h"
#include "audio/AlsaAudioPlayback.h"

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <iostream>
#include <limits>
#include <mutex>
#include <poll.h>
#include <vector>

using namespace smart_home::audio;
using namespace std::chrono_literals;

namespace {

class Sink final : public detail::PcmSink {
  public:
    void prepare() override { ++prepared; }

    long write(const std::int16_t *samples, std::size_t frames) override {
        long result = static_cast<long>(frames);
        if (!writes.empty()) {
            result = writes.front();
            writes.pop_front();
        }
        if (result > 0 && static_cast<std::size_t>(result) <= frames)
            received.insert(received.end(), samples,
                            samples + result * channels);
        return result;
    }

    void waitWritable(int stop_fd, int timeout_ms) override {
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++waiting;
        }
        changed.notify_all();
        if (block_write) {
            pollfd stop{stop_fd, POLLIN, 0};
            ::poll(&stop, 1, timeout_ms);
        }
    }

    int drain() override {
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++drained;
        }
        changed.notify_all();
        return block_drain ? -EAGAIN : 0;
    }

    void drop() override { ++dropped; }

    bool waitFor(bool draining) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, 2s,
                                [&] { return draining ? drained : waiting; });
    }

    std::deque<long> writes;
    std::vector<std::int16_t> received;
    std::size_t channels = 1;
    int prepared = 0;
    int drained = 0;
    int dropped = 0;
    int waiting = 0;
    bool block_write = false;
    bool block_drain = false;

  private:
    std::mutex mutex;
    std::condition_variable changed;
};

void configuration() {
    validatePlaybackConfig({});
    for (const auto &name : {std::string{}, std::string("null\0suffix", 11)}) {
        PlaybackConfig config;
        config.device_name = name;
        expectException<std::invalid_argument>(
            [&] { validatePlaybackConfig(config); });
    }
    auto config = PlaybackConfig{"null", 0, Channels::Mono};
    expectException<std::invalid_argument>(
        [&] { validatePlaybackConfig(config); });
    config = PlaybackConfig{"null", 24000, static_cast<Channels>(3)};
    expectException<std::invalid_argument>(
        [&] { validatePlaybackConfig(config); });
    expectException<std::runtime_error>([] {
        AlsaAudioPlayback playback(
            {"smart_home_missing_pcm", 24000, Channels::Mono});
    });
}

void interleavedPlayback() {
    auto sink = std::make_unique<Sink>();
    auto &backend = *sink;
    backend.channels = 2;
    backend.writes = {-EINTR, 1, -EAGAIN, 2};
    auto playback = detail::PlaybackTestAccess::create(
        {"null", 24000, Channels::Stereo}, std::move(sink));
    const std::vector<std::int16_t> samples{1, -1, 2, -2, 3, -3};
    playback->play(nullptr, 0);
    expectException<std::invalid_argument>([&] { playback->play(nullptr, 2); });
    expectException<std::invalid_argument>(
        [&] { playback->play(samples.data(), 3); });
    expectException<std::invalid_argument>([&] {
        playback->play(samples.data(),
                       std::numeric_limits<std::size_t>::max() - 1);
    });
    require(backend.prepared == 0, "invalid buffers touched the PCM sink");

    playback->play(samples.data(), samples.size());
    require(backend.received == samples && backend.waiting == 1 &&
                backend.drained == 1 && backend.dropped == 0,
            "partial playback did not preserve the sample order or drain");

    backend.writes = {-EPIPE};
    expectException<std::runtime_error>(
        [&] { playback->play(samples.data(), samples.size()); });
    require(backend.dropped == 1, "failed playback left PCM pending");
    playback->play(samples.data(), samples.size());
    require(backend.drained == 2,
            "healthy playback could not follow a write error");
}

void interruptPlayback(bool during_drain) {
    auto sink = std::make_unique<Sink>();
    auto &backend = *sink;
    backend.block_drain = during_drain;
    backend.block_write = !during_drain;
    if (!during_drain)
        backend.writes.push_back(-EAGAIN);
    auto playback = detail::PlaybackTestAccess::create({}, std::move(sink));
    const std::vector<std::int16_t> samples(2400, 1234);
    auto finished = std::async(std::launch::async, [&] {
        playback->play(samples.data(), samples.size());
    });
    const bool entered = backend.waitFor(during_drain);
    bool rejected_parallel = false;
    if (entered) {
        try {
            playback->play(samples.data(), samples.size());
        } catch (const std::logic_error &) {
            rejected_parallel = true;
        }
    }
    playback->stop();
    const bool promptly = finished.wait_for(1s) == std::future_status::ready;
    finished.get();
    require(entered && rejected_parallel && promptly && backend.dropped == 1,
            "stop did not interrupt the active write/drain, or concurrent play "
            "was accepted");

    playback->stop(); // An idle stop must leave the next play usable.
    backend.block_drain = backend.block_write = false;
    playback->play(samples.data(), samples.size());
    require(backend.received.size() == samples.size() * (during_drain ? 2 : 1),
            "cancellation carried over into the next play");
}

void alsaNull() {
    AlsaAudioPlayback playback({"null", 24000, Channels::Mono});
    const std::vector<std::int16_t> samples(16000, 1000);
    playback.play(samples.data(), samples.size());
    playback.play(samples.data(), 1); // Smaller than a hardware period.
    require(playback.getConfig().sample_rate_hz == 24000, "PCM rate changed");
}

} // namespace

int main() {
    try {
        configuration();
        interleavedPlayback();
        interruptPlayback(false);
        interruptPlayback(true);
        alsaNull();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
