#include "VoiceRuntimeStack.h"

namespace smart_home::runtime {
VoiceRuntimeStack::VoiceRuntimeStack(const VoiceSettings &settings,
                                     events::Reactor &reactor,
                                     events::EventBus &bus)
    : capture_(settings.capture), playback_(settings.playback),
      oww_(settings.oww), stt_(settings.stt), nlu_(settings.nlu),
      tts_(settings.tts), pipeline_(settings.pipeline, capture_, playback_,
                                    oww_, stt_, nlu_, tts_, reactor, bus) {}
} // namespace smart_home::runtime
