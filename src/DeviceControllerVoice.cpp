#include "DeviceController.h"
#include "RussianReplyFormatter.h"
#include "drivers/CapabilityCatalog.h"
#include "logging/Logging.h"

#include <algorithm>

namespace smart_home::runtime {
namespace {
template <class... F> struct Overload : F... {
    using F::operator()...;
};
template <class... F> Overload(F...) -> Overload<F...>;

const OperationDescriptor &operationDescriptor(const std::string &id) {
    const auto *ability =
        CapabilityCatalog::find(std::string_view(id).substr(0, id.find('.')));
    if (ability)
        for (const auto &operation : ability->descriptor.getOperations())
            if (operation.getId() == id)
                return operation;
    throw std::invalid_argument("Unknown voice operation.");
}

std::vector<ontology::DeviceOntologyDetails>
matchingDevices(const ontology::IOntologyStorage &graph,
                const std::string &room, const std::optional<DeviceId> &id,
                const std::string &ability) {
    std::vector<ontology::DeviceOntologyDetails> matches;
    if (!room.empty() && !graph.getRoom(room))
        return matches;
    const auto records =
        room.empty() ? graph.getAllDevices() : graph.getDevicesInRoom(room);
    for (const auto &record : records) {
        if (id && *id != record.id)
            continue;
        auto details = graph.getDeviceDetails(record.id).value();
        if (ability.empty() ||
            std::binary_search(details.ability_ids.begin(),
                               details.ability_ids.end(), ability))
            matches.push_back(std::move(details));
    }
    return matches; // Ontology returns devices in DeviceId order.
}
} // namespace

nlu::HomeContextSnapshot DeviceController::homeContext() {
    nlu::HomeContextSnapshot snapshot;
    snapshot.topology_revision = topology_revision_;
    snapshot.state_revision = state_revision_;
    for (auto &room : store_.graph().getAllRooms())
        snapshot.rooms.push_back({std::move(room.id), std::move(room.name)});
    for (auto &[id, details] : snapshotDevices(store_.graph())) {
        auto *driver = registry_.find(id);
        if (!driver)
            throw std::runtime_error("Inventory driver missing.");
        snapshot.devices.push_back(
            {id, std::move(details.device.name), std::move(details.room_id),
             std::move(details.ability_ids), driver->device().getProperties()});
    }
    return snapshot;
}

std::string DeviceController::executePlan(
    const std::vector<nlu::NluAction> &actions,
    const std::function<void(nlu::AmbiguityPolicy)> &set_policy,
    cli::ICliOutputSink &output) {
    Effects effects;
    for (const auto &action : actions) {
        if (const auto *device =
                std::get_if<nlu::DeviceOperationAction>(&action))
            effects.write |=
                operationDescriptor(device->operation_id).getType() ==
                OperationType::Write;
        else if (const auto *group =
                     std::get_if<nlu::GroupOperationAction>(&action))
            effects.write |=
                operationDescriptor(group->operation_id).getType() ==
                OperationType::Write;
        else if (const auto *system = std::get_if<nlu::SystemAction>(&action)) {
            effects.save |= system->kind == nlu::SystemAction::Kind::Save;
            effects.topology |= system->kind == nlu::SystemAction::Kind::Scan;
        } else if (std::holds_alternative<nlu::AddOrUpdateRoomAction>(action) ||
                   std::holds_alternative<nlu::AssignDeviceRoomAction>(
                       action) ||
                   std::holds_alternative<nlu::AddDeviceRequestAction>(action))
            effects.topology = true;
        else if (std::holds_alternative<nlu::ClarifyAction>(action) ||
                 std::holds_alternative<nlu::RejectAction>(action))
            throw std::invalid_argument(
                "A clarification or rejection must be the only action.");
    }

    std::string reply;
    auto append = [&](const std::string &part) {
        if (!reply.empty())
            reply += ' ';
        reply += part;
    };
    const auto scan = [&](const std::optional<std::string> &room) {
        const auto report = discover(room);
        append("Поиск завершён. Обработано устройств " +
               std::to_string(report.devices_processed) + ".");
        if (!report.errors.empty())
            append("Ошибок " + std::to_string(report.errors.size()) + ".");
        if (std::any_of(report.errors.begin(), report.errors.end(),
                        [](const DiscoveryError &error) {
                            return error.state == DiscoveryState::Scan;
                        }))
            append("Не удалось опросить источник устройств.");
    };
    const auto status = runBatch(effects, output, [&](Batch &batch) {
        auto operate = [&](DeviceId id, const std::string &op,
                           const std::vector<Value> &args) {
            const auto device = store_.graph().getDevice(id);
            const auto name =
                device ? device->name : "Устройство " + std::to_string(id);
            try {
                const auto &descriptor = operationDescriptor(op);
                const cli::DeviceOperation operation{
                    descriptor.getId(), descriptor.getType(), args};
                const auto result = dispatch(batch, id, operation);
                if (result.accepted_for_mqtt)
                    append(name + ". Команда принята к отправке.");
                else
                    append(describeDeviceResult(name, operation, result.value));
            } catch (const std::exception &) {
                append(name + ". Ошибка выполнения команды.");
                logging::log(logging::Level::Warn, "Runtime",
                             "Voice device command failed.", {id, op});
            }
        };
        for (const auto &action : actions) {
            try {
                std::visit(
                    Overload{
                        [&](const nlu::DeviceOperationAction &a) {
                            operate(a.device_id, a.operation_id, a.arguments);
                        },
                        [&](const nlu::GroupOperationAction &a) {
                            const auto targets = matchingDevices(
                                store_.graph(), a.room_id, {}, a.ability_id);
                            if (targets.empty())
                                append("Нет подходящих устройств.");
                            for (const auto &target : targets)
                                operate(target.device.id, a.operation_id,
                                        a.arguments);
                        },
                        [&](const nlu::ReadStatusAction &a) {
                            const auto targets =
                                matchingDevices(store_.graph(), a.room_id,
                                                a.device_id, a.ability_id);
                            if (targets.empty())
                                append("Нет подходящих устройств.");
                            for (const auto &target : targets)
                                for (const auto &ability : target.ability_ids)
                                    if (a.ability_id.empty() ||
                                        ability == a.ability_id)
                                        operate(target.device.id,
                                                ability + ".get", {});
                        },
                        [&](const nlu::SystemAction &a) {
                            if (a.kind == nlu::SystemAction::Kind::Scan)
                                scan(std::nullopt);
                            // Save is submitted once with the final state of
                            // the whole turn.
                        },
                        [&](const nlu::SetAmbiguityPolicyAction &a) {
                            set_policy(a.policy);
                            append("Правило уточнения установлено.");
                        },
                        [&](const nlu::AddOrUpdateRoomAction &a) {
                            store_.graph().addRoom({a.room_id, a.name});
                            append("Комната " + a.name + " готова.");
                        },
                        [&](const nlu::AssignDeviceRoomAction &a) {
                            const auto room = store_.graph().getRoom(a.room_id);
                            store_.graph().assignDeviceToRoom(a.device_id,
                                                              a.room_id);
                            append("Назначена комната " +
                                   (room ? room->name : a.room_id) + ".");
                        },
                        [&](const nlu::AddDeviceRequestAction &a) {
                            scan(a.preferred_room_id);
                        },
                        [](const nlu::ClarifyAction &) {},
                        [](const nlu::RejectAction &) {}},
                    action);
            } catch (const std::exception &) {
                append("Не удалось выполнить действие.");
                logging::log(logging::Level::Warn, "Runtime",
                             "Voice action failed.");
            }
        }
    });
    if (status == SaveStatus::Busy)
        return "Очередь сохранения заполнена. Повторите запрос позже.";
    if (status == SaveStatus::Queued)
        append("Сохранение запрошено.");
    if (status == SaveStatus::Failed)
        append(
            "Не удалось подготовить сохранение. Изменения остались в памяти.");
    return reply.empty() ? "Нет действий для выполнения." : reply;
}
} // namespace smart_home::runtime
