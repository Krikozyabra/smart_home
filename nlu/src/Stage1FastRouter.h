#pragma once

#include "ActionValidator.h"
#include "RussianTextNorm.h"

#include <memory>

namespace smart_home::nlu::detail {

enum class FastIntent {
    TurnOn,
    TurnOff,
    SetBrightness,
    IncreaseBrightness,
    DecreaseBrightness,
    SetColor,
    ReadStatus,
    ReadOnOff,
    ReadBrightness,
    ReadColor,
    ReadTemperature,
    ReadHumidity,
    ReadContact,
    ReadBattery,
    ReadPower,
    Scan,
    Save,
    SetAmbiguityPolicy,
    AddOrUpdateRoom,
    AssignDeviceRoom,
    AddDevice,
    Count
};

struct FastPrediction {
    FastIntent intent;
    float similarity;
    float margin;
};

class Stage1FastRouter {
  public:
    explicit Stage1FastRouter(const NluConfig &config);
    ~Stage1FastRouter();

    std::optional<FastPrediction> classify(const RussianText &text);

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

bool requiresFallback(const RussianText &text);
bool isRequestVerb(std::u32string_view word);
std::optional<ActionList>
extractFastActions(FastIntent intent, const RussianText &text,
                   const HomeContextSnapshot &context);

} // namespace smart_home::nlu::detail
