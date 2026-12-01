#include "TtsPhraseCache.h"

#include <stdexcept>
#include <utility>

namespace smart_home::voice::detail {

TtsPhraseCache::TtsPhraseCache(tts::ITtsSynthesizer &synthesizer,
                               const std::vector<std::string> &phrases)
    : synthesizer_(synthesizer) {
    auto fallback = synthesize(UnheardPhrase);
    if (fallback.empty())
        throw std::runtime_error(
            "voice: TTS returned no PCM for the fallback phrase");
    phrases_.emplace(UnheardPhrase, std::move(fallback));
    for (const auto &text : phrases)
        if (phrases_.find(text) == phrases_.end())
            phrases_.emplace(text, synthesize(text));
}

const audio::PcmSamples *TtsPhraseCache::find(const std::string &text) const {
    const auto found = phrases_.find(text);
    return found == phrases_.end() ? nullptr : &found->second;
}

audio::PcmSamples TtsPhraseCache::synthesize(std::string_view text) {
    auto result = synthesizer_.synthesize(text);
    if (!result.empty() &&
        (result.samples_pcm16.empty() ||
         result.sample_rate_hz != synthesizer_.getConfig().sample_rate_hz))
        throw std::runtime_error("voice: TTS returned incompatible PCM");
    return std::move(result.samples_pcm16);
}

} // namespace smart_home::voice::detail
