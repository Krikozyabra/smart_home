#pragma once

#include "ActionValidator.h"

namespace smart_home::nlu::detail {

std::string buildGrammar(const HomeContextSnapshot &context,
                         const actions::ActionCatalog &services = {});
std::string topologyJson(const HomeContextSnapshot &context);
std::string serviceCatalogJson(const actions::ActionCatalog &services);
std::string stateJson(const HomeContextSnapshot &context);
std::string promptString(std::string_view text);
ActionList decodeActions(std::string_view output);

} // namespace smart_home::nlu::detail
