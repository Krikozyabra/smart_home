#pragma once

#include "audio/PlaybackConfig.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace smart_home::audio::detail {

// Only the owner of the active play() calls the PCM sink.
class PcmSink {
  public:
    virtual ~PcmSink() = default;
    virtual void prepare() = 0;
    // Count in interleaved PCM frames or a negative errno.
    virtual long write(const std::int16_t *samples, std::size_t frames) = 0;
    virtual void waitWritable(int stop_fd, int timeout_ms) = 0;
    virtual int drain() = 0;
    virtual void drop() = 0;
};

std::unique_ptr<PcmSink> makeAlsaSink(const PlaybackConfig &config);

} // namespace smart_home::audio::detail
