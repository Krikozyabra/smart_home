#include "voice/VoiceConfig.h"

#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace smart_home::voice {
namespace {

bool validUtf8(std::string_view text) {
    std::size_t offset = 0;
    while (offset < text.size()) {
        const auto lead = static_cast<unsigned char>(text[offset++]);
        if (lead < 0x80)
            continue;

        int remaining = 0;
        std::uint32_t codepoint = 0;
        std::uint32_t minimum = 0;
        if (lead >= 0xC2 && lead <= 0xDF) {
            remaining = 1;
            codepoint = lead & 0x1F;
            minimum = 0x80;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            remaining = 2;
            codepoint = lead & 0x0F;
            minimum = 0x800;
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            remaining = 3;
            codepoint = lead & 0x07;
            minimum = 0x10000;
        } else {
            return false;
        }
        for (int i = 0; i < remaining; ++i) {
            if (offset == text.size())
                return false;
            const auto byte = static_cast<unsigned char>(text[offset++]);
            if ((byte & 0xC0) != 0x80)
                return false;
            codepoint = (codepoint << 6) | (byte & 0x3F);
        }
        if (codepoint < minimum || codepoint > 0x10FFFF ||
            (codepoint >= 0xD800 && codepoint <= 0xDFFF))
            return false;
    }
    return true;
}

void validateThreshold(float value, const char *name) {
    if (!std::isfinite(value) || value <= 0.0f || value > 1.0f)
        throw std::invalid_argument(std::string("voice: invalid ") + name);
}

void validateDuration(int value, const char *name, bool frame_aligned = false) {
    if (frame_aligned ? value < 0 || value % 80 != 0 : value <= 0)
        throw std::invalid_argument(std::string("voice: invalid ") + name);
}

} // namespace

void validateConfig(const VoiceConfig &config) {
    validateThreshold(config.wake_threshold, "wake_threshold");
    validateThreshold(config.vad_energy_threshold, "vad_energy_threshold");
    if (config.vad_onset_frames < 1)
        throw std::invalid_argument("voice: vad_onset_frames must be positive");
    if (config.max_utterance_seconds < 1 || config.max_utterance_seconds > 30)
        throw std::invalid_argument(
            "voice: max_utterance_seconds must be in 1..30");

    validateDuration(config.vad_pre_roll_ms, "vad_pre_roll_ms", true);
    validateDuration(config.post_playback_guard_ms, "post_playback_guard_ms",
                     true);
    validateDuration(config.vad_onset_timeout_ms, "vad_onset_timeout_ms");
    validateDuration(config.vad_silence_hangover_ms, "vad_silence_hangover_ms");
    validateDuration(config.turn_response_timeout_ms,
                     "turn_response_timeout_ms");
    validateDuration(config.clarify_listen_timeout_ms,
                     "clarify_listen_timeout_ms");
    for (const auto &phrase : config.cached_phrases)
        if (phrase.empty() || !validUtf8(phrase))
            throw std::invalid_argument(
                "voice: cached phrases must be nonempty UTF-8");
}

} // namespace smart_home::voice
