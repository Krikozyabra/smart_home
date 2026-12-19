#include "DeviceController.h"
#include "RussianReplyFormatter.h"
#include "drivers/CapabilityCatalog.h"
#include "logging/Logging.h"

#include <algorithm>
#include <set>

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

DeviceController::VoiceBatchReply DeviceController::runVoiceBatch(
    const std::vector<nlu::NluAction> &actions, cli::ICliOutputSink &output,
    const std::function<void(const ApplyHomeAction &)> &execute,
    VoiceExecution *guess) {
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
    bool succeeded = true;
    auto append = [&](const std::string &part) {
        if (!reply.empty())
            reply += ' ';
        reply += part;
    };
    const auto scan = [&](const std::optional<std::string> &room) {
        if (guess)
            guess->irreversible = true;
        const auto report = discover(room);
        succeeded &= report.errors.empty();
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
                const auto ability = op.substr(0, op.find('.'));
                std::optional<VoiceExecution::Property> change;
                if (guess && operation.type == OperationType::Write) {
                    const auto *entry = CapabilityCatalog::find(ability);
                    auto *driver = registry_.find(id);
                    const auto room = store_.graph().getDeviceRoom(id);
                    if (!device || !driver || !entry || args.size() != 1 ||
                        !room || room->id.empty())
                        throw std::invalid_argument(
                            "Missing voice write target.");
                    auto before = entry->read(driver->device());
                    if (!before)
                        throw std::runtime_error(
                            "Missing property before write.");
                    if (isZigbee(*driver) &&
                        driver->device().propertySource(entry->key()) !=
                            PropertySource::Current)
                        throw std::runtime_error(
                            "Missing live property before write.");
                    // Для второй незавершённой сетевой записи в то же свойство
                    // ещё нет исходного показания после первой команды.
                    const auto pending = std::any_of(
                        guess->changes.begin(), guess->changes.end(),
                        [&](const auto &step) {
                            const auto *prior =
                                std::get_if<VoiceExecution::Property>(&step);
                            return prior && prior->id == id &&
                                   prior->capability == ability &&
                                   !prior->confirmed;
                        });
                    if (pending)
                        throw std::runtime_error(
                            "Previous network write awaits state.");
                    change.emplace(VoiceExecution::Property{
                        id, ability, std::move(*before), args.front(), false,
                        false, std::nullopt});
                }
                const auto result = dispatch(batch, id, operation);
                if (operation.type == OperationType::Write)
                    bus_.publish(PropertyWriteEvent{
                        id, ability,
                        guess ? std::optional{guess->turn} : std::nullopt});
                if (change) {
                    change->confirmed = !result.accepted_for_mqtt;
                    change->sent_at = result.sent_at;
                    guess->changes.emplace_back(std::move(*change));
                }
                if (result.accepted_for_mqtt)
                    append(name + ". Команда принята к отправке.");
                else
                    append(describeDeviceResult(name, operation, result.value));
            } catch (const std::exception &) {
                succeeded = false;
                append(name + ". Ошибка выполнения команды.");
                logging::log(logging::Level::Warn, "Runtime",
                             "Voice device command failed.", {id, op});
            }
        };
        execute([&](const nlu::NluAction &action) {
            reply.clear();
            std::visit(
                Overload{
                    [&](const nlu::DeviceOperationAction &a) {
                        operate(a.device_id, a.operation_id, a.arguments);
                    },
                    [&](const nlu::GroupOperationAction &a) {
                        const auto targets = matchingDevices(
                            store_.graph(), a.room_id, {}, a.ability_id);
                        if (targets.empty()) {
                            succeeded = false;
                            append("Нет подходящих устройств.");
                        }
                        for (const auto &target : targets)
                            operate(target.device.id, a.operation_id,
                                    a.arguments);
                    },
                    [&](const nlu::ReadStatusAction &a) {
                        const auto targets =
                            matchingDevices(store_.graph(), a.room_id,
                                            a.device_id, a.ability_id);
                        if (targets.empty()) {
                            succeeded = false;
                            append("Нет подходящих устройств.");
                        }
                        for (const auto &target : targets)
                            for (const auto &ability : target.ability_ids)
                                if (a.ability_id.empty() ||
                                    ability == a.ability_id)
                                    operate(target.device.id, ability + ".get",
                                            {});
                    },
                    [&](const nlu::SystemAction &a) {
                        if (a.kind == nlu::SystemAction::Kind::Scan)
                            scan(std::nullopt);
                        // Save is submitted once with the final state of
                        // the whole turn.
                    },
                    [&](const nlu::AddOrUpdateRoomAction &a) {
                        const auto previous =
                            guess ? store_.graph().getRoom(a.room_id)
                                  : std::nullopt;
                        store_.graph().addRoom({a.room_id, a.name});
                        if (guess && previous)
                            guess->changes.emplace_back(
                                VoiceExecution::RoomName{
                                    a.room_id, previous->name, a.name});
                        else if (guess)
                            guess->changes.emplace_back(
                                VoiceExecution::RoomCreation{a.room_id,
                                                             a.name});
                        append("Комната " + a.name + " готова.");
                    },
                    [&](const nlu::AssignDeviceRoomAction &a) {
                        const auto room = store_.graph().getRoom(a.room_id);
                        const auto previous =
                            guess ? store_.graph().getDeviceRoom(a.device_id)
                                  : std::nullopt;
                        if (guess && (!previous || previous->id.empty()))
                            throw std::runtime_error(
                                "Missing room before assignment.");
                        store_.graph().assignDeviceToRoom(a.device_id,
                                                          a.room_id);
                        if (guess)
                            guess->changes.emplace_back(
                                VoiceExecution::Assignment{
                                    a.device_id, previous->id, a.room_id});
                        append("Назначена комната " +
                               (room ? room->name : a.room_id) + ".");
                    },
                    [&](const nlu::AddDeviceRequestAction &a) {
                        scan(a.preferred_room_id);
                    },
                    [](const auto &) {
                        throw std::invalid_argument("Expected a home action.");
                    }},
                action);
            return std::move(reply);
        });
    });
    if (status == SaveStatus::Busy)
        return {"Очередь сохранения заполнена. Повторите запрос позже.", false};
    if (status == SaveStatus::Queued)
        return {"Сохранение запрошено.", succeeded, store_.pendingSaves()};
    if (status == SaveStatus::Failed)
        return {"Не удалось подготовить сохранение. Изменения остались в "
                "памяти.",
                false};
    return {{}, succeeded};
}

