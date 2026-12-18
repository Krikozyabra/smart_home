#include "GrammarBuilder.h"

#include "ActionJson.h"
#include "Clarification.h"
#include "drivers/CapabilityCatalog.h"
#include "nlu/ActionPlan.h"

#include <json-c/json.h>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <utility>

namespace smart_home::nlu::detail {
namespace {

using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;
using Kind = PendingClarification::Kind;
using Purpose = PendingClarification::Purpose;

std::string jsonString(std::string_view text) {
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw std::length_error("NLU JSON string is too long.");
    const Json value(json_object_new_string_len(text.empty() ? "" : text.data(),
                                                static_cast<int>(text.size())),
                     json_object_put);
    if (!value)
        throw std::bad_alloc();
    return json_object_to_json_string_ext(
        value.get(), JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE);
}

std::string literal(std::string_view text) {
    // The GBNF terminal is a quoted string containing the serialized JSON.
    std::string result = "\"";
    for (const auto c : text) {
        if (c == '"' || c == '\\')
            result += '\\';
        result += c;
    }
    return result + '"';
}

std::string keyRule(std::string_view name, std::string_view rule) {
    return literal(jsonString(name)) + " ws \":\" ws " + std::string(rule);
}

std::string fieldRule(std::string_view name, std::string_view rule) {
    return " ws \",\" ws " + keyRule(name, rule);
}

std::string actionRule(std::string_view action,
                       const std::string &fields = {}) {
    return R"("{" ws "\"action\"" ws ":" ws )" + literal(jsonString(action)) +
           fields + R"( ws "}")";
}

void appendItem(std::string &items, std::string_view item,
                std::string_view delimiter = ",") {
    if (!items.empty())
        items += delimiter;
    items += item;
}

using ArgumentType = actions::ArgumentType;

const char *serviceType(ArgumentType type) {
    switch (type) {
    case ArgumentType::String:
        return "text";
    case ArgumentType::Integer:
        return "integer";
    case ArgumentType::Boolean:
        return "boolean";
    }
    throw std::logic_error("Invalid NLU service argument type.");
}

std::string serviceArguments(std::string &rules,
                             const actions::ActionDescriptor &service,
                             const std::string &rule) {
    if (service.arguments.empty())
        return R"("{" ws "}")";

    const auto tail = [&](std::size_t index) -> std::string {
        return index < service.arguments.size()
                   ? " " + rule + "-tail-" + std::to_string(index)
                   : "";
    };

    // The first key has no comma. Leading optional keys can each start
    // the object, up to and including the first required key.
    std::string first;
    bool required = false;
    for (std::size_t i = 0; i < service.arguments.size() && !required; ++i) {
        const auto &argument = service.arguments[i];
        appendItem(first, keyRule(argument.name, serviceType(argument.type)) +
                              tail(i + 1),
                   " | ");
        required = argument.required;
    }
    // All following keys carry their comma. Sharing suffix rules keeps
    // grammar size linear even when every key is optional.
    for (std::size_t i = 1; i < service.arguments.size(); ++i) {
        const auto &argument = service.arguments[i];
        const auto field = fieldRule(argument.name, serviceType(argument.type));
        rules += tail(i).substr(1) + " ::= ";
        rules += argument.required ? field : '(' + field + ")?";
        rules += tail(i + 1) + '\n';
    }
    return "\"{\" ws (" + first + (required ? ")" : ")?") + " ws \"}\"";
}

template <class Ids, class Serialize>
std::string alternatives(const Ids &ids, Serialize serialize) {
    std::string items;
    for (const auto &id : ids)
        appendItem(items, literal(serialize(id)), " | ");
    return items;
}

std::string jsonValue(const Value &value) {
    if (const auto *v = std::get_if<bool>(&value))
        return *v ? "true" : "false";
    if (const auto *v = std::get_if<int>(&value))
        return std::to_string(*v);
    if (const auto *v = std::get_if<double>(&value)) {
        if (std::isfinite(*v)) {
            const Json real(json_object_new_double(*v), json_object_put);
            if (!real)
                throw std::bad_alloc();
            return json_object_to_json_string_ext(real.get(),
                                                  JSON_C_TO_STRING_PLAIN);
        }
        return "null";
    }
    if (const auto *v = std::get_if<Color>(&value))
        return '[' + std::to_string(v->red) + ',' + std::to_string(v->green) +
               ',' + std::to_string(v->blue) + ']';
    if (const auto *v = std::get_if<std::string>(&value))
        return validName(*v) ? promptString(*v) : "null";
    return "null";
}

struct InvalidAction {};

class Object {
  public:
    explicit Object(json_object *object) : object_(object) {
        if (!json_object_is_type(object, json_type_object))
            throw InvalidAction{};
    }

