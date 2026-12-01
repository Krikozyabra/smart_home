#pragma once

#include "audio/AudioTypes.h"
#include "tts/ITtsSynthesizer.h"

#include <unordered_map>

namespace smart_home::voice::detail {

inline constexpr char UnheardPhrase[] = u8"Я не рассл+ышал.";

class TtsPhraseCache {
  public:
    TtsPhraseCache(tts::ITtsSynthesizer &synthesizer,
                   const std::vector<std::string> &phrases);
    const audio::PcmSamples *find(const std::string &text) const;
    audio::PcmSamples synthesize(std::string_view text);

  private:
    tts::ITtsSynthesizer &synthesizer_;
    std::unordered_map<std::string, audio::PcmSamples> phrases_;
};

} // namespace smart_home::voice::detail
