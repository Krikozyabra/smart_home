#include "VoiceOrchestrator.h"
#include "RussianReplyFormatter.h"
#include "logging/Logging.h"

namespace smart_home::runtime {
VoiceOrchestrator::VoiceOrchestrator(voice::VoicePipeline &pipeline,
                                     DeviceController &devices,
                                     events::EventBus &bus,
                                     cli::ICliOutputSink &output)
    : pipeline_(pipeline), devices_(devices), output_(output),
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
      })) {}

VoiceOrchestrator::~VoiceOrchestrator() { stop(); }

void VoiceOrchestrator::start() {
    pipeline_.updateHomeContext(devices_.homeContext());
    pipeline_.start();
}

void VoiceOrchestrator::stop() noexcept {
    pipeline_.stop();
    turn_.cancel();
    timeout_.cancel();
    error_.cancel();
    home_changed_.cancel();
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
    if (pipeline_.state() != voice::VoiceState::ProcessingTurn)
        return;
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
    std::string reply;
    pipeline_.setPendingClarification(std::nullopt);
    if (actions.size() == 1 &&
        std::holds_alternative<nlu::RejectAction>(actions.front())) {
        reply = std::get<nlu::RejectAction>(actions.front()).reason;
    } else {
        try {
            reply = devices_.executePlan(
                actions,
                [this](nlu::AmbiguityPolicy policy) {
                    pipeline_.setAmbiguityPolicy(policy);
                },
                output_);
        } catch (const std::exception &) {
            logging::log(logging::Level::Warn, "Runtime",
                         "Voice plan could not be completed.");
            reply = "Не удалось выполнить запрос.";
        }
    }
    // A synchronous HomeChangedEvent can stop voice while the plan is running.
    if (pipeline_.state() != voice::VoiceState::ProcessingTurn)
        return;
    auto spoken = formatRussianReply(reply);
    pipeline_.completeTurn(event.turn_id, spoken.empty() ? "Запрос отклонён."
                                                         : std::move(spoken));
}
} // namespace smart_home::runtime