    json_object *field(const char *key, bool required = true) {
        json_object *value = nullptr;
        if (json_object_object_get_ex(object_, key, &value))
            ++read_;
        else if (required)
            throw InvalidAction{};
        return value;
    }

    void finish() const {
        if (read_ != json_object_object_length(object_))
            throw InvalidAction{};
    }

  private:
    json_object *object_;
    int read_ = 0;
};

std::string stringValue(json_object *value) {
    if (!json_object_is_type(value, json_type_string))
        throw InvalidAction{};
    return {json_object_get_string(value),
            static_cast<std::size_t>(json_object_get_string_len(value))};
}

std::int64_t integerValue(json_object *value) {
    if (!json_object_is_type(value, json_type_int) ||
        json_object_get_uint64(value) >
            static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max()))
        throw InvalidAction{};
    return json_object_get_int64(value);
}

int intValue(json_object *value) {
    const auto number = integerValue(value);
    if (number < std::numeric_limits<int>::min() ||
        number > std::numeric_limits<int>::max())
        throw InvalidAction{};
    return static_cast<int>(number);
}

std::uint8_t channel(json_object *value) {
    const auto component = integerValue(value);
    if (component < 0 || component > 255)
        throw InvalidAction{};
    return static_cast<std::uint8_t>(component);
}

Value argument(json_object *value) {
    if (json_object_is_type(value, json_type_boolean))
        return json_object_get_boolean(value) != 0;
    if (json_object_is_type(value, json_type_int))
        return intValue(value);
    if (json_object_is_type(value, json_type_double) &&
        std::isfinite(json_object_get_double(value)))
        return json_object_get_double(value);
    if (json_object_is_type(value, json_type_array) &&
        json_object_array_length(value) == 3)
        return Color{channel(json_object_array_get_idx(value, 0)),
                     channel(json_object_array_get_idx(value, 1)),
                     channel(json_object_array_get_idx(value, 2))};
    throw InvalidAction{};
}

Value serviceArgument(json_object *value) {
    if (json_object_is_type(value, json_type_boolean))
        return json_object_get_boolean(value) != 0;
    if (json_object_is_type(value, json_type_int))
        return intValue(value);
    auto text = stringValue(value);
    if (!validName(text))
        throw InvalidAction{};
    return text;
}

ServiceAction parseService(Object &object) {
    auto id = stringValue(object.field("id"));
    auto *arguments = object.field("arguments");
    if (!validName(id) || !json_object_is_type(arguments, json_type_object))
        throw InvalidAction{};
    ServiceAction action{std::move(id), {}};
    json_object_object_foreach(arguments, name, value) {
        if (!validName(name))
            throw InvalidAction{};
        action.arguments.emplace(name, serviceArgument(value));
    }
    return action;
}

template <class Read> auto arrayValues(json_object *value, Read read) {
    if (!json_object_is_type(value, json_type_array))
        throw InvalidAction{};
    std::vector<decltype(read(value))> items;
    const auto size = json_object_array_length(value);
    items.reserve(size);
    for (std::size_t i = 0; i < size; ++i)
        items.push_back(read(json_object_array_get_idx(value, i)));
    return items;
}

template <class Read>
auto optionalValue(json_object *value, Read read)
    -> std::optional<decltype(read(value))> {
    if (value)
        return read(value);
    return std::nullopt;
}

template <class Enum>
Enum enumValue(
    const std::string &value,
    std::initializer_list<std::pair<std::string_view, Enum>> choices) {
    for (const auto &choice : choices)
        if (choice.first == value)
            return choice.second;
    throw InvalidAction{};
}

