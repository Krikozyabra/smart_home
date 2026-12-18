#include "actions/ActionRegistry.h"

#include <stdexcept>
#include <utility>

namespace smart_home::actions {
namespace {

class FunctionAction final : public IAction {
  public:
    explicit FunctionAction(ActionRegistry::Handler handler)
        : handler_(std::move(handler)) {}

    ActionResult execute(const ServiceAction &action,
                         const ActionContext &context) override {
        return handler_(action, context);
    }

  private:
    ActionRegistry::Handler handler_;
};

} // namespace

bool ActionContext::expired() const noexcept {
    return cancelled.load(std::memory_order_relaxed) ||
           std::chrono::steady_clock::now() >= deadline;
}

void ActionRegistry::add(ActionDescriptor descriptor,
                         std::unique_ptr<IAction> handler) {
    if (!handler)
        throw std::invalid_argument("Service action handler is required.");

    handlers_.push_back(std::move(handler));
    try {
        catalog_.add(std::move(descriptor));
    } catch (...) {
        handlers_.pop_back();
        throw;
    }
}

void ActionRegistry::add(ActionDescriptor descriptor, Handler handler) {
    if (!handler)
        throw std::invalid_argument("Service action handler is required.");
    add(std::move(descriptor),
        std::make_unique<FunctionAction>(std::move(handler)));
}

const ActionCatalog &ActionRegistry::catalog() const { return catalog_; }

ActionResult ActionRegistry::execute(const ServiceAction &action,
                                     const ActionContext &context) const {
    if (!catalog_.accepts(action))
        throw std::invalid_argument(
            "Unknown service action or invalid arguments.");
    if (context.expired())
        return {ActionResult::Status::Failed, std::nullopt};

    // Handlers and descriptors are stored in the same registration order.
    const auto index = catalog_.find(action.id) - catalog_.entries().data();
    return handlers_[index]->execute(action, context);
}

} // namespace smart_home::actions
