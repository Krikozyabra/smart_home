#include "Stage1FastRouter.h"

#include "Clarification.h"

#include <algorithm>
#include <initializer_list>
#include <utility>

namespace smart_home::nlu::detail {
namespace {

using Kind = PendingClarification::Kind;
using Purpose = PendingClarification::Purpose;

bool oneOf(std::u32string_view word,
           std::initializer_list<std::u32string_view> choices) {
    return std::find(choices.begin(), choices.end(), word) != choices.end();
}

bool hasAny(const RussianText &text,
            std::initializer_list<std::u32string_view> choices) {
    return std::any_of(choices.begin(), choices.end(),
                       [&](auto word) { return text.has(word); });
}

bool turnOn(std::u32string_view word) {
    return oneOf(word, {U"включи", U"включите", U"включить", U"включай",
                        U"зажги", U"зажечь"});
}

bool turnOff(std::u32string_view word) {
    return oneOf(word, {U"выключи", U"выключите", U"выключить", U"выключай",
                        U"отключи", U"отключить", U"погаси", U"погасить"});
}

bool setValue(std::u32string_view word) {
    return oneOf(word, {U"установи", U"установить", U"выставь", U"сделай",
                        U"поставь", U"измени", U"смени", U"поменяй"});
}

bool increase(std::u32string_view word) {
    return oneOf(word, {U"ярче", U"поярче", U"увеличь", U"повысь", U"прибавь"});
}

bool decrease(std::u32string_view word) {
    return oneOf(word, {U"тусклее", U"потусклее", U"уменьши", U"понизь",
                        U"убавь", U"тише", U"потише"});
}

bool roomNoun(std::u32string_view word) {
    return oneOf(word, {U"комната", U"комнату", U"комнаты", U"комнате",
                        U"помещение", U"помещении"});
}

bool scopeWord(std::u32string_view word) {
    return oneOf(word, {U"все", U"весь", U"всю", U"всех", U"всем", U"всему",
                        U"всего", U"везде", U"повсюду", U"обе", U"оба"});
}

enum class DeviceKind { Unspecified, Light, Socket };

DeviceKind deviceKind(std::u32string_view word) {
    if (word.substr(0, 4) == U"ламп" || word.substr(0, 7) == U"светиль" ||
        word.substr(0, 5) == U"люстр" || word.substr(0, 6) == U"ночник" ||
        word.substr(0, 6) == U"освеще" ||
        oneOf(word, {U"свет", U"света", U"бра"}))
        return DeviceKind::Light;
    if (word.substr(0, 5) == U"розет")
        return DeviceKind::Socket;
    return DeviceKind::Unspecified;
}

bool isKind(const DeviceSnapshot &device, DeviceKind requested) {
    if (requested == DeviceKind::Unspecified ||
        (requested == DeviceKind::Light &&
         (hasAbility(device, "brightness") || hasAbility(device, "color"))))
        return true;
    if (!validName(device.name))
        return false;
    const auto name = parseRussianText(device.name);
    return std::any_of(
        name.words.begin(), name.words.end(),
        [&](const auto &word) { return deviceKind(word.text) == requested; });
}

bool overlaps(WordSpan left, WordSpan right) {
    return left.begin < right.end && right.begin < left.end;
}

template <class Id> struct EntityMatches {
    std::vector<Id> ids;
    NameMatch match;
    bool separate_mentions = false;

    void consider(const Id &id, const std::optional<NameMatch> &candidate) {
        if (!candidate)
            return;
        const auto width = match.span.end - match.span.begin;
        const auto size = candidate->span.end - candidate->span.begin;
        const auto same_span = match.span.begin == candidate->span.begin &&
                               match.span.end == candidate->span.end;
        if (match.quality >= 2 && candidate->quality >= 2 &&
            !overlaps(match.span, candidate->span))
            separate_mentions = true;
        if (candidate->quality > match.quality ||
            (candidate->quality == match.quality && size > width)) {
            match = *candidate;
            ids = {id};
        } else if (candidate->quality == match.quality && same_span &&
                   std::find(ids.begin(), ids.end(), id) == ids.end()) {
            ids.push_back(id);
        }
    }
};

std::optional<std::size_t> roomPreposition(const RussianText &text,
                                           std::size_t begin) {
    if (begin > 0 && !text.words[begin - 1].quoted &&
        roomNoun(text.words[begin - 1].text))
        --begin;
    if (begin > 0 && !text.words[begin - 1].quoted &&
        oneOf(text.words[begin - 1].text,
              {U"в", U"во", U"для", U"из", U"к", U"на", U"по"}))
        return begin - 1;
    return std::nullopt;
}

EntityMatches<std::string> roomsIn(const RussianText &text,
                                   const HomeContextSnapshot &context,
                                   bool scoped_only = false) {
    EntityMatches<std::string> matches;
    for (const auto &room : context.rooms) {
        for (const auto *alias : {&room.name, &room.id}) {
            const auto candidate = matchName(text, *alias);
            if (candidate &&
                (!scoped_only || roomPreposition(text, candidate->span.begin)))
                matches.consider(room.id, candidate);
        }
    }
    return matches;
}

bool genericTarget(const Word &word) {
    const std::u32string_view name = word.text;
    return !word.quoted &&
           (name.substr(0, 4) == U"ламп" || name.substr(0, 5) == U"розет" ||
            name.substr(0, 7) == U"светиль" ||
            oneOf(name, {U"свет", U"освещение", U"устройство", U"устройства"}));
}

EntityMatches<DeviceId> devicesIn(const RussianText &text,
                                  const HomeContextSnapshot &context,
                                  const EntityMatches<std::string> &rooms,
                                  const PendingClarification &request) {
    EntityMatches<DeviceId> matches;
    for (const auto &device : context.devices) {
        if (!eligible(device, {}, {}) ||
            (!rooms.ids.empty() &&
             roomPreposition(text, rooms.match.span.begin) &&
             request.purpose != Purpose::AssignDeviceRoom &&
             std::find(rooms.ids.begin(), rooms.ids.end(), device.room_id) ==
                 rooms.ids.end()))
            continue;
        const auto candidate = matchName(text, device.name);
        if (candidate &&
            !(candidate->span.end == candidate->span.begin + 1 &&
              genericTarget(text.words[candidate->span.begin])) &&
            !(overlaps(rooms.match.span, candidate->span) &&
              roomPreposition(text, rooms.match.span.begin)))
            matches.consider(device.id, candidate);
    }
    return matches;
}

std::optional<std::string> nameAfter(const RussianText &text, std::size_t begin,
                                     std::size_t end) {
    if (begin < end && !text.words[begin].quoted &&
        oneOf(text.words[begin].text, {U"под", U"с", U"по"}))
        ++begin;
    if (begin < end && !text.words[begin].quoted &&
        oneOf(text.words[begin].text,
              {U"имени", U"именем", U"названием", U"назови"}))
        ++begin;
    if (begin == end)
        return std::nullopt;
    return std::string(
        text.quotedName(begin).value_or(text.original({begin, end})));
}

std::optional<ActionList> roomEdit(const RussianText &text,
                                   const HomeContextSnapshot &context) {
    const auto noun = std::find_if(
        text.words.begin(), text.words.end(),
        [](const auto &word) { return !word.quoted && roomNoun(word.text); });
    if (noun == text.words.end())
        return std::nullopt;
    const auto start = static_cast<std::size_t>(noun - text.words.begin() + 1);
    PendingClarification request;
    request.purpose = Purpose::AddOrUpdateRoom;
    if (hasAny(text, {U"создай", U"создать", U"добавь", U"добавить"})) {
        request.name = nameAfter(text, start, text.words.size());
        return completeRequest(std::move(request), context);
    }
    if (!hasAny(text,
                {U"переименуй", U"переименовать", U"обнови", U"обновить"}))
        return std::nullopt;
    const auto separator = std::find_if(
        text.words.begin() + start, text.words.end(), [](const auto &word) {
            return !word.quoted && oneOf(word.text, {U"в", U"на", U"назови"});
        });
    const auto old_room = separator == text.words.end()
                              ? text.source
                              : text.source.substr(0, separator->begin);
    auto matches = roomsIn(parseRussianText(old_room, true), context);
    if (matches.ids.empty() || matches.separate_mentions)
        return std::nullopt;
    if (separator != text.words.end())
        request.name = nameAfter(text, separator - text.words.begin() + 1,
                                 text.words.size());
    if (matches.ids.size() > 1) {
        request.kind = Kind::TargetRoom;
        request.candidate_room_ids = std::move(matches.ids);
        return proposeClarification(std::move(request));
    }
    request.room_id = std::move(matches.ids.front());
    return completeRequest(std::move(request), context);
}

std::optional<ActionList> addDevice(const RussianText &text,
                                    const HomeContextSnapshot &context) {
    if (!hasAny(text, {U"добавь", U"добавить", U"найди", U"найти", U"подключи",
                       U"подключить", U"обнаружь"}))
        return std::nullopt;
    PendingClarification request;
    request.purpose = Purpose::AddDeviceRequest;
    auto rooms = roomsIn(text, context, true);
    if (rooms.separate_mentions)
        return std::nullopt;
    for (std::size_t i = 1; i < text.words.size(); ++i) {
        const auto &word = text.words[i];
        const bool in_room =
            i >= rooms.match.span.begin && i < rooms.match.span.end;
        if (!in_room && !word.quoted && roomNoun(word.text) &&
            !roomPreposition(text, i))
            return std::nullopt;
        if (in_room ||
            (!text.quotedName(i) &&
             !oneOf(word.text, {U"имени", U"именем", U"названием", U"назови"})))
            continue;
        const auto preposition = roomPreposition(text, rooms.match.span.begin);
        const auto end =
            preposition && *preposition > i ? *preposition : text.words.size();
        request.name = nameAfter(text, i, end);
        break;
    }
    if (rooms.ids.size() > 1) {
        request.kind = Kind::TargetRoom;
        request.candidate_room_ids = std::move(rooms.ids);
        return proposeClarification(std::move(request));
    }
    if (!rooms.ids.empty()) {
        request.room_id = std::move(rooms.ids.front());
    } else if (hasAny(text, {U"в", U"во", U"на", U"для"})) {
        return std::nullopt;
    }
    return completeRequest(std::move(request), context);
}

bool isRead(FastIntent intent) {
    return intent >= FastIntent::ReadStatus && intent <= FastIntent::ReadPower;
}

bool scanRequested(const RussianText &text) {
    return hasAny(text, {U"сканируй", U"просканируй", U"сканирование",
                         U"сканировать", U"просканировать", U"поиск"});
}

bool saveRequested(const RussianText &text) {
    return hasAny(text, {U"сохрани", U"сохранить", U"сохранение"});
}

enum class ActionCue {
    On,
    Off,
    Read,
    Set,
    Increase,
    Decrease,
    Scan,
    Save,
    Policy,
    RoomEdit,
    AssignRoom,
    AddDevice,
    Delete,
    Conflicting
};

std::optional<ActionCue> actionCue(const RussianText &text) {
    const auto has = [&](auto predicate) {
        return std::any_of(text.words.begin(), text.words.end(),
                           [&](const auto &word) {
                               return !word.quoted && predicate(word.text);
                           });
    };
    const bool on = has(turnOn);
    const bool off = has(turnOff);
    const bool brighter = has(increase);
    const bool dimmer = has(decrease);
    if (on + off + brighter + dimmer > 1)
        return ActionCue::Conflicting;
    if (saveRequested(text))
        return ActionCue::Save;
    if (scanRequested(text))
        return ActionCue::Scan;
    if (on)
        return ActionCue::On;
    if (off)
        return ActionCue::Off;
    if (hasAny(text, {U"удали", U"удалить"}))
        return ActionCue::Delete;
    if (hasAny(text, {U"назначь", U"назначить", U"перемести", U"перенеси",
                      U"привяжи", U"переместить"}))
        return ActionCue::AssignRoom;
    if (has(roomNoun) &&
        hasAny(text, {U"создай", U"создать", U"добавь", U"добавить",
                      U"переименуй", U"переименовать", U"обнови", U"обновить"}))
        return ActionCue::RoomEdit;
    if ((hasAny(text, {U"добавь", U"добавить", U"подключи", U"подключить",
                       U"обнаружь"}) ||
         (hasAny(text, {U"найди", U"найти"}) &&
          hasAny(text, {U"новое", U"новый", U"новую", U"новые"}))) &&
        hasAny(text, {U"устройство", U"устройства", U"датчик", U"датчики",
                      U"лампу", U"розетку"}))
        return ActionCue::AddDevice;
    if (hasAny(text, {U"уточняй", U"спрашивай", U"отклоняй"}) ||
        (has(setValue) && text.has(U"групповой")))
        return ActionCue::Policy;
    if (hasAny(text, {U"покажи", U"скажи", U"узнай", U"проверь", U"какая",
                      U"какой", U"какое", U"который", U"сколько", U"ли"}))
        return ActionCue::Read;
    if (brighter)
        return ActionCue::Increase;
    if (dimmer)
        return ActionCue::Decrease;
    if (has(setValue))
        return ActionCue::Set;
    return std::nullopt;
}

bool matchesActionCue(FastIntent intent, ActionCue cue) {
    switch (cue) {
    case ActionCue::On:
        return intent == FastIntent::TurnOn;
    case ActionCue::Off:
        return intent == FastIntent::TurnOff;
    case ActionCue::Read:
        return isRead(intent);
    case ActionCue::Set:
        return intent == FastIntent::SetBrightness ||
               intent == FastIntent::SetColor ||
               intent == FastIntent::SetAmbiguityPolicy;
    case ActionCue::Increase:
        return intent == FastIntent::IncreaseBrightness;
    case ActionCue::Decrease:
        return intent == FastIntent::DecreaseBrightness;
    case ActionCue::Scan:
        return intent == FastIntent::Scan;
    case ActionCue::Save:
        return intent == FastIntent::Save;
    case ActionCue::Policy:
        return intent == FastIntent::SetAmbiguityPolicy;
    case ActionCue::RoomEdit:
        return intent == FastIntent::AddOrUpdateRoom;
    case ActionCue::AssignRoom:
        return intent == FastIntent::AssignDeviceRoom;
    case ActionCue::AddDevice:
        return intent == FastIntent::AddDevice;
    case ActionCue::Delete:
    case ActionCue::Conflicting:
        return false;
    }
    return false;
}

bool prepareOperation(FastIntent intent, const RussianText &text,
                      PendingClarification &request) {
    const auto has = [&](bool (*predicate)(std::u32string_view)) {
        return std::any_of(text.words.begin(), text.words.end(),
                           [&](const auto &word) {
                               return !word.quoted && predicate(word.text);
                           });
    };
    if (isRead(intent)) {
        constexpr const char *abilities[] = {
            "",         "on_off",  "brightness", "color", "temperature",
            "humidity", "contact", "battery",    "power"};
        request.purpose = Purpose::ReadStatus;
        request.ability_id =
            abilities[static_cast<int>(intent) -
                      static_cast<int>(FastIntent::ReadStatus)];
        return !has(turnOn) && !has(turnOff) && !has(setValue) &&
               !has(increase) && !has(decrease);
    }
    switch (intent) {
    case FastIntent::TurnOn:
    case FastIntent::TurnOff:
        request.ability_id = "on_off";
        request.arguments = {intent == FastIntent::TurnOn};
        return intent == FastIntent::TurnOn ? has(turnOn) : has(turnOff);
    case FastIntent::SetBrightness:
        request.ability_id = "brightness";
        return has(setValue) ||
               (text.has(U"яркость") &&
                !hasAny(text, {U"какая", U"сколько", U"покажи", U"скажи"}));
    case FastIntent::IncreaseBrightness:
    case FastIntent::DecreaseBrightness:
        request.ability_id = "brightness";
        if (text.has(U"до"))
            return false;
        return intent == FastIntent::IncreaseBrightness ? has(increase)
                                                        : has(decrease);
    case FastIntent::SetColor:
        request.ability_id = "color";
        return has(setValue) ||
               (text.has(U"цвет") &&
                !hasAny(text, {U"какой", U"покажи", U"скажи"}));
    case FastIntent::AssignDeviceRoom:
        request.purpose = Purpose::AssignDeviceRoom;
        return hasAny(text, {U"назначь", U"назначить", U"перемести",
                             U"перенеси", U"привяжи", U"переместить"});
    default:
        return false;
    }
}

bool descriptiveWord(std::u32string_view word) {
    return scopeWord(word) || deviceKind(word) != DeviceKind::Unspecified ||
           roomNoun(word) || isPercent(word) || turnOn(word) || turnOff(word) ||
           setValue(word) || increase(word) || decrease(word) ||
           oneOf(word,
                 {U"в",           U"во",          U"на",          U"по",
                  U"из",          U"к",           U"у",           U"для",
                  U"до",          U"дома",        U"доме",        U"дому",
                  U"дом",         U"комнатах",    U"пожалуйста",  U"мне",
                  U"чуть",        U"немного",     U"устройство",  U"устройства",
                  U"устройств",   U"лампочку",    U"яркость",     U"яркости",
                  U"процентах",   U"цвет",        U"цвета",       U"состояние",
                  U"статус",      U"сводку",      U"покажи",      U"проверь",
                  U"скажи",       U"узнай",       U"какой",       U"какая",
                  U"какое",       U"сколько",     U"ли",          U"горит",
                  U"работает",    U"включен",     U"включена",    U"выключен",
                  U"выключена",   U"датчик",      U"датчика",     U"датчики",
                  U"температура", U"температуру", U"влажность",   U"контакт",
                  U"дверь",       U"открыта",     U"закрыта",     U"заряд",
                  U"батареи",     U"мощность",    U"потребление", U"назначь",
                  U"назначить",   U"перемести",   U"перенеси",    U"привяжи",
                  U"переместить", U"заряда",      U"текущий",     U"текущая",
                  U"текущее",     U"цветом"});
}

std::optional<ActionList> deviceRequest(FastIntent intent,
                                        const RussianText &text,
                                        const HomeContextSnapshot &context) {
    PendingClarification request;
    if (!prepareOperation(intent, text, request))
        return std::nullopt;
    auto rooms = roomsIn(text, context);
    auto devices = devicesIn(text, context, rooms, request);
    if (rooms.match.quality && devices.match.quality &&
        overlaps(rooms.match.span, devices.match.span))
        rooms = {};
    if (rooms.separate_mentions || devices.separate_mentions)
        return std::nullopt;
    if (rooms.ids.size() == 1)
        request.room_id = rooms.ids.front();

    DeviceKind kind = DeviceKind::Unspecified;
    std::optional<int> number;
    std::optional<Color> color;
    const auto matched = [&](std::size_t i) {
        return (i >= rooms.match.span.begin && i < rooms.match.span.end) ||
               (i >= devices.match.span.begin && i < devices.match.span.end);
    };
    for (std::size_t i = 0; i < text.words.size(); ++i) {
        if (matched(i))
            continue;
        const auto &word = text.words[i].text;
        if (request.purpose == Purpose::Operation &&
            request.ability_id == "brightness") {
            if (const auto value = spokenNumber(text, i)) {
                if (number || matched(value->end - 1))
                    return std::nullopt;
                number = value->value;
                i = value->end - 1;
                continue;
            }
        }
        if (intent == FastIntent::SetColor) {
            if (const auto rgb = spokenColor(word)) {
                if (color)
                    return std::nullopt;
                color = rgb;
                continue;
            }
        }
        if (!descriptiveWord(word))
            return std::nullopt;
        if (deviceKind(word) != DeviceKind::Unspecified)
            kind = deviceKind(word);
        request.group = request.group || scopeWord(word);
    }

    if (intent == FastIntent::IncreaseBrightness ||
        intent == FastIntent::DecreaseBrightness) {
        const auto step = number.value_or(10);
        if (step < 0 || step > 100)
            return reject(
                "Изменение яркости должно быть от нуля до ста процентов.");
        request.brightness_delta =
            intent == FastIntent::IncreaseBrightness ? step : -step;
    } else if (number) {
        request.arguments = {*number};
    } else if (color) {
        request.arguments = {*color};
    }
    if (request.purpose == Purpose::Operation)
        request.operation_id = request.ability_id + ".set";

    if (devices.ids.empty()) {
        for (const auto &device : context.devices) {
            if (eligible(device,
                         request.purpose == Purpose::AssignDeviceRoom
                             ? std::string_view{}
                             : request.room_id,
                         request.ability_id) &&
                isKind(device, kind) &&
                (rooms.ids.size() < 2 ||
                 request.purpose == Purpose::AssignDeviceRoom ||
                 std::find(rooms.ids.begin(), rooms.ids.end(),
                           device.room_id) != rooms.ids.end()))
                devices.ids.push_back(device.id);
        }
        const bool plural_power_target =
            (intent == FastIntent::TurnOn || intent == FastIntent::TurnOff) &&
            hasAny(text, {U"лампы", U"светильники", U"розетки", U"устройства"});
        request.group =
            request.group || plural_power_target || text.has(U"сводку") ||
            (intent == FastIntent::ReadStatus &&
             (!rooms.ids.empty() || hasAny(text, {U"дома", U"доме", U"дом"})));
    } else {
        const auto unfiltered = devices.ids.size();
        auto &ids = devices.ids;
        ids.erase(std::remove_if(ids.begin(), ids.end(),
                                 [&](const auto id) {
                                     return !eligible(*findDevice(context, id),
                                                      {}, request.ability_id);
                                 }),
                  ids.end());
        if (unfiltered && ids.empty())
            return reject("Устройство не поддерживает эту операцию.");
    }
    if (devices.ids.empty())
        return reject("В этой области нет подходящих устройств.");

    if (request.purpose == Purpose::AssignDeviceRoom)
        request.group = false;
    if (devices.ids.size() == 1 && !request.group)
        request.device_id = devices.ids.front();
    else
        request.candidate_device_ids = std::move(devices.ids);
    if (rooms.ids.size() > 1) {
        request.kind = Kind::TargetRoom;
        request.candidate_room_ids = std::move(rooms.ids);
        return proposeClarification(std::move(request));
    }
    return completeRequest(std::move(request), context);
}

} // namespace

bool isRequestVerb(std::u32string_view word) {
    return turnOn(word) || turnOff(word) || setValue(word) ||
           oneOf(word, {U"сканируй",      U"сканировать", U"просканируй",
                        U"сохрани",       U"сохранить",   U"создай",
                        U"создать",       U"добавь",      U"добавить",
                        U"назначь",       U"назначить",   U"переименуй",
                        U"переименовать", U"перемести",   U"перенеси",
                        U"удали",         U"удалить",     U"покажи",
                        U"скажи",         U"узнай",       U"проверь",
                        U"уточняй",       U"спрашивай",   U"отклоняй",
                        U"настрой"});
}

bool requiresFallback(const RussianText &text) {
    if (text.semicolon ||
        hasAny(text, {U"и", U"затем", U"потом", U"одновременно", U"или",
                      U"если", U"когда", U"через", U"после", U"не"}))
        return true;
    return std::count_if(text.words.begin(), text.words.end(),
                         [](const auto &item) {
                             return !item.quoted && isRequestVerb(item.text);
                         }) > 1;
}

bool canSubstitute(const RussianText &request, const RussianText &reference,
                   const HomeContextSnapshot &context,
                   std::optional<FastIntent> intent) {
    if (requiresFallback(request) || requiresFallback(reference))
        return false;
    if (const auto cue = actionCue(request)) {
        if (cue == ActionCue::Conflicting ||
            (intent ? !matchesActionCue(*intent, *cue)
                    : cue != actionCue(reference)))
            return false;
    }
    if ((intent == FastIntent::IncreaseBrightness ||
         intent == FastIntent::DecreaseBrightness) &&
        (request.has(U"до") || reference.has(U"до")))
        return false;
    PendingClarification unresolved;
    const auto request_rooms = roomsIn(request, context);
    const auto reference_rooms = roomsIn(reference, context);
    if (request_rooms.separate_mentions || reference_rooms.separate_mentions ||
        request_rooms.ids != reference_rooms.ids)
        return false;
    const auto request_devices =
        devicesIn(request, context, request_rooms, unresolved);
    const auto reference_devices =
        devicesIn(reference, context, reference_rooms, unresolved);
    if (request_devices.separate_mentions ||
        reference_devices.separate_mentions ||
        request_devices.ids != reference_devices.ids)
        return false;

    struct Slots {
        std::vector<int> numbers;
        std::vector<Color> colors;
        std::vector<std::u32string> quoted;
        std::vector<std::u32string> unknown_scopes;
        DeviceKind device = DeviceKind::Unspecified;
        bool group = false;
        bool home = false;
        bool decimal = false;
    };
    const auto slots = [&](const RussianText &text, WordSpan room,
                           WordSpan device) {
        Slots result;
        const auto covered = [&](std::size_t index) {
            return (room.begin <= index && index < room.end) ||
                   (device.begin <= index && index < device.end);
        };
        for (std::size_t i = 0; i < text.words.size(); ++i) {
            if (covered(i))
                continue;
            const auto &word = text.words[i];
            if (word.quoted)
                result.quoted.push_back(word.text);
            if (const auto number = spokenNumber(text, i)) {
                result.numbers.push_back(number->value);
                i = number->end - 1;
                continue;
            }
            if (const auto color = spokenColor(word.text))
                result.colors.push_back(*color);
            if (const auto kind = deviceKind(word.text);
                kind != DeviceKind::Unspecified)
                result.device = kind;
            result.group = result.group || scopeWord(word.text);
            if (intent == FastIntent::TurnOn || intent == FastIntent::TurnOff)
                result.group = result.group ||
                               oneOf(word.text, {U"лампы", U"светильники",
                                                 U"розетки", U"устройства"});
            result.home = result.home ||
                          oneOf(word.text, {U"дом", U"доме", U"дома", U"дому"});
            result.decimal =
                result.decimal ||
                std::any_of(word.text.begin(), word.text.end(),
                            [](char32_t c) { return c >= U'0' && c <= U'9'; });
            if (oneOf(word.text, {U"в", U"во", U"на", U"для", U"по", U"из",
                                  U"у", U"к", U"до"}) &&
                i + 1 < text.words.size() && !covered(i + 1) &&
                !spokenNumber(text, i + 1) &&
                !oneOf(text.words[i + 1].text,
                       {U"дом", U"доме", U"дома", U"дому"})) {
                result.unknown_scopes.push_back(text.words[i + 1].text);
            }
        }
        if (result.numbers.empty() &&
            (intent == FastIntent::IncreaseBrightness ||
             intent == FastIntent::DecreaseBrightness))
            result.numbers.push_back(10);
        return result;
    };
    const auto a =
        slots(request, request_rooms.match.span, request_devices.match.span);
    const auto b = slots(reference, reference_rooms.match.span,
                         reference_devices.match.span);
    return !a.decimal && !b.decimal && a.numbers == b.numbers &&
           a.colors == b.colors && a.quoted == b.quoted &&
           a.unknown_scopes == b.unknown_scopes && a.device == b.device &&
           a.group == b.group && a.home == b.home;
}

std::optional<ActionList>
extractFastActions(FastIntent intent, const RussianText &text,
                   const HomeContextSnapshot &context) {
    if (const auto cue = actionCue(text);
        cue && !matchesActionCue(intent, *cue))
        return std::nullopt;
    switch (intent) {
    case FastIntent::Scan:
        if (scanRequested(text) || text.has(U"найди"))
            return ActionList{SystemAction{SystemAction::Kind::Scan}};
        return std::nullopt;
    case FastIntent::Save:
        if (saveRequested(text))
            return ActionList{SystemAction{SystemAction::Kind::Save}};
        return std::nullopt;
    case FastIntent::SetAmbiguityPolicy:
        if (hasAny(text, {U"уточняй", U"спрашивай", U"уточнение", U"уточнять"}))
            return ActionList{
                SetAmbiguityPolicyAction{AmbiguityPolicy::Clarify}};
        if (hasAny(text,
                   {U"групповой", U"группа", U"группе", U"всем", U"группой"}))
            return ActionList{
                SetAmbiguityPolicyAction{AmbiguityPolicy::ApplyToGroup}};
        if (hasAny(text, {U"отклоняй", U"отклонять", U"отказ"}))
            return ActionList{
                SetAmbiguityPolicyAction{AmbiguityPolicy::Reject}};
        return std::nullopt;
    case FastIntent::AddOrUpdateRoom:
        return roomEdit(text, context);
    case FastIntent::AddDevice:
        return addDevice(text, context);
    default:
        return deviceRequest(intent, text, context);
    }
}

} // namespace smart_home::nlu::detail
