#include "Clarification.h"

#include "Stage1FastRouter.h"
#include "drivers/CapabilityCatalog.h"

#include <algorithm>
#include <charconv>
#include <utility>

namespace smart_home::nlu::detail {
namespace {

using Kind = PendingClarification::Kind;
using Purpose = PendingClarification::Purpose;

std::vector<std::string> roomIds(const HomeContextSnapshot &context) {
    std::vector<std::string> result;
    for (const auto &room : context.rooms)
        if (validName(room.id))
            result.push_back(room.id);
    return result;
}

ActionList roomChange(PendingClarification request,
                      const HomeContextSnapshot &context) {
    if (!request.name) {
        request.kind = Kind::OperationValue;
        return proposeClarification(std::move(request));
    }
    if (request.room_id.empty()) {
        const auto normalized = parseRussianText(*request.name).normalized();
        for (const auto &room : context.rooms) {
            if (validName(room.name) &&
                parseRussianText(room.name).normalized() == normalized)
                request.candidate_room_ids.push_back(room.id);
        }
        if (request.candidate_room_ids.size() > 1) {
            request.kind = Kind::TargetRoom;
            return proposeClarification(std::move(request));
        }
        if (request.candidate_room_ids.size() == 1) {
            request.room_id = request.candidate_room_ids.front();
        } else {
            auto base = normalized.empty() ? std::string("room") : normalized;
            std::replace(base.begin(), base.end(), ' ', '-');
            request.room_id = base;
            for (std::size_t i = 2; findRoom(context, request.room_id); ++i)
                request.room_id = base + '-' + std::to_string(i);
        }
    }
    return {AddOrUpdateRoomAction{std::move(request.room_id),
                                  std::move(*request.name)}};
}

ActionList relativeOperations(const PendingClarification &request,
                              const std::vector<DeviceId> &targets,
                              const HomeContextSnapshot &context) {
    const auto *brightness = CapabilityCatalog::find("brightness");
    ActionList actions;
    for (const auto id : targets) {
        const auto *device = findDevice(context, id);
        if (!device)
            return reject("Устройство больше недоступно.");
        const auto found = device->properties.find(brightness->key());
        if (found == device->properties.end() ||
            !brightness->accepts(found->second))
            return reject("Текущая яркость недоступна.");
        const auto &range = CapabilityCatalog::brightness().property;
        const auto value =
            std::clamp(std::get<int>(found->second) + *request.brightness_delta,
                       range.min_value, range.max_value);
        actions.emplace_back(
            DeviceOperationAction{id, request.operation_id, {value}});
    }
    return actions;
}

std::string question(const PendingClarification &pending,
                     const HomeContextSnapshot &context) {
    if (pending.kind == Kind::OperationValue) {
        if (pending.purpose == Purpose::AddOrUpdateRoom)
            return "Как назвать комнату?";
        if (pending.purpose == Purpose::AddDeviceRequest)
            return "Как назвать устройство?";
        if (pending.ability_id == "brightness")
            return "Какую яркость установить?";
        if (pending.ability_id == "color")
            return "Какой цвет установить?";
        return "Включить или выключить устройство?";
    }

    std::vector<std::string> names;
    if (pending.kind == Kind::TargetRoom) {
        for (const auto &id : pending.candidate_room_ids) {
            const auto *room = findRoom(context, id);
            names.push_back(validName(room->name) ? room->name : room->id);
        }
    } else {
        for (const auto id : pending.candidate_device_ids) {
            const auto *device = findDevice(context, id);
            auto name = validName(device->name) ? device->name
                                                : "номер " + std::to_string(id);
            if (const auto *room = findRoom(context, device->room_id);
                room && validName(room->name))
                name += " (" + room->name + ')';
            names.push_back(std::move(name));
        }
    }
    std::string result = pending.kind == Kind::TargetRoom
                             ? "Какую комнату выбрать? "
                             : "Какое устройство выбрать? ";
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i != 0)
            result += ", ";
        result += names[i];
    }
    return result + '.';
}