ClarifyAction parseClarify(Object &object) {
    PendingClarification pending;
    pending.kind = enumValue<Kind>(stringValue(object.field("kind")),
                                   {{"device", Kind::TargetDevice},
                                    {"room", Kind::TargetRoom},
                                    {"value", Kind::OperationValue}});
    pending.purpose =
        enumValue<Purpose>(stringValue(object.field("purpose")),
                           {{"operation", Purpose::Operation},
                            {"read", Purpose::ReadStatus},
                            {"assign", Purpose::AssignDeviceRoom},
                            {"add_device", Purpose::AddDeviceRequest},
                            {"room", Purpose::AddOrUpdateRoom}});
    if (auto *value = object.field("ability_id", false))
        pending.ability_id = stringValue(value);
    if (auto *value = object.field("operation_id", false))
        pending.operation_id = stringValue(value);
    if (auto *value = object.field("arguments", false))
        pending.arguments = arrayValues(value, argument);
    pending.device_id =
        optionalValue(object.field("device_id", false), integerValue);
    if (auto *value = object.field("room_id", false))
        pending.room_id = stringValue(value);
    if (auto *value = object.field("device_ids", false))
        pending.candidate_device_ids = arrayValues(value, integerValue);
    if (auto *value = object.field("room_ids", false))
        pending.candidate_room_ids = arrayValues(value, stringValue);
    pending.name = optionalValue(object.field("name", false), stringValue);
    pending.brightness_delta =
        optionalValue(object.field("brightness_delta", false), intValue);
    if (auto *value = object.field("group", false)) {
        if (!json_object_is_type(value, json_type_boolean))
            throw InvalidAction{};
        pending.group = json_object_get_boolean(value) != 0;
    }
    return {"", std::move(pending)};
}

NluAction readAction(Object &object) {
    const auto action = stringValue(object.field("action"));
    if (action == "service")
        return parseService(object);
    if (action == "device")
        return DeviceOperationAction{
            integerValue(object.field("device_id")),
            stringValue(object.field("operation_id")),
            arrayValues(object.field("arguments"), argument)};
    if (action == "group")
        return GroupOperationAction{
            stringValue(object.field("room_id")),
            stringValue(object.field("ability_id")),
            stringValue(object.field("operation_id")),
            arrayValues(object.field("arguments"), argument)};
    if (action == "read")
        return ReadStatusAction{
            optionalValue(object.field("device_id"), integerValue),
            stringValue(object.field("room_id")),
            stringValue(object.field("ability_id"))};
    if (action == "scan" || action == "save")
        return SystemAction{action == "scan" ? SystemAction::Kind::Scan
                                             : SystemAction::Kind::Save};
    if (action == "policy")
        return SetAmbiguityPolicyAction{enumValue<AmbiguityPolicy>(
            stringValue(object.field("policy")),
            {{"clarify", AmbiguityPolicy::Clarify},
             {"group", AmbiguityPolicy::ApplyToGroup},
             {"reject", AmbiguityPolicy::Reject}})};
    if (action == "room")
        return AddOrUpdateRoomAction{stringValue(object.field("room_id")),
                                     stringValue(object.field("name"))};
    if (action == "assign")
        return AssignDeviceRoomAction{integerValue(object.field("device_id")),
                                      stringValue(object.field("room_id"))};
    if (action == "add_device")
        return AddDeviceRequestAction{
            optionalValue(object.field("preferred_room_id"), stringValue),
            optionalValue(object.field("preferred_name"), stringValue)};
    if (action == "clarify")
        return parseClarify(object);
    if (action == "reject")
        return RejectAction{stringValue(object.field("reason"))};
    throw InvalidAction{};
}

ActionList parseActions(std::string_view output) {
    const auto root = actions::detail::parseActionJson(output);
    if (!root)
        throw InvalidAction{};
    return arrayValues(root.get(), [](auto *value) {
        Object object(value);
        auto action = readAction(object);
        object.finish();
        return action;
    });
}

} // namespace

