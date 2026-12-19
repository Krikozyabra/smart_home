#pragma once

#include "ActionValidator.h"
#include "CommandPool.h"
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

struct SourceCommand {
    std::string key;
    std::optional<FastIntent> intent;
    std::string service;
};

struct RankedCommand {
    const SourceCommand *source;
    std::string_view phrase;
    float similarity;
    bool exact_source;
    bool learned;
    bool exact_learned;
};

struct CommandRanking {
    std::vector<RankedCommand> commands;
    std::vector<float> embedding;
    std::uint64_t phrase_hash = 0;
};

class Stage1FastRouter {
  public:
    explicit Stage1FastRouter(const NluConfig &config,
                              PoolTestHooks hooks = {});
    ~Stage1FastRouter();

    std::optional<FastPrediction> classify(const RussianText &text);
    CommandRanking rank(const RussianText &text);
    void confirm(const LearnedExample &example);
    void flush();

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

bool requiresFallback(const RussianText &text);
bool canSubstitute(const RussianText &request, const RussianText &reference,
                   const HomeContextSnapshot &context,
                   std::optional<FastIntent> intent);
bool isRequestVerb(std::u32string_view word);
std::optional<ActionList>
extractFastActions(FastIntent intent, const RussianText &text,
                   const HomeContextSnapshot &context);

} // namespace smart_home::nlu::detail
