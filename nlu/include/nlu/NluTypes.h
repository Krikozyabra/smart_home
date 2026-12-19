/** @file NluTypes.h
 *  @brief Снимок дома и типизированные результаты интерпретации.
 */
#pragma once

#include "actions/ActionTypes.h"
#include "common/DeviceId.h"
#include "devices/types/Value.h"
#include "nlu/NluConfig.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace smart_home::nlu {

/// @brief Семантическая запись комнаты со стабильным идентификатором.
struct RoomSnapshot {
    std::string id;   ///< Непустой идентификатор комнаты в UTF-8 без NUL.
    std::string name; ///< Отображаемое имя в UTF-8 без NUL.
};

/// @brief Семантическая запись устройства и копия его текущих свойств.
struct DeviceSnapshot {
    DeviceId id = 0;     ///< Локальный идентификатор устройства.
    std::string name;    ///< Отображаемое имя в UTF-8 без NUL.
    std::string room_id; ///< Пусто, если помещение не назначено.
    std::vector<std::string> ability_ids; ///< Идентификаторы CapabilityCatalog.
    std::unordered_map<std::string, Value> properties; ///< Ключи PropertyTag.
};

/** @brief Независимый снимок топологии и состояния дома.
 *  @details Вызывающий публикует согласованный снимок с уникальными ID и
 *  увеличивает топологическую ревизию при каждом изменении комнат, устройств,
 *  имён, привязок или возможностей. Значения свойств меняют ревизию состояния.
 */
struct HomeContextSnapshot {
    std::uint64_t topology_revision = 0; ///< Монотонная ревизия топологии.
    std::uint64_t state_revision = 0;    ///< Монотонная ревизия свойств.
    std::vector<RoomSnapshot> rooms;
    std::vector<DeviceSnapshot> devices;
};

/** @brief Данные незавершённого уточнения, принадлежащие вызывающему коду.
 *  @details Кандидаты сохраняют порядок вопроса. При следующем вызове они
 *  проверяются по актуальному снимку перед формированием плана.
 */
struct PendingClarification {
    /// @brief Какой параметр ожидается от пользователя.
    enum class Kind { TargetDevice, TargetRoom, OperationValue };
    /// @brief Действие, для которого запрашивается параметр.
    enum class Purpose {
        Operation,
        ReadStatus,
        AssignDeviceRoom,
        AddDeviceRequest,
        AddOrUpdateRoom
    };

    std::uint64_t clarification_id = 0; ///< Номер вопроса данного экземпляра.
    Kind kind = Kind::TargetDevice;
    std::string ability_id;
    std::string operation_id;
    std::vector<Value> arguments; ///< Пусто при уточнении значения операции.
    std::vector<DeviceId> candidate_device_ids;
    std::vector<std::string> candidate_room_ids;
    Purpose purpose = Purpose::Operation;
    std::optional<DeviceId> device_id; ///< Уже выбранное устройство.
    std::string room_id;               ///< Уже выбранная комната или весь дом.
    std::optional<std::string>
        name; ///< Имя для создания комнаты или устройства.
    std::optional<int>
        brightness_delta; ///< Относительное изменение яркости в п.п.
    bool group = false;   ///< Группа уже выбрана, требуется другой параметр.
};

/// @brief Операция CapabilityCatalog для одного устройства.
struct DeviceOperationAction {
    DeviceId device_id = 0;
    std::string operation_id;
    std::vector<Value> arguments;
};

/// @brief Операция над всеми устройствами с возможностью в указанной области.
struct GroupOperationAction {
    std::string room_id; ///< Пустой идентификатор обозначает весь дом.
    std::string ability_id;
    std::string operation_id;
    std::vector<Value> arguments;
};

/// @brief Чтение состояния устройства, комнаты или всего дома.
struct ReadStatusAction {
    std::optional<DeviceId> device_id;
    std::string room_id;    ///< Пустое значение не ограничивает область.
    std::string ability_id; ///< Пустое значение запрашивает все возможности.
};

/// @brief Служебная операция приложения.
struct SystemAction {
    /// @brief Сканирование устройств или сохранение текущего состояния.
    enum class Kind { Scan, Save } kind = Kind::Scan;
};

/// @brief Запрос приложению изменить политику неоднозначности.
struct SetAmbiguityPolicyAction {
    AmbiguityPolicy policy = AmbiguityPolicy::Clarify;
};

/// @brief Создание комнаты или обновление её имени по указанному ID.
struct AddOrUpdateRoomAction {
    std::string room_id;
    std::string name;
};

/// @brief Назначение существующей комнаты существующему устройству.
struct AssignDeviceRoomAction {
    DeviceId device_id = 0;
    std::string room_id;
};

/// @brief Запрос обнаружения устройства с необязательными пожеланиями.
struct AddDeviceRequestAction {
    std::optional<std::string> preferred_room_id;
    std::optional<std::string> preferred_name;
};

/// @brief Вопрос на русском языке и данные для разбора следующего ответа.
struct ClarifyAction {
    std::string question;
    PendingClarification pending;
};

/// @brief Отказ от выполнения с причиной на русском языке.
struct RejectAction {
    std::string reason;
};

/// @brief Вызов сервиса с идентификатором из каталога и именованными
/// параметрами.
using ServiceAction = actions::ServiceAction;

/// @brief Проверенное действие либо единственный вопрос или отказ по запросу.
using NluAction =
    std::variant<DeviceOperationAction, GroupOperationAction, ReadStatusAction,
                 SystemAction, SetAmbiguityPolicyAction, AddOrUpdateRoomAction,
                 AssignDeviceRoomAction, AddDeviceRequestAction, ClarifyAction,
                 RejectAction, ServiceAction>;

/// @brief Путь, сформировавший результат интерпретации.
enum class NluStage {
    None,          ///< Отказ до инференса.
    Clarification, ///< Детерминированный ответ на уточнение.
    FastRouter,    ///< Быстрая ступень ONNX.
    LlamaFallback  ///< Резервная ступень llama.cpp.
};

/// @brief Догадка, ожидающая итогового решения приложения.
struct SynonymGuess {
    std::uint64_t id; ///< Номер догадки данного движка.
    float confidence; ///< Вероятность варианта среди кандидатов и отказа.
};

/// @brief Результат с собственными копиями данных.
struct NluResult {
    std::vector<NluAction> actions; ///< План в порядке выполнения.
    NluStage used_stage = NluStage::None;
    std::uint64_t latency_ms = 0; ///< Время обработки по монотонным часам, мс.
    std::optional<SynonymGuess> guess{}; ///< Только для исполнимой догадки LLM.
};

} // namespace smart_home::nlu
