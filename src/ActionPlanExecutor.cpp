#include "ActionPlanExecutor.h"
#include "RussianReplyFormatter.h"
#include "logging/Logging.h"
#include "nlu/ActionPlan.h"

#include <algorithm>
#include <stdexcept>

namespace smart_home::runtime {
namespace {
using namespace std::chrono_literals;
constexpr std::size_t MaxSteps = 32;
constexpr auto Failure = "Не удалось выполнить действие.";
constexpr auto Timeout = "Не удалось дождаться ответа сервиса.";

std::string serviceReply(const actions::ActionResult &result) {
    if (result.reply) {
        if (!formatRussianReply(*result.reply).empty())
            return *result.reply;
        return Failure;
    }
    return result.status == actions::ActionResult::Status::Failed ? Failure
                                                                  : "";
}
} // namespace

ActionPlanExecutor::ActionPlanExecutor(const ActionSettings &settings,
                                       DeviceController &devices,
                                       events::Reactor &reactor,
                                       events::EventBus &bus,
                                       cli::ICliOutputSink &output, Reply reply)
    : settings_(settings), devices_(devices), reactor_(reactor), bus_(bus),
      output_(output), reply_(std::move(reply)),
      results_(bus.subscribe<Completed>([this](const auto &e) { receive(e); })),
      worker_([this] { run(); }) {}

ActionPlanExecutor::~ActionPlanExecutor() { stop(); }

void ActionPlanExecutor::cancel() noexcept {
    if (!pending_)
        return;
    pending_->cancelled->store(true);
    pending_.reset();
    std::lock_guard<std::mutex> lock(mutex_);
    tasks_.clear();
}

void ActionPlanExecutor::stop() noexcept {
    results_.cancel();
    cancel();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    ready_.notify_one();
    if (worker_.joinable())
        worker_.join();
}

std::vector<nlu::NluAction>
ActionPlanExecutor::expand(const std::vector<nlu::NluAction> &plan) const {
    std::vector<nlu::NluAction> expanded;
    bool scenario = false;
    const auto &catalog = settings_.registry.catalog();
    for (const auto &step : plan) {
        const auto *service = std::get_if<nlu::ServiceAction>(&step);
        if (!service) {
            expanded.push_back(step);
        } else if (const auto it = settings_.scenarios.find(service->id);
                   it != settings_.scenarios.end()) {
            if (!service->arguments.empty())
                throw std::invalid_argument(
                    "Scenario does not take arguments.");
            scenario = true;
            expanded.insert(expanded.end(), it->second.begin(),
                            it->second.end());
        } else {
            if (!catalog.accepts(*service))
                throw std::invalid_argument("Invalid service action.");
            expanded.push_back(step);
        }
        if (expanded.size() > MaxSteps)
            throw std::invalid_argument("Service plan is too long.");
    }
    if (scenario &&
        !nlu::validActionPlan(expanded, devices_.homeContext(), catalog))
        throw std::invalid_argument("Scenario is not available in this home.");
    return expanded;
}

void ActionPlanExecutor::execute(
    const voice::VoiceTurnCompletedEvent &event,
    const std::function<void(nlu::AmbiguityPolicy)> &set_policy,
    VoiceExecution *guess) {
    cancel();
    const auto &requested = event.nlu_result.actions;
    const bool has_services =
        std::any_of(requested.begin(), requested.end(), [](const auto &step) {
            return std::holds_alternative<nlu::ServiceAction>(step);
        });
    const auto expanded =
        has_services ? expand(requested) : std::vector<nlu::NluAction>{};
    const auto &plan = has_services ? expanded : requested;
    const auto now = Clock::now();
    if (event.response_deadline <= now)
        return;
    const auto margin =
        std::min(Clock::duration(100ms), (event.response_deadline - now) / 4);
    const auto deadline = event.response_deadline - margin;
    pending_.emplace(event.turn_id, deadline, plan.size());
    auto &current = *pending_;
    if (has_services) {
        current.timer = reactor_.addTimer(
            std::chrono::ceil<std::chrono::milliseconds>(deadline - now), false,
            [this, id = event.turn_id] {
                if (pending_ && pending_->turn == id)
                    finish();
            });
    }
    auto status = devices_.runVoiceBatch(
        plan, output_,
        [&](const auto &apply) {
            if (guess)
                guess->started = !plan.empty();
            for (std::size_t i = 0; i < plan.size(); ++i) {
                const auto &step = plan[i];
                auto &part = current.parts[i];
                try {
                    if (const auto *service =
                            std::get_if<nlu::ServiceAction>(&step)) {
                        submit(i, *service);
                        if (guess)
                            guess->irreversible = true;
                    } else if (const auto *policy =
                                   std::get_if<nlu::SetAmbiguityPolicyAction>(
                                       &step)) {
                        set_policy(policy->policy);
                        if (guess)
                            guess->previous_policy = event.policy;
                        part = "Правило уточнения установлено.";
                    } else
                        part = apply(step);
                } catch (const std::exception &) {
                    current.succeeded = false;
                    part = Failure;
                    logging::log(logging::Level::Warn, "Runtime",
                                 "Voice action failed.");
                }
            }
        },
        guess);
    // HomeChangedEvent may have stopped voice synchronously during
    // runVoiceBatch.
    if (!pending_)
        return;
    current.succeeded &= status.succeeded && !plan.empty();
    if (guess && status.save_position)
        guess->save_positions.push_back(status.save_position);
    current.parts.back() =
        plan.empty() ? "Нет действий для выполнения." : std::move(status.text);
    if (!current.waiting || Clock::now() >= deadline)
        finish();
}

void ActionPlanExecutor::submit(std::size_t index,
                                const actions::ServiceAction &action) {
    auto &turn = *pending_;
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || tasks_.size() >= MaxSteps) {
        turn.succeeded = false;
        turn.parts[index] = Failure;
        return;
    }
    tasks_.push_back({turn.turn, index, action, turn.deadline, turn.cancelled});
    turn.parts[index].reset();
    ++turn.waiting;
    ready_.notify_one();
}

