#include "VoiceOrchestrator.h"
#include "RussianReplyFormatter.h"
#include "logging/Logging.h"

#include <algorithm>

namespace smart_home::runtime {
namespace {
using Property = VoiceExecution::Property;
using Clock = std::chrono::steady_clock;

// Для одного сетевого свойства в журнале допускается одна ожидающая
// запись. Разбираем всю порцию до принятия решения, включая изменения
// вслед за совпавшим отчётом.
bool applyReports(VoiceExecution &execution, const PropertyReportBatch &batch) {
    bool matched = false;
    for (const auto &report : batch.reports) {
        for (auto &step : execution.changes) {
            auto *change = std::get_if<Property>(&step);
            if (!change || !change->sent_at || change->conflict ||
                change->id != report.id ||
                change->capability != report.capability ||
                report.received_at <= *change->sent_at)
                continue;
            if (change->expected == report.value) {
                matched |= !change->confirmed;
                change->confirmed = true;
            } else if (change->confirmed || change->before != report.value) {
                change->conflict = true;
                execution.succeeded = false;
            }
        }
    }
    return matched;
}
} // namespace

VoiceOrchestrator::VoiceOrchestrator(voice::VoicePipeline &pipeline,
                                     DeviceController &devices,
                                     events::EventBus &bus,
                                     cli::ICliOutputSink &output,
                                     events::Reactor &reactor,
                                     const ActionSettings &settings)
    : pipeline_(pipeline), devices_(devices), output_(output),
      executor_(settings, devices, reactor, bus, output,
                [this](std::uint64_t id, std::string reply, bool succeeded) {
                    if (pipeline_.state() != voice::VoiceState::ProcessingTurn)
                        return;
                    auto spoken = formatRussianReply(reply);
                    if (spoken.empty() && !reply.empty())
                        spoken = "Запрос отклонён.";
                    const bool check =
                        guess_ && guess_->turn == id && guess_->started;
                    if (check)
                        guess_->succeeded &= succeeded;
                    pipeline_.completeTurn(id, std::move(spoken), false, check);
                }),
      turn_(bus.subscribe<voice::VoiceTurnCompletedEvent>(
          [this](const auto &e) { onTurn(e); })),
      timeout_(bus.subscribe<voice::VoiceClarifyTimedOutEvent>(
          [this](const auto &e) {
              if (question_turn_ == e.turn_id) {
                  question_turn_.reset();
                  pipeline_.setPendingClarification(std::nullopt);
              }
          })),
      error_(bus.subscribe<voice::VoiceErrorEvent>(
          [this](const auto &e) { onError(e); })),
      home_changed_(bus.subscribe<HomeChangedEvent>([this](const auto &) {
          try {
              pipeline_.updateHomeContext(devices_.homeContext());
          } catch (const std::exception &error) {
              onError({"home context", error.what()});
          }
      })),
      cancel_(bus.subscribe<voice::VoiceCancelEvent>(
          [this](const auto &e) { onCancel(e); })),
      write_(bus.subscribe<PropertyWriteEvent>(
          [this](const auto &e) { onWrite(e); })),
      reports_(bus.subscribe<PropertyReportBatch>(
          [this](const auto &e) { onReports(e); })),
      saved_(bus.subscribe<persistence::SaveResult>(
          [this](const auto &e) { onSave(e.success); })) {}

VoiceOrchestrator::~VoiceOrchestrator() { stop(); }

void VoiceOrchestrator::start() {
    pipeline_.updateHomeContext(devices_.homeContext());
    pipeline_.start();
}

void VoiceOrchestrator::stop() noexcept {
    executor_.cancel();
    pipeline_.stop();
    executor_.stop();
    turn_.cancel();
    timeout_.cancel();
    error_.cancel();
    home_changed_.cancel();
    cancel_.cancel();
    write_.cancel();
    reports_.cancel();
    saved_.cancel();
    guess_.reset();
    late_undo_.reset();
    question_turn_.reset();
}

void VoiceOrchestrator::onError(const voice::VoiceErrorEvent &event) {
    logging::log(logging::Level::Error, "Runtime",
                 "Voice stopped; console remains available.",
                 {-1, event.stage});
    output_.writeError("Voice error (" + event.stage + "): " + event.message +
                       ". Continuing in console mode.");
    stop();
}

void VoiceOrchestrator::onTurn(const voice::VoiceTurnCompletedEvent &event) {
    if (pipeline_.state() != voice::VoiceState::ProcessingTurn ||
        event.turn_id <= last_turn_ ||
        std::chrono::steady_clock::now() >= event.response_deadline)
        return;
    last_turn_ = event.turn_id;
    executor_.cancel();
    guess_.reset();
    late_undo_.reset();
    question_turn_.reset();
    const auto &actions = event.nlu_result.actions;
    if (actions.size() == 1) {
        if (const auto *ask =
                std::get_if<nlu::ClarifyAction>(&actions.front())) {
            auto question = formatRussianReply(ask->question);
            if (question.empty())
                question = "Уточните запрос.";
            pipeline_.setPendingClarification(ask->pending);
            question_turn_ = event.turn_id;
            pipeline_.completeTurn(event.turn_id, std::move(question), true);
            return;
        }
    }
    pipeline_.setPendingClarification(std::nullopt);
    if (actions.size() == 1 &&
        std::holds_alternative<nlu::RejectAction>(actions.front())) {
        auto reason = formatRussianReply(
            std::get<nlu::RejectAction>(actions.front()).reason);
        pipeline_.completeTurn(event.turn_id, reason.empty()
                                                  ? "Запрос отклонён."
                                                  : std::move(reason));
        return;
    }
    try {
        if (event.nlu_result.guess) {
            guess_.emplace();
            guess_->turn = event.turn_id;
            guess_->succeeded = !event.truncated_by_max_duration;
        }
        executor_.execute(
            event,
            [this](nlu::AmbiguityPolicy policy) {
                pipeline_.setAmbiguityPolicy(policy);
            },
            guess_ ? &*guess_ : nullptr);
    } catch (const std::exception &) {
        executor_.cancel();
        logging::log(logging::Level::Warn, "Runtime",
                     "Voice plan could not be completed.");
        if (guess_)
            guess_->succeeded = false;
        if (pipeline_.state() == voice::VoiceState::ProcessingTurn)
            pipeline_.completeTurn(event.turn_id,
                                   "Не удалось выполнить запрос.", false,
                                   guess_ && guess_->started);
    }
}

void VoiceOrchestrator::onWrite(const PropertyWriteEvent &event) {
    for (auto *execution : {&guess_, &late_undo_}) {
        if (!*execution || (*execution)->turn == event.turn)
            continue;
        for (auto &step : (*execution)->changes) {
            auto *change = std::get_if<Property>(&step);
            if (change && change->id == event.id &&
                change->capability == event.capability) {
                change->conflict = true;
                (*execution)->succeeded = false;
            }
        }
    }
    decide();
}

void VoiceOrchestrator::onReports(const PropertyReportBatch &batch) {
    if (guess_) {
        if (applyReports(*guess_, batch)) {
            guess_->succeeded &= batch.succeeded;
            if (batch.save_position)
                guess_->save_positions.push_back(batch.save_position);
        }
        decide();
    }
    if (late_undo_) {
        applyReports(*late_undo_, batch);
        retryUndo();
    }
}

void VoiceOrchestrator::onSave(bool succeeded) {
    if (guess_ && !guess_->save_positions.empty()) {
        auto &positions = guess_->save_positions;
        for (auto &index : positions)
            if (--index == 0)
                guess_->succeeded &= succeeded;
        positions.erase(std::remove(positions.begin(), positions.end(), 0),
                        positions.end());
        decide();
    }
    retryUndo();
}

void VoiceOrchestrator::retryUndo() {
    if (!late_undo_)
        return;
    if (Clock::now() >= *late_undo_->decision_deadline) {
        late_undo_.reset();
        return;
    }

    VoiceExecution ready;
    auto &steps = late_undo_->changes;
    for (const auto &step : steps) {
        const auto &change = std::get<Property>(step);
        if (!change.conflict && change.confirmed)
            ready.changes.push_back(step);
    }
    if (ready.changes.empty())
        return;
    try {
        // Телеметрия могла занять последний слот. Повторяем только при
        // отказе до начала исполнения и только на следующем SaveResult.
        const auto result = devices_.undoVoiceBatch(ready, output_);
        if (result.busy)
            return;
        pipeline_.speak(formatRussianReply(result.text));
    } catch (const std::exception &) {
        logging::log(logging::Level::Error, "Runtime",
                     "Late voice undo failed.");
        pipeline_.speak("Не удалось отменить все изменения.");
    }
    if (!late_undo_)
        return;
    steps.erase(std::remove_if(steps.begin(), steps.end(),
                               [](const auto &step) {
                                   const auto &change =
                                       std::get<Property>(step);
                                   return change.conflict || change.confirmed;
                               }),
                steps.end());
    if (steps.empty())
        late_undo_.reset();
}

void VoiceOrchestrator::decide() {
    if (!guess_ || !guess_->decision_deadline)
        return;
    if (std::chrono::steady_clock::now() >= *guess_->decision_deadline) {
        guess_.reset();
        return;
    }
    if (guess_->succeeded) {
        if (!guess_->save_positions.empty())
            return;
        for (const auto &step : guess_->changes)
            if (const auto *change =
                    std::get_if<VoiceExecution::Property>(&step);
                change && !change->confirmed)
                return;
    }
    pipeline_.resolveGuess(guess_->turn, guess_->succeeded);
    guess_.reset();
}

void VoiceOrchestrator::onCancel(const voice::VoiceCancelEvent &event) {
    if (!guess_ || guess_->turn != event.turn_id || guess_->decision_deadline)
        return;
    if (event.outcome == voice::CancelOutcome::Elapsed) {
        guess_->decision_deadline = event.decision_deadline;
        decide();
        return;
    }
    auto execution = std::move(*guess_);
    guess_.reset();
    executor_.cancel();
    if (event.outcome != voice::CancelOutcome::Cancelled)
        return;
    if (execution.previous_policy)
        pipeline_.setAmbiguityPolicy(*execution.previous_policy);
    VoiceExecution pending;
    pending.turn = execution.turn;
    for (const auto &step : execution.changes) {
        const auto *change = std::get_if<Property>(&step);
        if (change && change->sent_at && !change->confirmed &&
            !change->conflict && change->before != change->expected)
            pending.changes.push_back(step);
    }
    if (!pending.changes.empty()) {
        pending.decision_deadline = Clock::now() + std::chrono::seconds(5);
        late_undo_ = std::move(pending);
    }
    try {
        auto result = devices_.undoVoiceBatch(execution, output_);
        if (late_undo_)
            result.text +=
                " Ещё пять секунд жду подтверждения устройства для отмены.";
        pipeline_.speak(formatRussianReply(result.text));
    } catch (const std::exception &) {
        logging::log(logging::Level::Error, "Runtime", "Voice undo failed.");
        pipeline_.speak("Не удалось отменить все изменения.");
    }
}
} // namespace smart_home::runtime
