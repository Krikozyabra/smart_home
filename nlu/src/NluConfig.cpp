#include "nlu/NluConfig.h"

#include "ActionValidator.h"
#include "ServiceExamples.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace smart_home::nlu {
namespace {

void readableFile(const std::string &path, const char *field) {
    std::error_code error;
    if (path.empty() || path.find('\0') != std::string::npos ||
        !std::filesystem::is_regular_file(path, error) || error ||
        std::ifstream(path, std::ios::binary).peek() ==
            std::char_traits<char>::eof()) {
        throw std::invalid_argument(
            std::string("NLU requires a readable nonempty file for ") + field);
    }
}

} // namespace

void validateConfig(const NluConfig &config) {
    if (config.num_threads < 1 || config.num_threads > 4)
        throw std::invalid_argument("NLU num_threads must be between 1 and 4.");
    if (!std::isfinite(config.fast_path_threshold) ||
        config.fast_path_threshold <= 0.F || config.fast_path_threshold > 1.F)
        throw std::invalid_argument(
            "NLU fast_path_threshold must be in (0, 1].");
    if (!std::isfinite(config.fast_path_margin) ||
        config.fast_path_margin < 0.F || config.fast_path_margin >= 1.F)
        throw std::invalid_argument("NLU fast_path_margin must be in [0, 1).");
    if (!std::isfinite(config.synonym_threshold) ||
        config.synonym_threshold <= 0.5F || config.synonym_threshold > 1.F)
        throw std::invalid_argument(
            "NLU synonym_threshold must be in (0.5, 1].");
    if (config.command_pool_save_every == 0 ||
        config.command_pool_path.native().find('\0') != std::string::npos)
        throw std::invalid_argument("Invalid NLU command-pool settings.");
    if (config.context_tokens < 512 || config.max_output_tokens < 1 ||
        config.max_output_tokens > config.context_tokens - 384)
        throw std::invalid_argument("NLU context requires at least 512 tokens "
                                    "and 384 reserved prompt tokens.");
    if (!std::isfinite(config.temperature) || config.temperature < 0.F ||
        config.temperature > 2.F)
        throw std::invalid_argument("NLU temperature must be in [0, 2].");
    if (!detail::validPolicy(config.ambiguity_policy))
        throw std::invalid_argument("Invalid NLU ambiguity policy.");

    detail::indexServiceExamples(config.service_actions);
    for (const auto &[id, revision] : config.service_command_revisions) {
        if (!config.service_actions.find(id) || revision.empty())
            throw std::invalid_argument(
                "Invalid NLU service command revision.");
    }
    readableFile(config.fast_model_path, "fast_model_path");
    readableFile(config.fast_vocab_path, "fast_vocab_path");
    readableFile(config.fast_intents_path, "fast_intents_path");
    readableFile(config.llm_model_path, "llm_model_path");
}

} // namespace smart_home::nlu
