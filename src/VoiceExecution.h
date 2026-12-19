/** @file VoiceExecution.h
 * @brief Данные одного исполнения догадки, принадлежат потоку реактора.
 */
#pragma once

#include "nlu/NluTypes.h"

#include <chrono>

namespace smart_home::runtime {

/// Запись, успешно выполненная локально либо принятая к отправке.
struct PropertyWriteEvent {
    DeviceId id;
    std::string capability;
    std::optional<std::uint64_t> turn;
};

struct PropertyReport {
    DeviceId id;
    std::string capability;
    Value value;
    std::chrono::steady_clock::time_point received_at;
};

/// Принятые живые отчёты после обработки всей порции и подготовки снимка.
struct PropertyReportBatch {
    std::vector<PropertyReport> reports;
    std::size_t save_position = 0;
    bool succeeded = true;
};

/// Журнал живёт только до решения по ходу. В нём нет ссылок на драйверы.
struct VoiceExecution {
    struct Property {
        DeviceId id;
        std::string capability;
        Value before;
        Value expected;
        bool confirmed;
        bool conflict = false;
        std::optional<std::chrono::steady_clock::time_point> sent_at;
    };
    struct RoomName {
        std::string id, before, expected;
    };
    struct RoomCreation {
        std::string id, expected;
    };
    struct Assignment {
        DeviceId id;
        std::string before, expected;
    };
    using Change = std::variant<Property, RoomName, RoomCreation, Assignment>;

    std::uint64_t turn = 0;
    bool started = false;
    bool succeeded = true;
    bool irreversible = false;
    // Позиции собственных снимков среди ещё не доставленных ответов FIFO.
    // Два снимка могут иметь одну ревизию.
    std::vector<std::size_t> save_positions;
    std::optional<nlu::AmbiguityPolicy> previous_policy;
    std::vector<Change> changes;
    std::optional<std::chrono::steady_clock::time_point> decision_deadline;
};

} // namespace smart_home::runtime
