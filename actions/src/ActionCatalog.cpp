#include "actions/ActionCatalog.h"
#include "ActionText.h"

#include <algorithm>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace smart_home::actions {
namespace {

bool isLowercase(char c) noexcept { return c >= 'a' && c <= 'z'; }

bool validName(std::string_view name) {
    return !name.empty() && isLowercase(name.front()) &&
           std::all_of(name.begin() + 1, name.end(), [](char c) {
               return isLowercase(c) || (c >= '0' && c <= '9') || c == '_';
           });
}

bool validId(std::string_view id) {
    auto dot = id.find('.');
    if (dot == std::string_view::npos)
        return false;
    while (dot != std::string_view::npos) {
        if (!validName(id.substr(0, dot)))
            return false;
        id.remove_prefix(dot + 1);
        dot = id.find('.');
    }
    return validName(id);
}

bool validType(ArgumentType type) {
    switch (type) {
    case ArgumentType::String:
    case ArgumentType::Integer:
    case ArgumentType::Boolean:
        return true;
    }
    return false;
}

bool matches(ArgumentType type, const Value &value) {
    switch (type) {
    case ArgumentType::String: {
        const auto *text = std::get_if<std::string>(&value);
        return text && detail::isText(*text);
    }
    case ArgumentType::Integer:
        return std::holds_alternative<int>(value);
    case ArgumentType::Boolean:
        return std::holds_alternative<bool>(value);
    }
    return false;
}

} // namespace

void ActionCatalog::add(ActionDescriptor descriptor) {
    if (!validId(descriptor.id) || find(descriptor.id))
        throw std::invalid_argument("Invalid or duplicate service action ID.");
    if (!detail::isText(descriptor.description) ||
        descriptor.examples.empty() ||
        !std::all_of(descriptor.examples.begin(), descriptor.examples.end(),
                     detail::isText))
        throw std::invalid_argument(
            "Invalid service action description or examples.");

    std::unordered_set<std::string_view> names;
    for (const auto &argument : descriptor.arguments) {
        if (!validName(argument.name) || !validType(argument.type) ||
            !names.insert(argument.name).second)
            throw std::invalid_argument(
                "Invalid or duplicate service action parameter.");
    }
    entries_.push_back(std::move(descriptor));
}

const ActionDescriptor *ActionCatalog::find(std::string_view id) const {
    const auto found =
        std::find_if(entries_.begin(), entries_.end(),
                     [id](const auto &item) { return item.id == id; });
    return found != entries_.end() ? &*found : nullptr;
}

const std::vector<ActionDescriptor> &ActionCatalog::entries() const {
    return entries_;
}

bool ActionCatalog::accepts(const ServiceAction &action) const {
    const auto *descriptor = find(action.id);
    if (!descriptor)
        return false;

    std::size_t matched = 0;
    for (const auto &argument : descriptor->arguments) {
        const auto found = action.arguments.find(argument.name);
        if (found == action.arguments.end()) {
            if (argument.required)
                return false;
        } else {
            if (!matches(argument.type, found->second))
                return false;
            ++matched;
        }
    }
    return matched == action.arguments.size();
}

} // namespace smart_home::actions
