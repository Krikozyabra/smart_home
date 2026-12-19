#pragma once

#include "voice/VoicePipeline.h"

#include <functional>

namespace smart_home::voice::detail {
struct VoiceTestAccess {
    // Устанавливается до start(). Влияет только на границы окна отмены.
    static void
    setWindowClock(VoicePipeline &pipeline,
                   std::function<std::chrono::steady_clock::time_point()> now);
};
} // namespace smart_home::voice::detail