DeviceController::VoiceUndoReply
DeviceController::undoVoiceBatch(const VoiceExecution &guess,
                                 cli::ICliOutputSink &output) {
    std::string reply = "Отмена принята.";
    if (guess.irreversible)
        reply += " Не все действия можно отменить.";
    if (guess.previous_policy)
        reply += " Правило уточнения восстановлено.";
    if (guess.changes.empty())
        return {std::move(reply)};
    Effects effects;
    for (const auto &step : guess.changes) {
        if (const auto *change = std::get_if<VoiceExecution::Property>(&step))
            effects.write |= change->confirmed && !change->conflict &&
                             change->before != change->expected;
        else
            effects.topology = true;
    }
    const auto status = runBatch(effects, output, [&](Batch &batch) {
        // Если новый шаг уже заменён чужой правкой, совпадение с более
        // ранним значением того же хода не даёт права его откатывать.
        std::set<std::string> changed_rooms;
        std::set<DeviceId> changed_assignments;
        for (auto it = guess.changes.rbegin(); it != guess.changes.rend();
             ++it) {
            try {
                std::visit(
                    Overload{
                        [&](const VoiceExecution::Property &change) {
                            const auto device =
                                store_.graph().getDevice(change.id);
                            auto *driver = registry_.find(change.id);
                            const auto *entry =
                                CapabilityCatalog::find(change.capability);
                            if (!device || !driver || !entry)
                                throw std::runtime_error(
                                    "Undo target unavailable.");
                            reply += " " + device->name + ".";
                            if (change.conflict) {
                                reply += " Значение изменилось, пропускаю.";
                                return;
                            }
                            if (!change.confirmed) {
                                reply += " Нет подтверждённого состояния для "
                                         "восстановления.";
                                return;
                            }
                            if (entry->read(driver->device()) !=
                                    change.expected ||
                                (change.sent_at &&
                                 (!isZigbee(*driver) ||
                                  driver->device().propertySource(
                                      entry->key()) !=
                                      PropertySource::Current))) {
                                reply += " Значение изменилось, пропускаю.";
                                return;
                            }
                            if (change.before == change.expected) {
                                reply += " Значение не менялось.";
                                return;
                            }
                            const auto operation_id =
                                change.capability + ".set";
                            const auto &op = operationDescriptor(operation_id);
                            const auto result = dispatch(
                                batch, change.id,
                                {op.getId(), op.getType(), {change.before}});
                            reply += result.accepted_for_mqtt
                                         ? " Восстановление принято к отправке."
                                         : " Прежнее значение восстановлено.";
                        },
                        [&](const VoiceExecution::RoomName &change) {
                            const auto room = store_.graph().getRoom(change.id);
                            if (changed_rooms.count(change.id) || !room ||
                                room->name != change.expected) {
                                changed_rooms.insert(change.id);
                                reply += " Имя комнаты изменилось, пропускаю.";
                                return;
                            }
                            store_.graph().addRoom({change.id, change.before});
                            reply += " Название комнаты восстановлено.";
                        },
                        [&](const VoiceExecution::RoomCreation &change) {
                            auto &graph = store_.graph();
                            const auto room = graph.getRoom(change.id);
                            if (!room) {
                                reply += " Созданная комната уже отсутствует.";
                                return;
                            }
                            if (changed_rooms.count(change.id) ||
                                room->name != change.expected) {
                                reply += " Имя комнаты изменилось, пропускаю.";
                                return;
                            }
                            if (!graph.getDevicesInRoom(change.id).empty()) {
                                reply += " К комнате привязаны устройства, "
                                         "пропускаю.";
                                return;
                            }
                            if (graph.deleteRoom(change.id))
                                reply += " Созданная комната удалена.";
                            else
                                reply += " Созданная комната уже отсутствует.";
                        },
                        [&](const VoiceExecution::Assignment &change) {
                            const auto room =
                                store_.graph().getDeviceRoom(change.id);
                            if (changed_assignments.count(change.id) || !room ||
                                room->id != change.expected) {
                                changed_assignments.insert(change.id);
                                reply += " Комната устройства изменилась, "
                                         "пропускаю.";
                                return;
                            }
                            store_.graph().assignDeviceToRoom(change.id,
                                                              change.before);
                            reply += " Прежняя комната восстановлена.";
                        }},
                    *it);
            } catch (const std::exception &) {
                reply += " Не удалось восстановить изменение.";
                logging::log(logging::Level::Warn, "Runtime",
                             "Voice undo step failed.");
            }
        }
    });
    if (status == SaveStatus::Busy)
        reply +=
            " Очередь сохранения заполнена. Изменения дома остались в силе.";
    else if (status == SaveStatus::Queued)
        reply += " Сохранение запрошено.";
    else if (status == SaveStatus::Failed)
        reply += " Не удалось подготовить сохранение.";
    return {std::move(reply), status == SaveStatus::Busy};
}
} // namespace smart_home::runtime
