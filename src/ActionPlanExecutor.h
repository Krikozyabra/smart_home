/** @file ActionPlanExecutor.h
 * @brief Исполнение смешанного плана и сбор результатов на потоке реактора.
 */
#pragma once

#include "ActionSettings.h"
#include "DeviceController.h"
#include "events/Reactor.h"
#include "voice/VoiceTypes.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace smart_home::runtime {
/// Владеет одним рабочим потоком. Все публичные вызовы идут через реактор.
class ActionPlanExecutor {
  public:
    using Reply = std::function<void(std::uint64_t, std::string, bool)>;
    /** @brief Подписывается на результаты и запускает ожидание заданий.
     * @pre Все зависимости живут дольше исполнителя. Сервисы зарегистрированы
     * до создания исполнителя и не меняются до остановки.
     */
    ActionPlanExecutor(const ActionSettings &settings,
                       DeviceController &devices, events::Reactor &reactor,
                       events::EventBus &bus, cli::ICliOutputSink &output,
                       Reply reply);
    ~ActionPlanExecutor();
    /// Исполняет план на потоке реактора. Заимствует аргументы до возврата.
    void execute(const voice::VoiceTurnCompletedEvent &event,
                 const std::function<void(nlu::AmbiguityPolicy)> &set_policy,
                 VoiceExecution *guess = nullptr);
    /// Отзывает текущий ход и отменяет оставшиеся задания без ожидания.
    void cancel() noexcept;
    /// Отменяет ход, снимает подписку и дожидается выхода из обработчика.
    void stop() noexcept;

  private:
    using Clock = std::chrono::steady_clock;
    struct Task {
        std::uint64_t turn;
        std::size_t index;
        actions::ServiceAction action;
        Clock::time_point deadline;
        std::shared_ptr<std::atomic_bool> cancelled;
    };
    struct Completed {
        std::uint64_t turn;
        std::size_t index;
        actions::ActionResult result;
    };
    struct Pending {
        Pending(std::uint64_t id, Clock::time_point limit, std::size_t steps)
            : turn(id), deadline(limit),
              cancelled(std::make_shared<std::atomic_bool>(false)),
              parts(steps + 1, std::string{}) {}

        std::uint64_t turn;
        Clock::time_point deadline;
        std::shared_ptr<std::atomic_bool> cancelled;
        // Последний элемент хранит сообщение о сохранении.
        // nullopt означает ожидание результата. Пустая строка означает тишину.
        std::vector<std::optional<std::string>> parts;
        std::size_t waiting = 0;
        bool succeeded = true;
        events::TimerHandle timer;
    };

    std::vector<nlu::NluAction>
    expand(const std::vector<nlu::NluAction> &plan) const;
    void submit(std::size_t index, const actions::ServiceAction &action);
    void receive(const Completed &event);
    void finish();
    void run() noexcept;

    const ActionSettings &settings_;
    DeviceController &devices_;
    events::Reactor &reactor_;
    events::EventBus &bus_;
    cli::ICliOutputSink &output_;
    Reply reply_;
    events::Subscription results_;
    std::optional<Pending> pending_;

    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<Task> tasks_;
    bool stopping_ = false;
    std::thread worker_;
};
} // namespace smart_home::runtime
