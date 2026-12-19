#pragma once

#include "ActionValidator.h"

#include <functional>
#include <memory>

namespace smart_home::nlu::detail {

struct SynonymCandidate {
    std::string_view phrase;
};

struct SynonymChoice {
    std::size_t index;
    float confidence;
};

struct FallbackTestHooks {
    std::function<void(std::string_view system, std::string_view grammar)>
        prepare;
    std::function<std::string(std::string_view turn)> generate;
    std::function<std::vector<float>(std::string_view turn,
                                     const std::vector<SynonymCandidate> &)>
        score{};
    std::function<std::optional<SynonymChoice>(
        std::string_view turn, const std::vector<SynonymCandidate> &)>
        select{};
};

class Stage2LlamaFallback {
  public:
    Stage2LlamaFallback(const NluConfig &config,
                        const actions::ActionCatalog &services);
    Stage2LlamaFallback(FallbackTestHooks hooks,
                        const actions::ActionCatalog &services);
    ~Stage2LlamaFallback();

    ActionList interpret(std::string_view user_text,
                         const HomeContextSnapshot &context);
    std::optional<SynonymChoice>
    selectSynonym(std::string_view user_text,
                  const HomeContextSnapshot &context,
                  const std::vector<SynonymCandidate> &candidates);

  private:
    void prepare(const HomeContextSnapshot &context);
    class Llama;
    std::unique_ptr<Llama> llama_;
    FallbackTestHooks hooks_;
    const actions::ActionCatalog &services_;
    std::optional<std::uint64_t> prepared_revision_;
};

} // namespace smart_home::nlu::detail
