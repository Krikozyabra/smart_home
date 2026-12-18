#pragma once

#include "actions/ActionCatalog.h"

#include <map>

namespace smart_home::nlu::detail {

using ServiceExamples = std::map<std::string, const actions::ActionDescriptor *>;

// The catalog owns the indexed descriptors for the lifetime of the index.
ServiceExamples indexServiceExamples(const actions::ActionCatalog &catalog);

} // namespace smart_home::nlu::detail
