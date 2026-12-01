#include "audio/PlaybackConfig.h"

#include <stdexcept>

namespace smart_home::audio {

void validatePlaybackConfig(const PlaybackConfig &config) {
    if (config.device_name.empty() ||
        config.device_name.find('\0') != std::string::npos)
        throw std::invalid_argument("audio: invalid playback PCM name");
    if (config.sample_rate_hz <= 0)
        throw std::invalid_argument("audio: invalid playback sample rate");
    if (config.channels != Channels::Mono &&
        config.channels != Channels::Stereo)
        throw std::invalid_argument("audio: invalid playback channel count");
}

} // namespace smart_home::audio
