#include "nlu/CascadeNluEngine.h"

#include "Clarification.h"
#include "ServiceExamples.h"
#include "Testing.h"
#include "logging/Logging.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <utility>

namespace smart_home::nlu {
namespace {

using namespace detail;

constexpr auto max_candidates = 8;

bool executable(const ActionList &actions) {
    return !actions.empty() &&
           !std::holds_alternative<RejectAction>(actions.front()) &&
           !std::holds_alternative<ClarifyAction>(actions.front());
}

bool guarded(const RussianText &text) {
    return text.source.find('\0') != std::string_view::npos ||
           text.has(U"не") || text.has(U"нет") || text.has(U"нельзя") ||
           text.has(U"никуда") || text.has(U"никакой") || text.has(U"кроме") ||
           text.has(U"вместо") || text.has(U"или") || text.has(U"если") ||
           text.has(U"когда") || text.has(U"через") || text.has(U"после") ||
           text.has(U"пока") || text.has(U"никогда") || text.has(U"запрещаю") ||
           text.has(U"отмени") || text.has(U"отмена");
}

bool actionCarriesFreeText(FastIntent intent) {
    return intent == FastIntent::AddOrUpdateRoom ||
           intent == FastIntent::AddDevice;
}

bool sameComputedArguments(FastIntent intent, const RussianText &a,
                           const RussianText &b,
                           const HomeContextSnapshot &context) {
    const auto first = extractFastActions(intent, a, context);
    const auto second = extractFastActions(intent, b, context);
    if (!first || first->size() != 1 || !second || second->size() != 1)
        return false;
    if (const auto *left =
            std::get_if<AddOrUpdateRoomAction>(&first->front())) {
        const auto *right =
            std::get_if<AddOrUpdateRoomAction>(&second->front());
        return right && left->room_id == right->room_id &&
               left->name == right->name;
    }
    if (const auto *left =
            std::get_if<AddDeviceRequestAction>(&first->front())) {
        const auto *right =
            std::get_if<AddDeviceRequestAction>(&second->front());
        return right && left->preferred_name == right->preferred_name &&
               left->preferred_room_id == right->preferred_room_id;
    }
    if (const auto *left =
            std::get_if<SetAmbiguityPolicyAction>(&first->front())) {
        const auto *right =
            std::get_if<SetAmbiguityPolicyAction>(&second->front());
        return right && left->policy == right->policy;
    }
    return false;
}

bool sameSource(const RankedCommand &a, const RankedCommand &b,
                const HomeContextSnapshot &context) {
    if (a.source == b.source)
        return true;
    if (!a.source->intent || a.source->intent != b.source->intent)
        return false;
    const auto first = parseRussianText(a.phrase, true);
    const auto second = parseRussianText(b.phrase, true);
    if (actionCarriesFreeText(*a.source->intent) ||
        a.source->intent == FastIntent::SetAmbiguityPolicy)
        return sameComputedArguments(*a.source->intent, first, second, context);
    return canSubstitute(first, second, context, a.source->intent) &&
           canSubstitute(second, first, context, a.source->intent);
}

std::optional<ActionList> sourceActions(const RankedCommand &candidate,
                                        const RussianText &request,
                                        const HomeContextSnapshot &context) {
    const auto intent = candidate.source->intent;
    const auto reference = parseRussianText(candidate.phrase, true);
    if (guarded(reference) ||
        !canSubstitute(request, reference, context, intent))
        return std::nullopt;
    if (!intent)
        return ActionList{ServiceAction{candidate.source->service, {}}};
    if ((actionCarriesFreeText(*intent) ||
         *intent == FastIntent::SetAmbiguityPolicy) &&
        !sameComputedArguments(*intent, request, reference, context))
        return std::nullopt;
    return extractFastActions(*intent, reference, context);
}

bool parameterized(const actions::ActionDescriptor &service,
                   const RussianText &text) {
    if (service.arguments.empty())
        return false;
    const auto required =
        std::any_of(service.arguments.begin(), service.arguments.end(),
                    [](const auto &argument) { return argument.required; });
    return std::any_of(
        service.examples.begin(), service.examples.end(),
        [&](const auto &example) {
            const auto phrase = parseRussianText(example, true);
            if (phrase.words.size() > text.words.size() ||
                (!required && phrase.words.size() == text.words.size()))
                return false;
            return std::equal(phrase.words.begin(), phrase.words.end(),
                              text.words.begin(),
                              [](const auto &left, const auto &right) {
                                  return left.text == right.text &&
                                         left.quoted == right.quoted;
                              });
        });
}

std::uint64_t newGuessId() {
    static std::atomic_uint64_t next{1};
    auto id = next.load(std::memory_order_relaxed);
    do {
        if (id == 0)
            throw std::overflow_error("NLU guess identifiers exhausted.");
    } while (
        !next.compare_exchange_weak(id, id + 1, std::memory_order_relaxed));
    return id;
}

} // namespace

class CascadeNluEngine::Impl {
  public:
    explicit Impl(const NluConfig &config)
        : policy(config.ambiguity_policy),
          threshold(config.fast_path_threshold),
          margin(config.fast_path_margin),
          synonym_threshold(config.synonym_threshold),
          services(config.service_actions),
          fast(std::make_unique<Stage1FastRouter>(config)),
          fallback(config, services) {}

