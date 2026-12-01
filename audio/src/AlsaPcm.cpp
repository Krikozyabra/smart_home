#include "PcmSink.h"
#include "PcmSource.h"
#include <algorithm>
#include <alsa/asoundlib.h>
#include <cerrno>
#include <limits>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace smart_home::audio::detail {
namespace {
void check(int result, std::string_view operation) {
    if (result < 0)
        throw std::runtime_error(std::string("audio ALSA ") +
                                 std::string(operation) + ": " +
                                 snd_strerror(result));
}
struct PcmCloser {
    void operator()(snd_pcm_t *pcm) const noexcept { snd_pcm_close(pcm); }
};
class AlsaPcm {
  public:
    AlsaPcm(const std::string &device, int sample_rate, Channels channels,
            snd_pcm_stream_t stream)
        : capture_(stream == SND_PCM_STREAM_CAPTURE) {
        snd_pcm_t *raw = nullptr;
        check(snd_pcm_open(&raw, device.c_str(), stream, SND_PCM_NONBLOCK),
              capture_ ? "open capture PCM" : "open playback PCM");
        pcm_.reset(raw);
        snd_pcm_hw_params_t *params_raw = nullptr;
        check(snd_pcm_hw_params_malloc(&params_raw), "allocate hw params");
        std::unique_ptr<snd_pcm_hw_params_t, decltype(&snd_pcm_hw_params_free)>
            params(params_raw, snd_pcm_hw_params_free);
        check(snd_pcm_hw_params_any(pcm_.get(), params.get()), "hw params any");
        check(snd_pcm_hw_params_set_access(pcm_.get(), params.get(),
                                           SND_PCM_ACCESS_RW_INTERLEAVED),
              "interleaved access");
        check(snd_pcm_hw_params_set_format(pcm_.get(), params.get(),
                                           SND_PCM_FORMAT_S16),
              "PCM16 format");
        check(snd_pcm_hw_params_set_channels(pcm_.get(), params.get(),
                                             static_cast<unsigned>(channels)),
              "channels=" + std::to_string(static_cast<unsigned>(channels)));
        check(snd_pcm_hw_params_set_rate(pcm_.get(), params.get(),
                                         static_cast<unsigned>(sample_rate), 0),
              "exact sample rate=" + std::to_string(sample_rate));
        unsigned period_us = 20000;
        unsigned buffer_us = 200000;
        check(snd_pcm_hw_params_set_period_time_near(pcm_.get(), params.get(),
                                                     &period_us, nullptr),
              "period time");
        check(snd_pcm_hw_params_set_buffer_time_near(pcm_.get(), params.get(),
                                                     &buffer_us, nullptr),
              "buffer time");
        check(snd_pcm_hw_params(pcm_.get(), params.get()), "apply hw params");
        unsigned rate = 0, actual_channels = 0;
        snd_pcm_format_t format;
        check(snd_pcm_hw_params_get_rate(params.get(), &rate, nullptr),
              "get rate");
        check(snd_pcm_hw_params_get_channels(params.get(), &actual_channels),
              "get channels");
        check(snd_pcm_hw_params_get_format(params.get(), &format),
              "get format");
        if (rate != static_cast<unsigned>(sample_rate) ||
            actual_channels != static_cast<unsigned>(channels) ||
            format != SND_PCM_FORMAT_S16)
            throw std::runtime_error(
                "audio ALSA: negotiated PCM format differs from request");
        const int count = snd_pcm_poll_descriptors_count(pcm_.get());
        check(count, "poll descriptors count");
        if (count == 0)
            throw std::runtime_error("audio ALSA: PCM has no poll descriptors");
        descriptor_count_ = static_cast<unsigned>(count);
        descriptors_.resize(descriptor_count_ + 1);
        check(snd_pcm_poll_descriptors(pcm_.get(), descriptors_.data(),
                                       descriptor_count_),
              "poll descriptors");
    }
    snd_pcm_t *get() const noexcept { return pcm_.get(); }

    static snd_pcm_uframes_t boundedFrames(std::size_t frames) {
        return std::min(frames,
                        static_cast<std::size_t>(
                            std::numeric_limits<snd_pcm_sframes_t>::max()));
    }
    bool wait(int stop_fd, int timeout_ms) {
        for (auto &descriptor : descriptors_)
            descriptor.revents = 0;
        descriptors_.back() = pollfd{stop_fd, POLLIN, 0};
        const int result =
            ::poll(descriptors_.data(), descriptors_.size(), timeout_ms);
        if (result < 0) {
            if (errno == EINTR)
                return false;
            throw std::runtime_error("audio ALSA: poll failed");
        }
        if (result == 0 || descriptors_.back().revents != 0)
            return false;
        unsigned short events = 0;
        check(snd_pcm_poll_descriptors_revents(pcm_.get(), descriptors_.data(),
                                               descriptor_count_, &events),
              "poll revents");
        if (events & (POLLERR | POLLHUP | POLLNVAL))
            throw std::runtime_error(
                capture_ ? "audio ALSA: capture poll reported device failure"
                         : "audio ALSA: playback poll reported device failure");
        return (events & (capture_ ? POLLIN : POLLOUT)) != 0;
    }

  private:
    std::unique_ptr<snd_pcm_t, PcmCloser> pcm_;
    const bool capture_;
    unsigned descriptor_count_ = 0;
    std::vector<pollfd> descriptors_;
};

class AlsaSource final : public PcmSource {
  public:
    explicit AlsaSource(const AudioConfig &config)
        : pcm_(config.device_name, config.sample_rate_hz, config.channels,
               SND_PCM_STREAM_CAPTURE) {}

    void begin() override {
        check(snd_pcm_prepare(pcm_.get()), "prepare capture");
        check(snd_pcm_start(pcm_.get()), "start capture");
    }
    void finish() override { check(snd_pcm_drop(pcm_.get()), "drop capture"); }
    long read(std::int16_t *destination, std::size_t frames) override {
        return snd_pcm_readi(pcm_.get(), destination,
                             AlsaPcm::boundedFrames(frames));
    }
    bool wait(int stop_fd, int timeout_ms) override {
        return pcm_.wait(stop_fd, timeout_ms);
    }

  private:
    AlsaPcm pcm_;
};

class AlsaSink final : public PcmSink {
  public:
    explicit AlsaSink(const PlaybackConfig &config)
        : pcm_(config.device_name, config.sample_rate_hz, config.channels,
               SND_PCM_STREAM_PLAYBACK) {}

    void prepare() override {
        check(snd_pcm_prepare(pcm_.get()), "prepare playback");
    }
    long write(const std::int16_t *samples, std::size_t frames) override {
        return snd_pcm_writei(pcm_.get(), samples,
                              AlsaPcm::boundedFrames(frames));
    }
    void waitWritable(int stop_fd, int timeout_ms) override {
        pcm_.wait(stop_fd, timeout_ms);
    }
    int drain() override { return snd_pcm_drain(pcm_.get()); }
    void drop() override { check(snd_pcm_drop(pcm_.get()), "drop playback"); }

  private:
    AlsaPcm pcm_;
};
} // namespace
std::unique_ptr<PcmSource> makeAlsaSource(const AudioConfig &config) {
    return std::make_unique<AlsaSource>(config);
}
std::unique_ptr<PcmSink> makeAlsaSink(const PlaybackConfig &config) {
    return std::make_unique<AlsaSink>(config);
}
} // namespace smart_home::audio::detail
