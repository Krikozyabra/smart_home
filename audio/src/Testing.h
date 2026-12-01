#pragma once
// Private test seams; never included by public consumers.
#include "PcmSink.h"
#include "PcmSource.h"
#include <audio/AlsaAudioCapture.h>
#include <audio/AlsaAudioPlayback.h>
#include <functional>
#include <thread>

namespace smart_home::audio::detail {
struct TestAccess {
    static std::unique_ptr<AlsaAudioCapture>
    create(AudioConfig config, std::unique_ptr<PcmSource> source,
           ThreadLauncher launcher = {});
    static void setCounters(AlsaAudioCapture &capture, std::uint64_t session,
                            std::uint64_t next_sequence);
};
struct PlaybackTestAccess {
    static std::unique_ptr<AlsaAudioPlayback>
    create(PlaybackConfig config, std::unique_ptr<PcmSink> sink);
};
} // namespace smart_home::audio::detail