bool shortAnswer(const RussianText &text, std::size_t start) {
    if (text.words.size() <= start + 1)
        return true;
    if (text.words.size() != start + 2)
        return false;
    const auto &noun = text.words.back().text;
    return noun == U"устройство" || noun == U"устройства" || noun == U"лампу" ||
           noun == U"лампы" || noun == U"комнату" || noun == U"комнаты";
}

template <class Id, class Match>
std::vector<Id> matchCandidates(const std::vector<Id> &ids, Match match) {
    std::vector<Id> result;
    int best = 0;
    for (const auto &id : ids) {
        const auto score = match(id);
        if (score > best) {
            result.clear();
            best = score;
        }
        if (score > 0 && score == best)
            result.push_back(id);
    }
    return result;
}

int aliasScore(const RussianText &text, std::string_view name,
               std::size_t start) {
    const auto match = matchName(text, name, true, start);
    return match ? match->quality : 0;
}

std::optional<ActionList> answerWithValue(const RussianText &text,
                                          std::size_t start,
                                          PendingClarification request,
                                          const HomeContextSnapshot &context) {
    if (request.purpose == Purpose::AddOrUpdateRoom ||
        request.purpose == Purpose::AddDeviceRequest) {
        const auto &first = text.words.front();
        const bool named = !first.quoted && first.text == U"назови";
        const std::size_t name_start = named ? 1 : 0;
        if (name_start == text.words.size())
            return std::nullopt;
        const auto quoted = text.quotedName(name_start);
        const auto &heading = text.words[name_start].text;
        if (!named && !quoted &&
            (heading == U"сколько" || heading == U"где" ||
             heading == U"какая" || heading == U"какой" ||
             heading == U"какое" ||
             std::any_of(text.words.begin() + name_start, text.words.end(),
                         [](const auto &word) {
                             return !word.quoted && isRequestVerb(word.text);
                         })))
            return std::nullopt;
        request.name =
            quoted.value_or(text.original({name_start, text.words.size()}));
        return completeRequest(std::move(request), context);
    }
    if (request.purpose != Purpose::Operation || start == text.words.size())
        return std::nullopt;
    const auto &word = text.words[start].text;
    Value argument;
    if (request.ability_id == "brightness") {
        const auto value = spokenNumber(text, start);
        if (!value || (value->end != text.words.size() &&
                       !(value->end + 1 == text.words.size() &&
                         isPercent(text.words.back().text))))
            return std::nullopt;
        argument = value->value;
    } else if (request.ability_id == "color" &&
               start + 1 == text.words.size()) {
        const auto value = spokenColor(word);
        if (!value)
            return std::nullopt;
        argument = *value;
    } else if (request.ability_id == "on_off" &&
               start + 1 == text.words.size()) {
        if (word == U"включить" || word == U"включи" || word == U"да")
            argument = true;
        else if (word == U"выключить" || word == U"выключи" || word == U"нет")
            argument = false;
        else
            return std::nullopt;
    } else {
        return std::nullopt;
    }
    if (!validPending(request, context))
        return reject("Выбранная цель больше недоступна для этой операции.");
    request.arguments.push_back(std::move(argument));
    return completeRequest(std::move(request), context);
}

} // namespace

bool isPercent(std::u32string_view word) {
    return word == U"%" || word == U"процент" || word == U"процента" ||
           word == U"процентов";
}

ActionList proposeClarification(PendingClarification pending) {
    return {ClarifyAction{"", std::move(pending)}};
}

