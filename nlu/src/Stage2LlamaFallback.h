#pragma once

#include "ActionValidator.h"

#include <functional>
#include <memory>

namespace smart_home::nlu::detail {

struct FallbackTestHooks {
    std::function<void(std::string_view system, std::string_view grammar)>
        prepare;
    std::function<std::string(std::string_view turn)> generate;
};

class Stage2LlamaFallback {
  public:
    explicit Stage2LlamaFallback(const NluConfig &config);
    explicit Stage2LlamaFallback(FallbackTestHooks hooks);
    ~Stage2LlamaFallback();

    ActionList interpret(std::string_view user_text,
                         const HomeContextSnapshot &context);

  private:
    class Llama;
    std::unique_ptr<Llama> llama_;
    FallbackTestHooks hooks_;
    std::optional<std::uint64_t> prepared_revision_;
};

} // namespace smart_home::nlu::detail