    Impl(const NluConfig &config, FallbackTestHooks hooks, PoolTestHooks pool)
        : policy(config.ambiguity_policy),
          threshold(config.fast_path_threshold),
          margin(config.fast_path_margin),
          synonym_threshold(config.synonym_threshold),
          services(config.service_actions),
          fast(std::make_unique<Stage1FastRouter>(config, std::move(pool))),
          fallback(std::move(hooks), services) {}

    Impl(const NluConfig &config, NluTestAccess::Classifier classifier,
         FallbackTestHooks hooks)
        : policy(config.ambiguity_policy),
          threshold(config.fast_path_threshold),
          margin(config.fast_path_margin),
          synonym_threshold(config.synonym_threshold),
          services(config.service_actions),
          test_examples(indexServiceExamples(services)),
          test_classifier(std::move(classifier)),
          fallback(std::move(hooks), services) {}

    struct Route {
        NluStage stage;
        ActionList actions;
        std::optional<LearnedExample> example{};
        float confidence = 0.F;
    };

    Route route(const RussianText &text, const HomeContextSnapshot &context,
                const std::optional<PendingClarification> &pending) {
        if (text.words.empty())
            return {NluStage::None, reject("Запрос пуст.")};
        if (pending) {
            if (auto actions = resolveAnswer(text, *pending, context))
                return {NluStage::Clarification, std::move(*actions)};
        }
        CommandRanking ranking;
        std::optional<FastPrediction> prediction;
        if (fast)
            ranking = fast->rank(text);
        else if (test_classifier)
            prediction = test_classifier(text);

        if (const auto service_id = exactService(text, ranking);
            service_id && text.source.find('\0') == std::string_view::npos)
            return {NluStage::FastRouter,
                    {ServiceAction{std::string(*service_id), {}}}};
        if (guarded(text))
            return {NluStage::LlamaFallback,
                    reject("Эта формулировка не поддерживается.")};
        if (requiresFallback(text)) {
            auto actions = fallback.interpret(text.source, context);
            if (executable(actions) && actions.size() < 2)
                return {NluStage::LlamaFallback,
                        reject("Не удалось разобрать весь запрос.")};
            return {NluStage::LlamaFallback, std::move(actions)};
        }
        std::vector<std::string_view> parameterized_services;
        for (const auto &service : services.entries()) {
            if (parameterized(service, text))
                parameterized_services.push_back(service.id);
        }
        if (!parameterized_services.empty()) {
            auto actions = fallback.interpret(text.source, context);
            if (!executable(actions))
                return {NluStage::LlamaFallback, std::move(actions)};
            const auto *service = std::get_if<ServiceAction>(&actions.front());
            if (actions.size() == 1 && service && !service->arguments.empty() &&
                std::find(parameterized_services.begin(),
                          parameterized_services.end(),
                          service->id) != parameterized_services.end())
                return {NluStage::LlamaFallback, std::move(actions)};
            return {NluStage::LlamaFallback,
                    reject("Не удалось разобрать параметры сервиса.")};
        }
        auto actions = fast ? fastActions(text, context, ranking)
                            : classifierActions(text, context, prediction);
        if (actions)
            return {NluStage::FastRouter, std::move(*actions)};
        return synonym(text, context, std::move(ranking));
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

    std::optional<SynonymGuess> remember(Route &route,
                                         const ActionList &actions) {
        if (!route.example || !executable(actions))
            return std::nullopt;
        const auto id = newGuessId();
        pending_guess = PendingGuess{id, std::move(*route.example)};
        return SynonymGuess{id, route.confidence};
    }

    void discardGuess() noexcept { pending_guess.reset(); }

    void resolve(std::uint64_t id, bool confirmed) {
        if (!pending_guess || pending_guess->id != id)
            return;
        if (confirmed)
            fast->confirm(pending_guess->example);
        discardGuess();
    }

    void flush() {
        if (fast)
            fast->flush();
    }

    AmbiguityPolicy policy;

  private:
    struct PendingGuess {
        std::uint64_t id;
        LearnedExample example;
    };

    std::optional<std::string_view>
    exactService(const RussianText &text, const CommandRanking &ranking) const {
        if (!fast) {
            const auto match = test_examples.find(text.normalized());
            if (match != test_examples.end())
                return match->second->id;
        }
        for (const auto &candidate : ranking.commands) {
            if (!candidate.source->intent && candidate.exact_source)
                return candidate.source->service;
        }
        return std::nullopt;
    }

    std::optional<ActionList>
    classifierActions(const RussianText &text,
                      const HomeContextSnapshot &context,
                      const std::optional<FastPrediction> &prediction) const {
        if (!prediction || !std::isfinite(prediction->similarity) ||
            !std::isfinite(prediction->margin) ||
            prediction->similarity < threshold || prediction->margin < margin)
            return std::nullopt;
        return extractFastActions(prediction->intent, text, context);
    }

    std::optional<ActionList> fastActions(const RussianText &text,
                                          const HomeContextSnapshot &context,
                                          const CommandRanking &ranking) const {
        if (ranking.embedding.empty() || ranking.commands.empty())
            return std::nullopt;
        const auto &best = ranking.commands.front();
        if (best.similarity < threshold)
            return std::nullopt;
        const auto competitor =
            std::find_if(std::next(ranking.commands.begin()),
                         ranking.commands.end(), [&](const auto &other) {
                             return !sameSource(best, other, context);
                         });
        const auto runner_up = competitor == ranking.commands.end()
                                   ? -1.F
                                   : competitor->similarity;
        if (best.similarity - runner_up < margin)
            return std::nullopt;

        if (best.learned) {
            const auto *service = services.find(best.source->service);
            if (best.source->intent || best.exact_learned ||
                (service && service->arguments.empty())) {
                if (auto actions = sourceActions(best, text, context))
                    return actions;
            }
        }
        if (best.source->intent)
            return extractFastActions(*best.source->intent, text, context);
        return std::nullopt;
    }

    Route synonym(const RussianText &text, const HomeContextSnapshot &context,
                  CommandRanking ranking) {
        const auto no_match = [] {
            return Route{NluStage::LlamaFallback,
                         reject("Не удалось однозначно распознать команду.")};
        };
        if (ranking.embedding.empty())
            return no_match();
        std::vector<const RankedCommand *> distinct;
        std::vector<SynonymCandidate> candidates;
        for (const auto &entry : ranking.commands) {
            if (entry.similarity <= -1.F ||
                std::any_of(distinct.begin(), distinct.end(),
                            [&](const auto *other) {
                                return sameSource(entry, *other, context);
                            }))
                continue;
            distinct.push_back(&entry);
            candidates.push_back({entry.phrase});
            if (candidates.size() == max_candidates)
                break;
        }
        const auto choice =
            fallback.selectSynonym(text.source, context, candidates);
        if (!choice || choice->index >= distinct.size() ||
            !std::isfinite(choice->confidence) || choice->confidence > 1.F ||
            choice->confidence < synonym_threshold)
            return no_match();
        const auto &selected = *distinct[choice->index];
        auto actions = sourceActions(selected, text, context);
        if (!actions)
            return no_match();
        return {NluStage::LlamaFallback, std::move(*actions),
                LearnedExample{selected.source->key, ranking.phrase_hash,
                               std::move(ranking.embedding)},
                choice->confidence};
    }

    const float threshold, margin, synonym_threshold;
    std::uint64_t next_clarification = 1;
    const actions::ActionCatalog services;
    const ServiceExamples test_examples;
    std::unique_ptr<Stage1FastRouter> fast;
    NluTestAccess::Classifier test_classifier;
    Stage2LlamaFallback fallback;
    std::optional<PendingGuess> pending_guess;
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
    impl_->discardGuess();
    const auto start = std::chrono::steady_clock::now();
    auto route =
        impl_->route(parseRussianText(user_text, true), context, pending);
    auto actions = impl_->validate(std::move(route.actions), context);
    auto guess = impl_->remember(route, actions);
    const auto latency = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    return {std::move(actions), route.stage,
            static_cast<std::uint64_t>(latency.count()), guess};
}

void CascadeNluEngine::setAmbiguityPolicy(AmbiguityPolicy policy) noexcept {
    if (impl_ && validPolicy(policy))
        impl_->policy = policy;
}

AmbiguityPolicy CascadeNluEngine::ambiguityPolicy() const noexcept {
    return impl_ ? impl_->policy : AmbiguityPolicy::Clarify;
}

void CascadeNluEngine::resolveGuess(std::uint64_t id, bool confirmed) {
    if (impl_)
        impl_->resolve(id, confirmed);
}

void CascadeNluEngine::flushCommandPool() {
    if (impl_)
        impl_->flush();
}

CascadeNluEngine NluTestAccess::create(const NluConfig &config,
                                       Classifier classifier,
                                       FallbackTestHooks fallback) {
    return CascadeNluEngine(std::make_unique<CascadeNluEngine::Impl>(
        config, std::move(classifier), std::move(fallback)));
}

CascadeNluEngine NluTestAccess::createWithEncoder(const NluConfig &config,
                                                  FallbackTestHooks fallback,
                                                  PoolTestHooks pool) {
    return CascadeNluEngine(std::make_unique<CascadeNluEngine::Impl>(
        config, std::move(fallback), std::move(pool)));
}

} // namespace smart_home::nlu
