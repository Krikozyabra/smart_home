#include "ServiceExamples.h"

#include "RussianTextNorm.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace smart_home::nlu::detail {

ServiceExamples indexServiceExamples(const actions::ActionCatalog &catalog) {
    ServiceExamples examples;
    for (const auto &service : catalog.entries()) {
        for (const auto &example : service.examples) {
            auto phrase = parseRussianText(example, true).normalized();
            if (!validName(example) || phrase.empty())
                throw std::invalid_argument(
                    "Empty or invalid NLU service example.");
            const auto [entry, added] =
                examples.emplace(std::move(phrase), &service);
            if (!added && entry->second != &service)
                throw std::invalid_argument(
                    "Conflicting normalized NLU service examples.");
        }
    }
    for (auto it = examples.begin(); it != examples.end();) {
        const auto &arguments = it->second->arguments;
        if (std::any_of(arguments.begin(), arguments.end(),
                        [](const auto &argument) { return argument.required; }))
            it = examples.erase(it);
        else
            ++it;
    }
    return examples;
}

} // namespace smart_home::nlu::detail
