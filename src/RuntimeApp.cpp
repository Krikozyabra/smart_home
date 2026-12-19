#include "RuntimeApp.h"
#include "ConsoleInput.h"
#include "DeviceController.h"
#include "RuntimeConfig.h"
#include "ZigbeeRuntime.h"
#include "cli/ActionCommand.h"
#include "cli/CliProcessor.h"
#include "cli/DeviceCommand.h"
#include "cli/GroupCommand.h"
#include "cli/ShowCommand.h"
#include "cli/StreamCliSink.h"
#include "events/Reactor.h"
#include "logging/Logging.h"
#include "mqtt/MosquittoClient.h"
#include "platform/EventPipe.h"
#include "platform/SignalHandler.h"
#ifdef SMART_HOME_HAS_VOICE
#include "VoiceOrchestrator.h"
#include "VoiceRuntimeStack.h"
#endif

#include <iostream>
#include <unistd.h>

namespace smart_home::runtime {
namespace {
struct ConsoleCommandEvent {
    std::string line;
};
struct StopRequestedEvent {};
using events::IoEvent;

class RuntimeApp {
  public:
    explicit RuntimeApp(const RuntimeConfig &config)
        : signals_(signal_pipe_), reactor_([this](auto error) {
              reactor_error_ = std::move(error);
              reactor_.stop();
          }),
          store_(config.persistence),
          zigbee_(mqtt_, config.zigbee, store_.inventory().getAll()),
          devices_(store_, bus_, &zigbee_.adapter(), config.zigbee.has_value()),
          console_(STDIN_FILENO), output_(std::cout, std::cerr) {
        registerCommands();
        stop_ = bus_.subscribe<StopRequestedEvent>([this](const auto &) {
            exiting_ = true;
            reactor_.stop();
        });
        command_ = bus_.subscribe<ConsoleCommandEvent>(
            [this](const auto &event) { processCommand(event.line); });
        save_ =
            bus_.subscribe<persistence::SaveResult>([this](const auto &result) {
                store_.acknowledge(result, output_);
            });
        registerInputs();
        reactor_.post([this] {
            if (!exiting_ && !signals_.isStopRequested())
                processCommand("scan");
        });
#ifdef SMART_HOME_HAS_VOICE
        if (config.voice) {
            stack_.emplace(*config.voice, reactor_, bus_);
            voice_.emplace(stack_->pipeline(), devices_, bus_, output_,
                           reactor_, config.voice->actions);
            voice_->start();
        }
#endif
        if (config.zigbee) {
            zigbee_.start();
            zigbee_timer_ =
                reactor_.addTimer(std::chrono::milliseconds(25), true, [this] {
                    if (!exiting_ && !signals_.isStopRequested()) {
                        zigbee_.tick(devices_, output_);
                        std::cout.flush();
                    }
                });
        }
    }

    int run() {
        store_.preserveWorkspace();
        std::cout << "Runtime ready. Type help.\n" << std::flush;
        reactor_.run();
        checkReactor();
        exiting_ = true;
        reactor_.removeHandler(STDIN_FILENO);
        command_.cancel();
        bool pool_saved = true;
#ifdef SMART_HOME_HAS_VOICE
        // Stop queued turns and join the voice and service workers.
        voice_.reset();
        if (stack_) {
            try {
                stack_->flushCommandPool();
            } catch (const std::exception &) {
                pool_saved = false;
                logging::log(logging::Level::Error, "Runtime",
                             "Final command pool save failed.");
                output_.writeError("Unable to save learned voice commands.");
            }
        }
        stack_.reset();
#endif
        zigbee_timer_.cancel();
        zigbee_.stop(output_);
        reactor_.removeHandler(signals_.eventFd());
        stop_.cancel();
        std::cout << "Stopping; final save pending.\n" << std::flush;
        bool final_queued = false;
        for (;;) {
            collect();
            auto slot = store_.worker().reserve();
            if (slot) {
                final_queued = devices_.prepareSave(slot, output_);
                break;
            }
            reactor_.step();
            checkReactor();
        }
        store_.worker().stop();
        collect();
        return store_.close(final_queued, output_) && pool_saved ? 0 : 1;
    }

