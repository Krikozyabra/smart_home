#include "VoiceOrchestrator.h"
#include "RussianReplyFormatter.h"
#include "logging/Logging.h"

namespace smart_home::runtime {
VoiceOrchestrator::VoiceOrchestrator(voice::VoicePipeline &pipeline,
                                     DeviceController &devices,
                                     events::EventBus &bus,
                                     cli::ICliOutputSink &output,
                                     events::Reactor &reactor,
                                     const ActionSettings &settings)
    : pipeline_(pipeline), devices_(devices), output_(output),
      executor_(settings, devices, reactor, bus, output,
                [this](std::uint64_t id, std::string reply) {
                    if (pipeline_.state() != voice::VoiceState::ProcessingTurn)
                        return;
                    auto spoken = formatRussianReply(reply);
                    if (spoken.empty() && !reply.empty())
                        spoken = "Запрос отклонён.";
                    pipeline_.completeTurn(id, std::move(spoken));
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
      })) {}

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
        executor_.execute(event, [this](nlu::AmbiguityPolicy policy) {
            pipeline_.setAmbiguityPolicy(policy);
        });
    } catch (const std::exception &) {
        executor_.cancel();
        logging::log(logging::Level::Warn, "Runtime",
                     "Voice plan could not be completed.");
        if (pipeline_.state() == voice::VoiceState::ProcessingTurn)
            pipeline_.completeTurn(event.turn_id,
                                   "Не удалось выполнить запрос.");
    }
}
} // namespace smart_home::runtime
