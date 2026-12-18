#include "nlu/CascadeNluEngine.h"

#include "Clarification.h"
#include "ServiceExamples.h"
#include "Testing.h"
#include "logging/Logging.h"

#include <chrono>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace smart_home::nlu {
namespace {

using namespace detail;

} // namespace

class CascadeNluEngine::Impl {
  public:
    explicit Impl(const NluConfig &config)
        : threshold(config.fast_path_threshold),
          margin(config.fast_path_margin), policy(config.ambiguity_policy),
          services(config.service_actions),
          examples(indexServiceExamples(services)),
          fast(std::make_unique<Stage1FastRouter>(config)),
          fallback(config, services) {}

    Impl(const NluConfig &config, NluTestAccess::Classifier classifier,
         FallbackTestHooks hooks)
        : threshold(config.fast_path_threshold),
          margin(config.fast_path_margin), policy(config.ambiguity_policy),
          services(config.service_actions),
          examples(indexServiceExamples(services)),
          test_classifier(std::move(classifier)),
          fallback(std::move(hooks), services) {}

    std::pair<NluStage, ActionList>
    route(const RussianText &text, const HomeContextSnapshot &context,
          const std::optional<PendingClarification> &pending) {
        if (text.words.empty())
            return {NluStage::None, reject("Запрос пуст.")};
        if (pending) {
            if (auto actions = resolveAnswer(text, *pending, context))
                return {NluStage::Clarification, std::move(*actions)};
        }
        if (!examples.empty() &&
            text.source.find('\0') == std::string_view::npos) {
            const auto match = examples.find(text.normalized());
            if (match != examples.end())
                return {NluStage::FastRouter,
                        ActionList{ServiceAction{match->second->id, {}}}};
        }
        if (!requiresFallback(text)) {
            const auto prediction =
                fast ? fast->classify(text) : test_classifier(text);
            if (prediction && std::isfinite(prediction->similarity) &&
                std::isfinite(prediction->margin) &&
                prediction->similarity >= threshold &&
                prediction->margin >= margin) {
                if (auto actions =
                        extractFastActions(prediction->intent, text, context))
                    return {NluStage::FastRouter, std::move(*actions)};
            }
        }
        return {NluStage::LlamaFallback,
                fallback.interpret(text.source, context)};
    }

    ActionList validate(ActionList actions,
                        const HomeContextSnapshot &context) {
        if (actions.size() == 1) {
            if (auto *clarify = std::get_if<ClarifyAction>(&actions.front()))
                actions =
                    applyPolicy(std::move(clarify->pending), context, policy);
        }
        actions = validateActions(std::move(actions), context, services);
        if (actions.size() == 1) {
            if (auto *clarify = std::get_if<ClarifyAction>(&actions.front()))
                clarify->pending.clarification_id = next_clarification++;
        }
        return actions;
    }

    float threshold;
    float margin;
    AmbiguityPolicy policy;

  private:
    std::uint64_t next_clarification = 1;
    const actions::ActionCatalog services;
    const ServiceExamples examples;
    std::unique_ptr<Stage1FastRouter> fast;
    NluTestAccess::Classifier test_classifier;
    Stage2LlamaFallback fallback;
};

CascadeNluEngine::CascadeNluEngine(const NluConfig &config) {
    validateConfig(config);
    impl_ = std::make_unique<Impl>(config);
    logging::log(logging::Level::Info, "nlu",
                 "Loaded and warmed up both NLU models.");
}

CascadeNluEngine::CascadeNluEngine(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
CascadeNluEngine::CascadeNluEngine(CascadeNluEngine &&) noexcept = default;
CascadeNluEngine &
CascadeNluEngine::operator=(CascadeNluEngine &&) noexcept = default;
CascadeNluEngine::~CascadeNluEngine() = default;

NluResult CascadeNluEngine::interpret(
    std::string_view user_text, const HomeContextSnapshot &context,
    const std::optional<PendingClarification> &pending) {
    if (!impl_)
        throw std::logic_error(
            "Cannot interpret with a moved-from NLU engine.");
    const auto start = std::chrono::steady_clock::now();
    auto [stage, proposed] =
        impl_->route(parseRussianText(user_text, true), context, pending);
    auto actions = impl_->validate(std::move(proposed), context);
    const auto latency = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    return {std::move(actions), stage,
            static_cast<std::uint64_t>(latency.count())};
}

void CascadeNluEngine::setAmbiguityPolicy(AmbiguityPolicy policy) noexcept {
    if (impl_ && validPolicy(policy))
        impl_->policy = policy;
}

AmbiguityPolicy CascadeNluEngine::ambiguityPolicy() const noexcept {
    return impl_ ? impl_->policy : AmbiguityPolicy::Clarify;
}

CascadeNluEngine NluTestAccess::create(const NluConfig &config,
                                       Classifier classifier,
                                       FallbackTestHooks fallback) {
    return CascadeNluEngine(std::make_unique<CascadeNluEngine::Impl>(
        config, std::move(classifier), std::move(fallback)));
}

} // namespace smart_home::nlu