void ActionPlanExecutor::run() noexcept {
    for (;;) {
        Task task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            ready_.wait(lock, [&] { return stopping_ || !tasks_.empty(); });
            if (stopping_)
                return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        const actions::ActionContext context{task.deadline, *task.cancelled};
        if (context.expired())
            continue;
        Completed event{
            task.turn, task.index, {actions::ActionResult::Status::Failed, {}}};
        try {
            event.result = settings_.registry.execute(task.action, context);
        } catch (...) {
            // The failure is handled like an explicit Failed result below.
        }
        if (event.result.status == actions::ActionResult::Status::Failed &&
            !context.expired())
            logging::log(logging::Level::Error, "Runtime",
                         "Service handler failed.");
        if (!context.expired()) {
            try {
                reactor_.post(bus_, std::move(event));
            } catch (...) {
                // The reactor timer will finish this turn.
                logging::log(logging::Level::Error, "Runtime",
                             "Service result delivery failed.");
            }
        }
    }
}

void ActionPlanExecutor::receive(const Completed &event) {
    if (!pending_ || pending_->turn != event.turn ||
        event.index >= pending_->parts.size() || pending_->parts[event.index])
        return;
    if (Clock::now() >= pending_->deadline) {
        finish();
        return;
    }
    pending_->parts[event.index] = serviceReply(event.result);
    pending_->succeeded &=
        event.result.status == actions::ActionResult::Status::Success;
    if (--pending_->waiting == 0)
        finish();
}

void ActionPlanExecutor::finish() {
    const auto turn = pending_->turn;
    std::string reply;
    bool timed_out = false;
    for (const auto &part : pending_->parts) {
        if ((part && part->empty()) || (!part && timed_out))
            continue;
        if (!reply.empty())
            reply += ' ';
        if (part)
            reply += *part;
        else {
            reply += Timeout;
            timed_out = true;
        }
    }
    if (timed_out)
        logging::log(logging::Level::Warn, "Runtime",
                     "Service response timed out.");
    const bool succeeded = pending_->succeeded && !timed_out;
    cancel();
    reply_(turn, std::move(reply), succeeded);
}
} // namespace smart_home::runtime
