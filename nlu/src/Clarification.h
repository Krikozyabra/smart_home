#pragma once

#include "ActionValidator.h"
#include "RussianTextNorm.h"

namespace smart_home::nlu::detail {

ActionList proposeClarification(PendingClarification pending);
ActionList completeRequest(PendingClarification request,
                           const HomeContextSnapshot &context);
ActionList applyPolicy(PendingClarification pending,
                       const HomeContextSnapshot &context,
                       AmbiguityPolicy policy);
std::optional<ActionList> resolveAnswer(const RussianText &text,
                                        const PendingClarification &pending,
                                        const HomeContextSnapshot &context);
bool isPercent(std::u32string_view word);

} // namespace smart_home::nlu::detail
