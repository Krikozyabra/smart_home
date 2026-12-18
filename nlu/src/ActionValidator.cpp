#include "ActionValidator.h"

#include "RussianTextNorm.h"
#include "drivers/CapabilityCatalog.h"
#include "logging/Logging.h"
#include "nlu/ActionPlan.h"

#include <algorithm>
#include <set>
#include <type_traits>
#include <utility>

namespace smart_home::nlu::detail {
namespace {

using Purpose = PendingClarification::Purpose;
using Kind = PendingClarification::Kind;

bool validArguments(std::string_view ability_id,
                    const OperationDescriptor &operation,
                    const std::vector<Value> &arguments) {
    if (operation.getType() == OperationType::Read)
        return arguments.empty();
    const auto *entry = CapabilityCatalog::find(ability_id);
    return arguments.size() == 1 && entry && entry->accepts(arguments.front());
}

bool validScopedRoom(const HomeContextSnapshot &context,
                     std::string_view room) {
    return room.empty() || findRoom(context, room);
}

const char *invalidReason(const DeviceOperationAction &action,
                          const HomeContextSnapshot &context) {
    const auto *device = findDevice(context, action.device_id);
    if (!device)
        return "Устройство недоступно.";
    for (const auto &ability : device->ability_ids) {
        if (const auto *operation = findOperation(ability, action.operation_id))
            return validArguments(ability, *operation, action.arguments)
                       ? nullptr
                       : "Значение недопустимо для этой операции.";
    }
    return "Устройство не поддерживает эту операцию.";
}

const char *invalidReason(const GroupOperationAction &action,
                          const HomeContextSnapshot &context) {
    if (!validScopedRoom(context, action.room_id))
        return "Комната недоступна.";
    const auto *operation =
        findOperation(action.ability_id, action.operation_id);
    if (!operation ||
        !validArguments(action.ability_id, *operation, action.arguments))
        return "Операция или значение недопустимы для этой возможности.";
    if (std::none_of(context.devices.begin(), context.devices.end(),
                     [&](const auto &device) {
                         return eligible(device, action.room_id,
                                         action.ability_id);
                     }))
        return "В этой области нет подходящих устройств.";
    return nullptr;
}

const char *invalidReason(const ReadStatusAction &action,
                          const HomeContextSnapshot &context) {
    if (!validScopedRoom(context, action.room_id))
        return "Комната недоступна.";
    if (!action.ability_id.empty() &&
        !CapabilityCatalog::find(action.ability_id))
        return "Это свойство недоступно для чтения.";
    const auto matches = [&](const auto &device) {
        return eligible(device, action.room_id, action.ability_id);
    };
    if (action.device_id) {
        if (const auto *device = findDevice(context, *action.device_id);
            device && matches(*device))
            return nullptr;
    } else if (std::any_of(context.devices.begin(), context.devices.end(),
                           matches)) {
        return nullptr;
    }
    return "Нет подходящих устройств для чтения.";
}

const char *invalidReason(const SystemAction &action,
                          const HomeContextSnapshot &) {
    return action.kind == SystemAction::Kind::Scan ||
                   action.kind == SystemAction::Kind::Save
               ? nullptr
               : "Неизвестная служебная операция.";
}

const char *invalidReason(const SetAmbiguityPolicyAction &action,
                          const HomeContextSnapshot &) {
    return validPolicy(action.policy) ? nullptr
                                      : "Неизвестная политика уточнения.";
}

const char *invalidReason(const AddOrUpdateRoomAction &action,
                          const HomeContextSnapshot &) {
    return validName(action.room_id) && validName(action.name)
               ? nullptr
               : "Укажите непустое имя и идентификатор комнаты.";
}

const char *invalidReason(const AssignDeviceRoomAction &action,
                          const HomeContextSnapshot &context) {
    return findDevice(context, action.device_id) &&
                   findRoom(context, action.room_id)
               ? nullptr
               : "Устройство или комната недоступны.";
}

const char *invalidReason(const AddDeviceRequestAction &action,
                          const HomeContextSnapshot &context) {
    if (action.preferred_room_id &&
        !findRoom(context, *action.preferred_room_id))
        return "Указанная комната недоступна.";
    return !action.preferred_name || validName(*action.preferred_name)
               ? nullptr
               : "Укажите непустое имя устройства.";
}

const char *invalidReason(const ClarifyAction &action,
                          const HomeContextSnapshot &context) {
    return validName(action.question) && validPending(action.pending, context)
               ? nullptr
               : "Не осталось подходящих вариантов для уточнения.";
}

const char *invalidReason(const RejectAction &action,
                          const HomeContextSnapshot &) {
    return validName(action.reason) ? nullptr : "Запрос не удалось разобрать.";
}

const char *planError(const ActionList &plan,
                      const HomeContextSnapshot &context,
                      const actions::ActionCatalog &services,
                      bool executable_only) {
    if (plan.empty())
        return "Не удалось определить действие.";
    for (const auto &action : plan) {
        if ((executable_only || plan.size() > 1) && isDialogueAction(action))
            return "Не удалось разобрать все действия запроса.";
        const auto *reason = std::visit(
            [&](const auto &item) -> const char * {
                if constexpr (std::is_same_v<std::decay_t<decltype(item)>,
                                             ServiceAction>)
                    return services.accepts(item)
                               ? nullptr
                               : "Сервис или его параметры недоступны.";
                else
                    return invalidReason(item, context);
            },
            action);
        if (reason)
            return reason;
    }
    return nullptr;
}

} // namespace

bool validPolicy(AmbiguityPolicy policy) noexcept {
    switch (policy) {
    case AmbiguityPolicy::Clarify:
    case AmbiguityPolicy::ApplyToGroup:
    case AmbiguityPolicy::Reject:
        return true;
    }
    return false;
}

const RoomSnapshot *findRoom(const HomeContextSnapshot &context,
                             std::string_view id) {
    if (!validName(id))
        return nullptr;
    const auto found =
        std::find_if(context.rooms.begin(), context.rooms.end(),
                     [id](const auto &room) { return room.id == id; });
    return found == context.rooms.end() ? nullptr : &*found;
}

const DeviceSnapshot *findDevice(const HomeContextSnapshot &context,
                                 DeviceId id) {
    if (id < 0)
        return nullptr;
    const auto found =
        std::find_if(context.devices.begin(), context.devices.end(),
                     [id](const auto &device) { return device.id == id; });
    return found == context.devices.end() ? nullptr : &*found;
}

bool hasAbility(const DeviceSnapshot &device, std::string_view ability) {
    return std::find(device.ability_ids.begin(), device.ability_ids.end(),
                     ability) != device.ability_ids.end();
}

bool eligible(const DeviceSnapshot &device, std::string_view room,
              std::string_view ability) {
    return device.id >= 0 && (room.empty() || device.room_id == room) &&
           (ability.empty() || hasAbility(device, ability));
}

std::vector<DeviceId> eligibleDevices(const HomeContextSnapshot &context,
                                      std::string_view room,
                                      std::string_view ability) {
    std::vector<DeviceId> result;
    for (const auto &device : context.devices)
        if (eligible(device, room, ability))
            result.push_back(device.id);
    return result;
}

const OperationDescriptor *findOperation(std::string_view ability_id,
                                         std::string_view operation_id) {
    const auto *entry = CapabilityCatalog::find(ability_id);
    if (!entry)
        return nullptr;
    const auto &operations = entry->descriptor.getOperations();
    const auto found = std::find_if(
        operations.begin(), operations.end(),
        [operation_id](const auto &op) { return op.getId() == operation_id; });
    return found == operations.end() ? nullptr : &*found;
}

bool validPending(const PendingClarification &pending,
                  const HomeContextSnapshot &context) {
    if (!pending.ability_id.empty() &&
        !CapabilityCatalog::find(pending.ability_id))
        return false;
    if (pending.name && !validName(*pending.name))
        return false;
    if (pending.purpose == Purpose::Operation) {
        const auto *operation =
            findOperation(pending.ability_id, pending.operation_id);
        if (!operation || (!pending.arguments.empty() &&
                           !validArguments(pending.ability_id, *operation,
                                           pending.arguments)))
            return false;
        if (pending.brightness_delta &&
            (pending.operation_id != "brightness.set" ||
             !pending.arguments.empty() || *pending.brightness_delta < -100 ||
             *pending.brightness_delta > 100))
            return false;
        if (pending.kind == Kind::OperationValue &&
            (operation->getType() != OperationType::Write ||
             pending.brightness_delta || !pending.arguments.empty()))
            return false;
    } else if (pending.brightness_delta || !pending.operation_id.empty() ||
               !pending.arguments.empty()) {
        return false;
    }

    if (pending.purpose == Purpose::AddOrUpdateRoom) {
        if (!pending.room_id.empty() && !validName(pending.room_id))
            return false;
    } else if (!validScopedRoom(context, pending.room_id)) {
        return false;
    }
    if (pending.purpose == Purpose::AssignDeviceRoom && context.rooms.empty())
        return false;

    if (pending.kind == Kind::OperationValue &&
        pending.purpose == Purpose::Operation && !pending.device_id &&
        pending.candidate_device_ids.empty())
        return false;
    if (pending.device_id) {
        const auto *device = findDevice(context, *pending.device_id);
        if (!device || !eligible(*device,
                                 pending.purpose == Purpose::AssignDeviceRoom
                                     ? std::string_view{}
                                     : pending.room_id,
                                 pending.ability_id))
            return false;
    }
    std::set<DeviceId> devices;
    for (const auto id : pending.candidate_device_ids) {
        const auto *device = findDevice(context, id);
        if (!device || !devices.insert(id).second ||
            !eligible(*device,
                      pending.purpose == Purpose::AssignDeviceRoom
                          ? std::string_view{}
                          : pending.room_id,
                      pending.ability_id))
            return false;
    }
    std::set<std::string_view> rooms;
    for (const auto &id : pending.candidate_room_ids)
        if (!findRoom(context, id) || !rooms.insert(id).second)
            return false;

    switch (pending.kind) {
    case Kind::TargetDevice:
        return !pending.candidate_device_ids.empty() && !pending.device_id &&
               (pending.purpose == Purpose::Operation ||
                pending.purpose == Purpose::ReadStatus ||
                pending.purpose == Purpose::AssignDeviceRoom);
    case Kind::TargetRoom:
        return !pending.candidate_room_ids.empty() &&
               (pending.purpose == Purpose::Operation ||
                pending.purpose == Purpose::ReadStatus ||
                pending.purpose == Purpose::AssignDeviceRoom ||
                pending.purpose == Purpose::AddDeviceRequest ||
                pending.purpose == Purpose::AddOrUpdateRoom);
    case Kind::OperationValue:
        return pending.purpose == Purpose::Operation ||
               pending.purpose == Purpose::AddOrUpdateRoom ||
               pending.purpose == Purpose::AddDeviceRequest;
    }
    return false;
}

ActionList reject(std::string reason) {
    return {RejectAction{std::move(reason)}};
}

bool isDialogueAction(const NluAction &action) {
    return std::holds_alternative<ClarifyAction>(action) ||
           std::holds_alternative<RejectAction>(action);
}

ActionList validateActions(ActionList actions,
                           const HomeContextSnapshot &context,
                           const actions::ActionCatalog &services) {
    if (const auto *reason = planError(actions, context, services, false)) {
        logging::log(logging::Level::Debug, "nlu",
                     "Rejected an invalid action plan.");
        return reject(reason);
    }
    return actions;
}

} // namespace smart_home::nlu::detail

namespace smart_home::nlu {

bool validActionPlan(const std::vector<NluAction> &plan,
                     const HomeContextSnapshot &home,
                     const actions::ActionCatalog &services) {
    return detail::planError(plan, home, services, true) == nullptr;
}

} // namespace smart_home::nlu
