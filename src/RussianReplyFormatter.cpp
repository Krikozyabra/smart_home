#include "RussianReplyFormatter.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <stdexcept>
#include <type_traits>

namespace smart_home::runtime {
namespace {
constexpr std::string_view ones[] = {
    "ноль",       "один",        "два",        "три",          "четыре",
    "пять",       "шесть",       "семь",       "восемь",       "девять",
    "десять",     "одиннадцать", "двенадцать", "тринадцать",   "четырнадцать",
    "пятнадцать", "шестнадцать", "семнадцать", "восемнадцать", "девятнадцать"};
constexpr std::string_view tens[] = {
    "",          "",           "двадцать",  "тридцать",    "сорок",
    "пятьдесят", "шестьдесят", "семьдесят", "восемьдесят", "девяносто"};
constexpr std::string_view hundreds[] = {
    "",        "сто",      "двести",  "триста",    "четыреста",
    "пятьсот", "шестьсот", "семьсот", "восемьсот", "девятьсот"};
constexpr std::string_view scales[][3] = {
    {"", "", ""},
    {"тысяча", "тысячи", "тысяч"},
    {"миллион", "миллиона", "миллионов"},
    {"миллиард", "миллиарда", "миллиардов"},
    {"триллион", "триллиона", "триллионов"},
    {"квадриллион", "квадриллиона", "квадриллионов"},
    {"квинтиллион", "квинтиллиона", "квинтиллионов"}};

void word(std::string &text, std::string_view value) {
    if (value.empty())
        return;
    if (!text.empty())
        text += ' ';
    text += value;
}

unsigned nounForm(unsigned last_two) {
    if (last_two >= 11 && last_two <= 14)
        return 2;
    const auto last = last_two % 10;
    if (last == 1)
        return 0;
    return last >= 2 && last <= 4 ? 1 : 2;
}

void sayDigits(std::string &out, std::string_view digits) {
    // Keep leading zeros in fractional values and identifiers, including long
    // identifiers.
    while (digits.size() > 1 && digits.front() == '0') {
        word(out, ones[0]);
        digits.remove_prefix(1);
    }
    if (digits.size() > 3 * std::size(scales) || digits == "0") {
        for (char c : digits)
            word(out, ones[c - '0']);
        return;
    }
    while (!digits.empty()) {
        const std::size_t scale = (digits.size() - 1) / 3;
        const std::size_t length = digits.size() - 3 * scale;
        unsigned n = 0;
        for (char c : digits.substr(0, length))
            n = 10 * n + (c - '0');
        digits.remove_prefix(length);
        if (!n)
            continue;
        word(out, hundreds[n / 100]);
        n %= 100;
        const unsigned form = nounForm(n);
        if (n >= 20) {
            word(out, tens[n / 10]);
            n %= 10;
        }
        if (n)
            word(out, scale == 1 && n == 1   ? "одна"
                      : scale == 1 && n == 2 ? "две"
                                             : ones[n]);
        word(out, scales[scale][form]);
    }
}

bool digit(char c) { return c >= '0' && c <= '9'; }
bool upper(char c) { return c >= 'A' && c <= 'Z'; }
bool latin(char c) { return upper(c) || (c >= 'a' && c <= 'z'); }

struct Pronunciation {
    std::string_view text, spoken;
};

std::string sayLatin(std::string token) {
    for (char &c : token)
        if (upper(c))
            c += 'a' - 'A';
    static constexpr Pronunciation names[] = {
        {"light", "лайт"},    {"temperature", "температура"},
        {"sensor", "сенсор"}, {"in", "ин"},
        {"bath", "бас"},      {"bathroom", "басрум"},
        {"living", "ливинг"}, {"room", "рум"},
        {"kitchen", "китчен"}};
    for (const auto &name : names)
        if (token == name.text)
            return std::string(name.spoken);
    static constexpr Pronunciation pairs[] = {
        {"shch", "щ"}, {"sh", "ш"}, {"ch", "ч"}, {"zh", "ж"},
        {"kh", "х"},   {"th", "т"}, {"ph", "ф"}, {"oo", "у"},
        {"ee", "и"},   {"ya", "я"}, {"yu", "ю"}};
    static constexpr std::string_view letters[] = {
        "а", "б", "к", "д", "е", "ф", "г", "х", "и", "дж", "к",  "л", "м",
        "н", "о", "п", "к", "р", "с", "т", "у", "в", "в",  "кс", "й", "з"};
    std::string out;
    std::string_view rest(token);
    while (!rest.empty()) {
        const auto pair = std::find_if(
            std::begin(pairs), std::end(pairs), [&](const auto &p) {
                return rest.substr(0, p.text.size()) == p.text;
            });
        if (pair != std::end(pairs)) {
            out += pair->spoken;
            rest.remove_prefix(pair->text.size());
        } else {
            out += letters[rest.front() - 'a'];
            rest.remove_prefix(1);
        }
    }
    return out;
}

// Русские буквы А..я и Ё/ё в UTF-8.
bool russian(std::string_view text, std::size_t i) {
    if (i + 1 >= text.size())
        return false;
    const auto a = static_cast<unsigned char>(text[i]);
    const auto b = static_cast<unsigned char>(text[i + 1]);
    return (a == 0xd0 && (b == 0x81 || (b >= 0x90 && b <= 0xbf))) ||
           (a == 0xd1 && ((b >= 0x80 && b <= 0x8f) || b == 0x91));
}

std::string valueText(const Value &value, std::string_view ability) {
    return std::visit(
        [&](const auto &v) -> std::string {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, bool>) {
                if (ability == "on_off")
                    return v ? "включено" : "выключено";
                return v ? "да" : "нет";
            } else if constexpr (std::is_same_v<T, Color>) {
                return std::to_string(v.red) + ", " + std::to_string(v.green) +
                       ", " + std::to_string(v.blue);
            } else if constexpr (std::is_same_v<T, double>) {
                if (!std::isfinite(v))
                    return "показание недоступно";
                // Fixed form keeps the decimal point even for small sensor
                // readings.
                std::array<char, 768> buffer;
                auto result =
                    std::to_chars(buffer.data(), buffer.data() + buffer.size(),
                                  v, std::chars_format::fixed);
                if (result.ec != std::errc{})
                    throw std::runtime_error("Cannot format sensor reading.");
                std::string text(buffer.data(), result.ptr);
                if (ability == "temperature")
                    text += " °C";
                return text;
            } else if constexpr (std::is_same_v<T, std::string>) {
                return v;
            } else if constexpr (std::is_same_v<T, char>) {
                return std::string(1, v);
            } else {
                return std::to_string(v);
            }
        },
        value);
}
} // namespace