  private:
    void registerCommands() {
        using cli::ActionCommand;
        commands_.registerCommand(std::make_unique<ActionCommand>(
            "help", 0, [](const auto &, auto &out) {
                out.writeLine("help | list | show <id> | scan | save | exit");
                out.writeLine("device <id> <operation> [arguments]");
                out.writeLine("group <room> <type> <operation> [arguments]");
                out.writeLine("Types: light, temperature_sensor. Use a room ID "
                              "from list.");
                out.writeLine("Operations: on_off.get/set (true|false), "
                              "brightness.get/set (0..100), "
                              "color.get/set (R G B, 0..255), temperature.get, "
                              "humidity.get, presence.get, "
                              "contact.get, battery.get, power.get");
            }));
        commands_.registerCommand(std::make_unique<ActionCommand>(
            "list", 0,
            [this](const auto &, auto &out) { devices_.list(out); }));
        commands_.registerCommand(std::make_unique<cli::ShowCommand>(
            [this](DeviceId id, auto &out) { devices_.show(id, out); }));
        commands_.registerCommand(std::make_unique<ActionCommand>(
            "scan", 0,
            [this](const auto &, auto &out) { devices_.scan(out); }));
        commands_.registerCommand(std::make_unique<ActionCommand>(
            "save", 0,
            [this](const auto &, auto &out) { devices_.save(out); }));
        commands_.registerCommand(std::make_unique<ActionCommand>(
            "exit", 0, [this](const auto &, auto &) {
                bus_.publish(StopRequestedEvent{});
            }));
        commands_.registerCommand(std::make_unique<cli::DeviceCommand>(
            [this](DeviceId id, const auto &op, auto &out) {
                devices_.device(id, op, out);
            }));
        commands_.registerCommand(std::make_unique<cli::GroupCommand>(
            [this](auto room, auto category, const auto &op, auto &out) {
                devices_.group(room, category, op, out);
            }));
    }

    void processCommand(std::string_view line) {
        bool rejected;
        try {
            const auto status = commands_.processLine(line, output_);
            rejected = status == cli::CliStatus::ValidationError ||
                       status == cli::CliStatus::CommandNotFound;
        } catch (const std::exception &error) {
            output_.writeError("Error: " + std::string(error.what()));
            rejected = true;
        }
        if (rejected)
            logging::log(logging::Level::Warn, "Runtime",
                         "Console command rejected.");
        std::cout.flush();
    }

    void registerInputs() {
        reactor_.addHandler(
            signals_.eventFd(), IoEvent::Read, [this](int, IoEvent ready) {
                if ((ready & (IoEvent::Error | IoEvent::HangUp)) !=
                    IoEvent::None)
                    throw std::runtime_error("Signal event pipe unavailable.");
                signals_.drain();
                bus_.publish(StopRequestedEvent{});
            });
        reactor_.addHandler(
            store_.worker().eventFd(), IoEvent::Read,
            [this](int, IoEvent ready) {
                if ((ready & (IoEvent::Error | IoEvent::HangUp)) !=
                    IoEvent::None)
                    throw std::runtime_error("Save event pipe unavailable.");
                collect();
            });
        reactor_.addHandler(
            STDIN_FILENO, IoEvent::Read, [this](int, IoEvent ready) {
                if ((ready & (IoEvent::Read | IoEvent::HangUp)) ==
                    IoEvent::None)
                    throw std::runtime_error("stdin unavailable.");
                queueInput();
            });
    }

    void queueInput() {
        if (!input_queued_) {
            reactor_.post([this] { readConsole(); });
            input_queued_ = true;
        }
    }

    void readConsole() {
        input_queued_ = false;
        if (exiting_ || signals_.isStopRequested())
            return;
        auto input = console_.next();
        if (signals_.isStopRequested())
            return;
        using Status = ConsoleInput::Status;
        if (input.status == Status::Line ||
            (input.status == Status::End && !input.line.empty()))
            bus_.publish(ConsoleCommandEvent{std::move(input.line)});
        if (input.status == Status::TooLong)
            output_.writeError("Error: input line too long.");
        if (input.status == Status::End && !exiting_)
            bus_.publish(StopRequestedEvent{});
        if (!exiting_ && console_.hasBufferedInput())
            queueInput();
    }

    void collect() {
        for (const auto &result : store_.worker().collectResults())
            bus_.publish(result);
        std::cout.flush();
    }

    void checkReactor() const {
        if (reactor_error_)
            std::rethrow_exception(reactor_error_);
    }

    platform::EventPipe signal_pipe_;
    platform::SignalHandler signals_;
    events::EventBus bus_;
    std::exception_ptr reactor_error_;
    events::Reactor reactor_;
    RuntimeStore store_;
    mqtt::MosquittoClient mqtt_;
    ZigbeeRuntime zigbee_;
    DeviceController devices_;
    events::TimerHandle zigbee_timer_;
    ConsoleInput console_;
    cli::StreamCliSink output_;
    cli::CliProcessor commands_;
    events::Subscription stop_, command_, save_;
    bool exiting_ = false;
    bool input_queued_ = false;
#ifdef SMART_HOME_HAS_VOICE
    std::optional<VoiceRuntimeStack> stack_;
    std::optional<VoiceOrchestrator> voice_;
#endif
};
} // namespace

int runRuntime(const RuntimeConfig &config) { return RuntimeApp(config).run(); }
} // namespace smart_home::runtime