ActionList completeRequest(PendingClarification request,
                           const HomeContextSnapshot &context) {
    switch (request.purpose) {
    case Purpose::AddDeviceRequest:
        return {AddDeviceRequestAction{
            request.room_id.empty()
                ? std::nullopt
                : std::optional<std::string>(std::move(request.room_id)),
            std::move(request.name)}};
    case Purpose::AddOrUpdateRoom:
        return roomChange(std::move(request), context);
    case Purpose::AssignDeviceRoom:
        if (context.rooms.empty())
            return reject("Нет доступных комнат для назначения устройства.");
        if (!request.device_id) {
            request.kind = Kind::TargetDevice;
            return proposeClarification(std::move(request));
        }
        if (request.room_id.empty()) {
            request.kind = Kind::TargetRoom;
            request.candidate_room_ids = roomIds(context);
            return proposeClarification(std::move(request));
        }
        return {AssignDeviceRoomAction{*request.device_id,
                                       std::move(request.room_id)}};
    case Purpose::Operation:
    case Purpose::ReadStatus:
        break;
    }

    const auto all =
        eligibleDevices(context, request.room_id, request.ability_id);
    auto targets = request.device_id ? std::vector<DeviceId>{*request.device_id}
                                     : std::move(request.candidate_device_ids);
    if (targets.empty())
        return reject("В этой области нет подходящих устройств.");
    for (const auto id : targets) {
        const auto *device = findDevice(context, id);
        if (!device || !eligible(*device, request.room_id, request.ability_id))
            return reject(
                "Выбранное устройство больше не подходит для этой операции.");
    }
    if (targets.size() > 1 && !request.group) {
        request.kind = Kind::TargetDevice;
        request.candidate_device_ids = std::move(targets);
        return proposeClarification(std::move(request));
    }

    if (request.purpose == Purpose::Operation) {
        const auto *operation =
            findOperation(request.ability_id, request.operation_id);
        if (!operation)
            return reject("Неизвестная операция.");
        if (request.brightness_delta)
            return relativeOperations(request, targets, context);
        if (request.arguments.empty() &&
            operation->getType() == OperationType::Write) {
            request.kind = Kind::OperationValue;
            if (!request.device_id)
                request.candidate_device_ids = std::move(targets);
            return proposeClarification(std::move(request));
        }
    }

    const bool full_scope =
        request.group && targets.size() == all.size() &&
        std::is_permutation(targets.begin(), targets.end(), all.begin());
    if (full_scope) {
        if (request.purpose == Purpose::ReadStatus)
            return {ReadStatusAction{std::nullopt, std::move(request.room_id),
                                     std::move(request.ability_id)}};
        return {GroupOperationAction{
            std::move(request.room_id), std::move(request.ability_id),
            std::move(request.operation_id), std::move(request.arguments)}};
    }

    ActionList actions;
    for (const auto id : targets) {
        if (request.purpose == Purpose::ReadStatus)
            actions.emplace_back(
                ReadStatusAction{id, request.room_id, request.ability_id});
        else
            actions.emplace_back(DeviceOperationAction{id, request.operation_id,
                                                       request.arguments});
    }
    return actions;
}

ActionList applyPolicy(PendingClarification pending,
                       const HomeContextSnapshot &context,
                       AmbiguityPolicy policy) {
    if (!validPending(pending, context))
        return reject("Не осталось подходящих вариантов для уточнения.");
    if (policy == AmbiguityPolicy::Reject)
        return reject("Запрос неоднозначен. Укажите цель и параметры явно.");
    if (policy == AmbiguityPolicy::ApplyToGroup &&
        pending.kind == Kind::TargetDevice &&
        (pending.purpose == Purpose::Operation ||
         pending.purpose == Purpose::ReadStatus)) {
        pending.group = true;
        auto actions = completeRequest(std::move(pending), context);
        if (auto *clarify = std::get_if<ClarifyAction>(&actions.front()))
            clarify->question = question(clarify->pending, context);
        return actions;
    }
    auto prompt = question(pending, context);
    return {ClarifyAction{std::move(prompt), std::move(pending)}};
}

