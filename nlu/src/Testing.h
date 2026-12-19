#pragma once

#include "Stage1FastRouter.h"
#include "Stage2LlamaFallback.h"
#include "nlu/CascadeNluEngine.h"

namespace smart_home::nlu::detail {

struct NluTestAccess {
    using Classifier =
        std::function<std::optional<FastPrediction>(const RussianText &)>;

    static CascadeNluEngine create(const NluConfig &config,
                                   Classifier classifier,
                                   FallbackTestHooks fallback);
    static CascadeNluEngine createWithEncoder(const NluConfig &config,
                                              FallbackTestHooks fallback,
                                              PoolTestHooks pool = {});
    static bool parsesGrammar(const std::string &grammar);
};

} // namespace smart_home::nlu::detail