std::string formatRussianReply(std::string_view text) {
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        const auto first = i;
        const char c = text[i++];
        if (russian(text, first)) {
            i = first + 2;
            while (russian(text, i))
                i += 2;
            word(out, text.substr(first, i - first));
        } else if (latin(c)) {
            while (i < text.size() && latin(text[i]) &&
                   !(upper(text[i]) && !upper(text[i - 1])))
                ++i;
            word(out, sayLatin(std::string(text.substr(first, i - first))));
        } else if (digit(c) ||
                   (c == '-' && i < text.size() && digit(text[i]))) {
            if (c == '-')
                word(out, "минус");
            const auto number = c == '-' ? i : first;
            while (i < text.size() && digit(text[i]))
                ++i;
            const auto whole = text.substr(number, i - number);
            sayDigits(out, whole);
            const bool decimal = i + 1 < text.size() &&
                                 (text[i] == '.' || text[i] == ',') &&
                                 digit(text[i + 1]);
            if (decimal) {
                const auto fraction = ++i;
                while (i < text.size() && digit(text[i]))
                    ++i;
                word(out, "и");
                sayDigits(out, text.substr(fraction, i - fraction));
            }
            const auto unit = text.find_first_not_of(" \t", i);
            if (unit != text.npos) {
                for (std::string_view symbol : {"°C", "°С"}) {
                    if (text.substr(unit, symbol.size()) != symbol)
                        continue;
                    unsigned ending = whole.back() - '0';
                    if (whole.size() >= 2)
                        ending += 10 * (whole[whole.size() - 2] - '0');
                    constexpr std::string_view degrees[] = {"градус Цельсия",
                                                            "градуса Цельсия",
                                                            "градусов Цельсия"};
                    word(out, degrees[decimal ? 1 : nounForm(ending)]);
                    i = unit + symbol.size();
                    break;
                }
            }
        } else if (!out.empty() &&
                   std::string_view(".,!?").find(c) != text.npos) {
            out += c;
        }
    }
    return out;
}

std::string describeDeviceResult(std::string_view name,
                                 const cli::DeviceOperation &operation,
                                 const std::optional<Value> &result) {
    const auto ability = operation.id.substr(0, operation.id.find('.'));
    const Value *value = result ? &*result : nullptr;
    if (!value && operation.type == OperationType::Write) {
        if (operation.arguments.size() != 1)
            return std::string(name) + ". Команда выполнена.";
        value = &operation.arguments.front();
    }
    static constexpr Pronunciation abilities[] = {
        {"on_off", "питание"},       {"brightness", "яркость"},
        {"color", "цвет"},           {"temperature", "температура"},
        {"humidity", "влажность"},   {"contact", "контакт"},
        {"presence", "присутствие"}, {"battery", "заряд"},
        {"power", "мощность"}};
    std::string text(name);
    for (const auto &entry : abilities)
        if (entry.text == ability) {
            word(text, entry.spoken);
            break;
        }
    word(text, value ? valueText(*value, ability) : "показание недоступно");
    return text + ".";
}
} // namespace smart_home::runtime