std::optional<ActionList> resolveAnswer(const RussianText &text,
                                        const PendingClarification &pending,
                                        const HomeContextSnapshot &context) {
    const auto &first = text.words.front().text;
    const bool in_room = first == U"в" || first == U"во";
    const std::size_t start = in_room || first == U"на" ? 1 : 0;
    if (pending.kind == Kind::OperationValue)
        return answerWithValue(text, start, pending, context);
    if (start == text.words.size())
        return std::nullopt;
    const auto &word = text.words[start].text;

    auto request = pending;
    const auto index = shortAnswer(text, start) ? ordinal(word) : std::nullopt;
    if (pending.kind == Kind::TargetRoom) {
        if (index) {
            if (*index >= request.candidate_room_ids.size())
                return reject("Такого варианта нет.");
            request.candidate_room_ids = {request.candidate_room_ids[*index]};
        } else {
            request.candidate_room_ids = matchCandidates(
                request.candidate_room_ids, [&](const auto &id) {
                    if (text.original({start, text.words.size()}) == id)
                        return 4;
                    const auto *room = findRoom(context, id);
                    return room ? aliasScore(text, room->name, start) : 0;
                });
        }
        if (request.candidate_room_ids.empty())
            return std::nullopt;
        if (request.candidate_room_ids.size() > 1)
            return proposeClarification(std::move(request));
        request.room_id = std::move(request.candidate_room_ids.front());
        request.candidate_room_ids.clear();
        if (!findRoom(context, request.room_id))
            return reject("Эта комната больше недоступна.");
        if (request.purpose == Purpose::Operation ||
            request.purpose == Purpose::ReadStatus) {
            if (request.candidate_device_ids.empty() && !request.device_id) {
                request.candidate_device_ids = eligibleDevices(
                    context, request.room_id, request.ability_id);
            } else {
                auto &ids = request.candidate_device_ids;
                ids.erase(std::remove_if(
                              ids.begin(), ids.end(),
                              [&](const auto id) {
                                  const auto *device = findDevice(context, id);
                                  return !device ||
                                         !eligible(*device, request.room_id,
                                                   request.ability_id);
                              }),
                          ids.end());
            }
        }
        return completeRequest(std::move(request), context);
    }

    if (pending.kind != Kind::TargetDevice)
        return std::nullopt;
    const bool all = shortAnswer(text, start) &&
                     (word == U"все" || word == U"обе" || word == U"оба");
    if (all) {
        if (request.purpose == Purpose::AssignDeviceRoom ||
            (word != U"все" && request.candidate_device_ids.size() != 2))
            return proposeClarification(std::move(request));
        request.group = true;
    } else if (index) {
        if (*index >= request.candidate_device_ids.size())
            return reject("Такого варианта нет.");
        request.candidate_device_ids = {request.candidate_device_ids[*index]};
    } else {
        const auto answer = text.original({start, text.words.size()});
        DeviceId numeric_id = -1;
        const auto parsed = std::from_chars(
            answer.data(), answer.data() + answer.size(), numeric_id);
        const bool is_id = parsed.ec == std::errc{} &&
                           parsed.ptr == answer.data() + answer.size();
        request.candidate_device_ids =
            matchCandidates(request.candidate_device_ids, [&](const auto id) {
                if (is_id && id == numeric_id)
                    return 4;
                const auto *device = findDevice(context, id);
                if (!device)
                    return 0;
                if (in_room) {
                    const auto *room = findRoom(context, device->room_id);
                    return room ? std::max(aliasScore(text, room->name, start),
                                           aliasScore(text, room->id, start))
                                : 0;
                }
                return aliasScore(text, device->name, start);
            });
    }
    if (!all)
        request.group = false;
    if (request.candidate_device_ids.empty())
        return std::nullopt;
    if (!validPending(request, context))
        return reject(
            "Выбранное устройство больше недоступно для этой операции.");
    if (request.candidate_device_ids.size() == 1 && !request.group) {
        request.device_id = request.candidate_device_ids.front();
        request.candidate_device_ids.clear();
    }
    return completeRequest(std::move(request), context);
}

} // namespace smart_home::nlu::detail