std::string buildGrammar(const HomeContextSnapshot &context,
                         const actions::ActionCatalog &services) {
    std::set<DeviceId> devices;
    std::set<std::string_view> rooms, abilities, operations;
    for (const auto &room : context.rooms)
        if (validName(room.id))
            rooms.insert(room.id);
    for (const auto &device : context.devices) {
        if (device.id < 0)
            continue;
        devices.insert(device.id);
        for (const auto &ability : device.ability_ids) {
            if (const auto *entry = CapabilityCatalog::find(ability)) {
                abilities.insert(ability);
                for (const auto &operation : entry->descriptor.getOperations())
                    operations.insert(operation.getId());
            }
        }
    }

    std::string grammar =
        R"GBNF(root ::= ws "[" ws (action (ws "," ws action)* | clarify | reject) ws "]"
ws ::= [ \t\r\n]{0,4}
text ::= "\"" ([^"\\\x7F\x00-\x1F] | "\\" (["\\/bfnrt] | "u" [0-9a-fA-F]{4}))+ "\""
null ::= "null"
boolean ::= "true" | "false"
integer ::= "-"? ("0" | [1-9] [0-9]{0,9})
number ::= integer ("." [0-9]+)? ([eE] [+-]? [0-9]+)?
byte ::= "0" | [1-9] [0-9]{0,2}
rgb ::= "[" ws byte ws "," ws byte ws "," ws byte ws "]"
args ::= "[" ws (number | boolean | rgb)? ws "]"
policy ::= "\"clarify\"" | "\"group\"" | "\"reject\""
kind ::= "\"device\"" | "\"room\"" | "\"value\""
purpose ::= "\"operation\"" | "\"read\"" | "\"assign\"" | "\"add_device\"" | "\"room\""
)GBNF";
    grammar += "room-scope ::= " + literal("\"\"");
    if (!rooms.empty())
        grammar += " | room-id";
    grammar += "\nread-ability ::= " + literal("\"\"");
    if (!abilities.empty())
        grammar += " | ability-id";
    grammar += '\n';
    if (!devices.empty()) {
        grammar +=
            "device-id ::= " +
            alternatives(devices, [](auto id) { return std::to_string(id); }) +
            '\n';
        grammar += "devices ::= \"[\" ws device-id (ws \",\" ws device-id)* ws "
                   "\"]\"\n";
    }
    if (!rooms.empty()) {
        grammar += "room-id ::= " + alternatives(rooms, jsonString) + '\n';
        grammar +=
            "rooms ::= \"[\" ws room-id (ws \",\" ws room-id)* ws \"]\"\n";
    }
    if (!abilities.empty())
        grammar +=
            "ability-id ::= " + alternatives(abilities, jsonString) + '\n';
    if (!operations.empty())
        grammar +=
            "operation-id ::= " + alternatives(operations, jsonString) + '\n';

    grammar +=
        "action ::= " + actionRule("scan") + " | " + actionRule("save") +
        " | " + actionRule("policy", fieldRule("policy", "policy")) + " | " +
        actionRule("room",
                   fieldRule("room_id", "text") + fieldRule("name", "text")) +
        " | " +
        actionRule("add_device",
                   fieldRule("preferred_room_id",
                             rooms.empty() ? "null" : "(null | room-id)") +
                       fieldRule("preferred_name", "(null | text)"));
    if (!devices.empty()) {
        grammar +=
            " | " +
            actionRule("read", fieldRule("device_id", "(null | device-id)") +
                                   fieldRule("room_id", "room-scope") +
                                   fieldRule("ability_id", "read-ability"));
        if (!rooms.empty())
            grammar += " | " + actionRule("assign",
                                          fieldRule("device_id", "device-id") +
                                              fieldRule("room_id", "room-id"));
    }
    if (!operations.empty()) {
        const auto fields = fieldRule("operation_id", "operation-id") +
                            fieldRule("arguments", "args");
        grammar +=
            " | " +
            actionRule("device", fieldRule("device_id", "device-id") + fields) +
            " | " +
            actionRule("group", fieldRule("room_id", "room-scope") +
                                    fieldRule("ability_id", "ability-id") +
                                    fields);
    }

    std::string service_rules;
    std::size_t service_index = 0;
    for (const auto &service : services.entries()) {
        const auto rule = "service-" + std::to_string(service_index++);
        grammar += " | " + rule;
        const auto arguments = serviceArguments(service_rules, service, rule);
        service_rules += rule + " ::= " +
                         actionRule(
                             "service",
                             fieldRule("id", literal(jsonString(service.id))) +
                                 fieldRule("arguments", arguments)) +
                         '\n';
    }
    grammar += '\n' + service_rules;

    std::string clarify =
        fieldRule("kind", "kind") + fieldRule("purpose", "purpose");
    const auto optional = [&](std::string_view name, std::string_view rule) {
        clarify += " (" + fieldRule(name, rule) + ")?";
    };
    optional("ability_id", "read-ability");
    if (!operations.empty()) {
        optional("operation_id", "operation-id");
        optional("arguments", "args");
    }
    if (!devices.empty())
        optional("device_id", "device-id");
    optional("room_id", "room-scope");
    if (!devices.empty())
        optional("device_ids", "devices");
    if (!rooms.empty())
        optional("room_ids", "rooms");
    optional("name", "text");
    optional("brightness_delta", "integer");
    optional("group", "boolean");
    grammar += "clarify ::= " + actionRule("clarify", clarify);
    grammar +=
        "\nreject ::= " + actionRule("reject", fieldRule("reason", "text")) +
        '\n';
    return grammar;
}

std::string promptString(std::string_view text) {
    const auto quoted = jsonString(text);
    std::string safe;
    safe.reserve(quoted.size());
    for (const char c : quoted) {
        if (c == '<')
            safe += "\\u003c";
        else if (c == '[')
            safe += "\\u005b";
        else
            safe += c;
    }
    return safe;
}

std::string topologyJson(const HomeContextSnapshot &context) {
    std::string rooms, devices;
    for (const auto &room : context.rooms)
        if (validName(room.id))
            appendItem(rooms, '[' + promptString(room.id) + ',' +
                                  promptString(validName(room.name) ? room.name
                                                                    : room.id) +
                                  ']');
    for (const auto &device : context.devices) {
        if (device.id < 0)
            continue;
        std::string abilities;
        for (const auto &ability : device.ability_ids)
            if (CapabilityCatalog::find(ability))
                appendItem(abilities, promptString(ability));
        appendItem(
            devices,
            '[' + std::to_string(device.id) + ',' +
                promptString(validName(device.name) ? device.name : "") + ',' +
                promptString(findRoom(context, device.room_id) ? device.room_id
                                                               : "") +
                ",[" + abilities + "]]");
    }
    return "Rooms [id,name]=[" + rooms +
           "]; Devices [id,name,room,abilities]=[" + devices + ']';
}

std::string serviceCatalogJson(const actions::ActionCatalog &services) {
    if (services.entries().empty())
        return {};
    std::string catalog;
    for (const auto &service : services.entries()) {
        std::string examples, arguments;
        for (const auto &example : service.examples)
            appendItem(examples, promptString(example));
        for (const auto &argument : service.arguments)
            appendItem(arguments,
                       '[' + promptString(argument.name) + ',' +
                           promptString(serviceType(argument.type)) + ',' +
                           (argument.required ? "true" : "false") + ']');
        appendItem(catalog,
                   '[' + promptString(service.id) + ',' +
                       promptString(service.description) + ",[" + examples +
                       "],[" + arguments + "]]");
    }
    return "\nUse service as {\"action\":\"service\",\"id\":\"...\","
           "\"arguments\":{...}}. For a service without arguments use {}. "
           "text means a JSON string.\n"
           "Services [id,description,examples,arguments [name,type,required]]=[" +
           catalog + ']';
}
std::string stateJson(const HomeContextSnapshot &context) {
    std::string devices;
    for (const auto &device : context.devices) {
        if (device.id < 0)
            continue;
        std::map<std::string_view, const Value *> properties;
        for (const auto &ability : device.ability_ids) {
            if (const auto *entry = CapabilityCatalog::find(ability)) {
                const auto property = device.properties.find(entry->key());
                if (property != device.properties.end() &&
                    entry->accepts(property->second))
                    properties[ability] = &property->second;
            }
        }
        std::string fields;
        for (const auto &[ability, value] : properties)
            appendItem(fields, promptString(ability) + ':' + jsonValue(*value));
        if (!fields.empty())
            appendItem(devices,
                       '[' + std::to_string(device.id) + ",{" + fields + "}]");
    }
    return '[' + devices + ']';
}

ActionList decodeActions(std::string_view output) {
    try {
        return parseActions(output);
    } catch (const InvalidAction &) {
        return reject("Не удалось получить полный план действий.");
    }
}

} // namespace smart_home::nlu::detail

namespace smart_home::nlu {

std::vector<NluAction> decodeActionPlan(std::string_view json) {
    try {
        auto plan = detail::parseActions(json);
        if (!plan.empty() &&
            std::none_of(plan.begin(), plan.end(), detail::isDialogueAction))
            return plan;
    } catch (const detail::InvalidAction &) {
        // Both entry points use the same format checks.
    }
    throw std::invalid_argument("Invalid NLU action plan JSON.");
}

} // namespace smart_home::nlu
