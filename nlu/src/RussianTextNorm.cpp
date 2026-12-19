#include "RussianTextNorm.h"
#include "nlu/RussianText.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <stdexcept>

namespace smart_home::nlu::detail {
namespace {

[[noreturn]] void invalidUtf8() {
    throw std::invalid_argument("NLU expects valid UTF-8.");
}

char32_t nextCodePoint(std::string_view text, std::size_t &offset) {
    const auto first = static_cast<unsigned char>(text[offset++]);
    if (first < 0x80)
        return first;
    if (first < 0xc2 || first > 0xf4)
        invalidUtf8();
    const std::size_t follow = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
    if (text.size() - offset < follow)
        invalidUtf8();
    char32_t value = first & (0x7f >> (follow + 1));
    for (std::size_t i = 0; i < follow; ++i) {
        const auto byte = static_cast<unsigned char>(text[offset++]);
        if ((byte & 0xc0) != 0x80)
            invalidUtf8();
        value = (value << 6) | (byte & 0x3f);
    }
    constexpr char32_t minimum[] = {0, 0x80, 0x800, 0x10000};
    if (value < minimum[follow] || value > 0x10ffff ||
        (value >= 0xd800 && value <= 0xdfff))
        invalidUtf8();
    return value;
}

bool whitespace(char32_t cp) {
    return (cp >= U'\t' && cp <= U'\r') || cp == U' ' || cp == 0x85 ||
           cp == 0xa0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200a) ||
           cp == 0x2028 || cp == 0x2029 || cp == 0x202f || cp == 0x205f ||
           cp == 0x3000;
}

bool digit(char32_t cp) { return cp >= U'0' && cp <= U'9'; }

bool separator(char32_t cp) {
    constexpr std::u32string_view ascii = U"!\"#$&'()*+,-./:;<=>?@[\\]^_`{|}~";
    return whitespace(cp) || cp < 0x20 || cp == 0x7f || cp == 0xfeff ||
           cp == U'«' || cp == U'»' || (cp >= 0x2010 && cp <= 0x2027) ||
           ascii.find(cp) != std::u32string_view::npos;
}

char32_t lower(char32_t cp) {
    if (cp >= U'А' && cp <= U'Я')
        return cp + (U'а' - U'А');
    if (cp >= U'A' && cp <= U'Z')
        return cp + (U'a' - U'A');
    return cp == U'Ё' || cp == U'ё' ? U'е' : cp;
}

std::size_t leadingWords(const std::vector<Word> &words) {
    std::size_t count = 0;
    while (count < words.size() && !words[count].quoted) {
        const auto &word = words[count].text;
        if (word == U"нафаня" || word == U"пожалуйста") {
            ++count;
        } else if (word == U"будь" && count + 1 < words.size() &&
                   (words[count + 1].text == U"добр" ||
                    words[count + 1].text == U"добра" ||
                    words[count + 1].text == U"любезен")) {
            count += 2;
        } else {
            break;
        }
    }
    return count;
}

std::u32string_view stem(std::u32string_view word) {
    constexpr std::u32string_view endings[] = {
        U"иями", U"ами", U"ями", U"ому", U"ему", U"ого", U"его", U"ыми", U"ими",
        U"ую",   U"юю",  U"ая",  U"яя",  U"ое",  U"ее",  U"ой",  U"ей",  U"ые",
        U"ие",   U"ых",  U"их",  U"ом",  U"ем",  U"ах",  U"ях",  U"ов",  U"ев",
        U"а",    U"я",   U"у",   U"ю",   U"е",   U"и",   U"ы",   U"о"};
    for (const auto ending : endings) {
        if (word.size() >= 3 + ending.size() &&
            word.substr(word.size() - ending.size()) == ending)
            return word.substr(0, word.size() - ending.size());
    }
    return word;
}

bool withinOneEdit(std::u32string_view a, std::u32string_view b) {
    if (a.size() > b.size())
        std::swap(a, b);
    if (b.size() - a.size() > 1)
        return false;
    const auto mismatch = std::mismatch(a.begin(), a.end(), b.begin());
    if (mismatch.first == a.end())
        return true;
    return std::equal(mismatch.first + (a.size() == b.size()), a.end(),
                      mismatch.second + 1, b.end());
}

int wordMatch(std::u32string_view a, std::u32string_view b) {
    if (a == b)
        return 3;
    if (digit(a.front()) || digit(b.front()))
        return 0;
    const auto root_a = stem(a);
    const auto root_b = stem(b);
    if (root_a == root_b)
        return 2;
    if (std::min(root_a.size(), root_b.size()) >= 5 &&
        withinOneEdit(root_a, root_b))
        return 1;
    return 0;
}

struct NumberWord {
    std::u32string_view word;
    int value;
};

constexpr NumberWord numbers[] = {
    {U"ноль", 0},          {U"нуль", 0},          {U"один", 1},
    {U"одна", 1},          {U"одну", 1},          {U"два", 2},
    {U"две", 2},           {U"три", 3},           {U"четыре", 4},
    {U"пять", 5},          {U"шесть", 6},         {U"семь", 7},
    {U"восемь", 8},        {U"девять", 9},        {U"десять", 10},
    {U"одиннадцать", 11},  {U"двенадцать", 12},   {U"тринадцать", 13},
    {U"четырнадцать", 14}, {U"пятнадцать", 15},   {U"шестнадцать", 16},
    {U"семнадцать", 17},   {U"восемнадцать", 18}, {U"девятнадцать", 19},
    {U"двадцать", 20},     {U"тридцать", 30},     {U"сорок", 40},
    {U"пятьдесят", 50},    {U"шестьдесят", 60},   {U"семьдесят", 70},
    {U"восемьдесят", 80},  {U"девяносто", 90},    {U"сто", 100},
    {U"двести", 200},      {U"триста", 300},      {U"четыреста", 400},
    {U"пятьсот", 500},     {U"шестьсот", 600},    {U"семьсот", 700},
    {U"восемьсот", 800},   {U"девятьсот", 900}};

int numberWord(const RussianText &text, std::size_t index) {
    if (index < text.words.size()) {
        for (const auto &item : numbers)
            if (item.word == text.words[index].text)
                return item.value;
    }
    return -1;
}

std::optional<SpokenNumber> hundreds(const RussianText &text,
                                     std::size_t start) {
    const auto first = numberWord(text, start);
    if (first < 0)
        return std::nullopt;
    SpokenNumber result{first, start + 1};
    if (first >= 100) {
        const auto next = numberWord(text, result.end);
        if (next <= 0 || next >= 100)
            return result;
        result.value += next;
        ++result.end;
    }
    const auto remainder = result.value % 100;
    const auto next = numberWord(text, result.end);
    if (remainder >= 20 && next > 0 && next < 10) {
        result.value += next;
        ++result.end;
    }
    return result;
}

bool thousand(const RussianText &text, std::size_t index) {
    if (index >= text.words.size())
        return false;
    const auto &word = text.words[index].text;
    return word == U"тысяча" || word == U"тысячи" || word == U"тысяч" ||
           word == U"тысячу";
}

} // namespace

std::string utf8(std::u32string_view text) {
    std::string out;
    for (const auto cp : text) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
            continue;
        }
        const int follow = cp < 0x800 ? 1 : cp < 0x10000 ? 2 : 3;
        const unsigned char lead[] = {0, 0xc0, 0xe0, 0xf0};
        out += static_cast<char>(lead[follow] | (cp >> (6 * follow)));
        for (int shift = follow - 1; shift >= 0; --shift)
            out += static_cast<char>(0x80 | ((cp >> (6 * shift)) & 0x3f));
    }
    return out;
}

RussianText parseRussianText(std::string_view text, bool strip_address) {
    RussianText parsed{text, {}, false};
    const auto last_double_quote = text.rfind('"');
    const auto last_guillemet = text.rfind("»");
    const auto last_curly_quote = text.rfind("”");
    bool in_word = false;
    char32_t closing_quote = 0;
    for (std::size_t offset = 0; offset < text.size();) {
        const auto begin = offset;
        const auto cp = nextCodePoint(text, offset);
        if (closing_quote && cp == closing_quote) {
            closing_quote = 0;
            in_word = false;
            continue;
        }
        if (!closing_quote && (cp == U'"' || cp == U'«' || cp == U'“')) {
            const auto last_close = cp == U'«'   ? last_guillemet
                                    : cp == U'“' ? last_curly_quote
                                                 : last_double_quote;
            if (last_close != std::string_view::npos && last_close >= offset)
                closing_quote = cp == U'«' ? U'»' : cp == U'“' ? U'”' : cp;
            in_word = false;
            continue;
        }
        const bool followed_by_digit =
            offset < text.size() && text[offset] >= '0' && text[offset] <= '9';
        const bool numeric_punctuation =
            followed_by_digit &&
            ((!in_word && (cp == U'-' || cp == U'+' || cp == U'−')) ||
             (in_word && (cp == U'.' || cp == U',') &&
              digit(parsed.words.back().text.back())));
        if (cp == U';' && !closing_quote)
            parsed.semicolon = true;
        if (cp == U'%') {
            parsed.words.push_back({U"%", begin, offset, closing_quote != 0});
            in_word = false;
            continue;
        }
        if (separator(cp) && !numeric_punctuation) {
            in_word = false;
            continue;
        }
        if (!in_word)
            parsed.words.push_back({{}, begin, offset, closing_quote != 0});
        parsed.words.back().text += cp == U'−' ? U'-' : lower(cp);
        parsed.words.back().end = offset;
        in_word = true;
    }
    if (strip_address) {
        const auto count = leadingWords(parsed.words);
        parsed.words.erase(parsed.words.begin(), parsed.words.begin() + count);
    }
    return parsed;
}

std::string RussianText::normalized() const {
    std::string result;
    result.reserve(source.size());
    for (const auto &word : words) {
        if (!result.empty())
            result += ' ';
        result += utf8(word.text);
    }
    return result;
}

bool RussianText::has(std::u32string_view word) const {
    return std::any_of(words.begin(), words.end(), [word](const Word &item) {
        return !item.quoted && item.text == word;
    });
}

std::string_view RussianText::original(WordSpan span) const {
    const auto begin = words[span.begin].begin;
    return source.substr(begin, words[span.end - 1].end - begin);
}

std::optional<std::string_view>
RussianText::quotedName(std::size_t index) const {
    if (!words[index].quoted)
        return std::nullopt;
    struct Quotes {
        std::string_view open, close;
    };
    constexpr Quotes quotes[]{{"«", "»"}, {"“", "”"}, {"\"", "\""}};
    const auto previous = index == 0 ? 0 : words[index - 1].end;
    const auto gap = source.substr(previous, words[index].begin - previous);
    for (const auto &pair : quotes) {
        const auto opening = gap.find(pair.open);
        if (opening == std::string_view::npos)
            continue;
        const auto begin = previous + opening + pair.open.size();
        const auto end = source.find(pair.close, words[index].end);
        if (end != std::string_view::npos)
            return source.substr(begin, end - begin);
    }
    return std::nullopt;
}

bool validName(std::string_view text) {
    bool nonblank = false;
    try {
        for (std::size_t offset = 0; offset < text.size();) {
            const auto cp = nextCodePoint(text, offset);
            if (cp == U'\0')
                return false;
            nonblank = nonblank || !whitespace(cp);
        }
    } catch (const std::invalid_argument &) {
        return false;
    }
    return nonblank;
}

std::optional<NameMatch> matchName(const RussianText &text,
                                   std::string_view name, bool whole,
                                   std::size_t begin) {
    if (!validName(name))
        return std::nullopt;
    const auto alias = parseRussianText(name);
    const auto count = alias.words.size();
    if (count == 0 || count > text.words.size() ||
        (whole && count != text.words.size() - begin))
        return std::nullopt;
    std::optional<NameMatch> best;
    for (auto i = begin; i <= text.words.size() - count; ++i) {
        int quality = 3;
        int fuzzy_words = 0;
        for (std::size_t j = 0; j < count && quality > 0; ++j) {
            const auto score =
                wordMatch(text.words[i + j].text, alias.words[j].text);
            fuzzy_words += score == 1;
            quality = std::min(quality, score);
        }
        if (quality && fuzzy_words <= 1 && (!best || quality > best->quality))
            best = NameMatch{{i, i + count}, quality};
    }
    return best;
}

std::optional<int> integer(std::u32string_view word) {
    const bool negative = !word.empty() && word.front() == U'-';
    if (!word.empty() && (negative || word.front() == U'+'))
        word.remove_prefix(1);
    if (word.empty())
        return std::nullopt;
    const auto limit =
        static_cast<long long>(std::numeric_limits<int>::max()) + negative;
    long long result = 0;
    for (auto cp : word) {
        if (!digit(cp))
            return std::nullopt;
        const auto value = cp - U'0';
        if (result > (limit - value) / 10)
            return std::nullopt;
        result = result * 10 + value;
    }
    return static_cast<int>(negative ? -result : result);
}

std::optional<SpokenNumber> spokenNumber(const RussianText &text,
                                         std::size_t start) {
    if (start >= text.words.size())
        return std::nullopt;
    const bool negative = text.words[start].text == U"минус";
    const auto begin = start + negative;
    if (begin >= text.words.size())
        return std::nullopt;
    if (const auto numeric = integer(text.words[begin].text)) {
        if (negative && *numeric < 0)
            return std::nullopt;
        return SpokenNumber{negative ? -*numeric : *numeric, begin + 1};
    }
    auto result = hundreds(text, begin);
    if (!result && thousand(text, begin))
        result = SpokenNumber{1, begin};
    if (result && thousand(text, result->end)) {
        result->value *= 1000;
        ++result->end;
        if (const auto tail = hundreds(text, result->end)) {
            result->value += tail->value;
            result->end = tail->end;
        }
    }
    if (result && negative)
        result->value = -result->value;
    return result;
}

std::optional<std::size_t> ordinal(std::u32string_view word) {
    const auto root = stem(word);
    constexpr std::u32string_view ordinals[] = {
        U"перв", U"втор",  U"треть", U"четверт", U"пят",
        U"шест", U"седьм", U"восьм", U"девят",   U"десят"};
    if (root == U"трет" || word == U"третий")
        return 2;
    const auto found =
        std::find(std::begin(ordinals), std::end(ordinals), root);
    if (found != std::end(ordinals))
        return static_cast<std::size_t>(found - std::begin(ordinals));
    return std::nullopt;
}

std::optional<Color> spokenColor(std::u32string_view word) {
    struct NamedColor {
        std::u32string_view root;
        Color color;
    };
    constexpr NamedColor colors[] = {
        {U"красн", {255, 0, 0}},      {U"зелен", {0, 255, 0}},
        {U"син", {0, 0, 255}},        {U"голуб", {0, 191, 255}},
        {U"желт", {255, 255, 0}},     {U"бел", {255, 255, 255}},
        {U"черн", {0, 0, 0}},         {U"оранжев", {255, 165, 0}},
        {U"фиолетов", {128, 0, 128}}, {U"розов", {255, 192, 203}},
        {U"бирюзов", {0, 255, 255}}};
    const auto root = stem(word);
    for (const auto &item : colors) {
        if (root == item.root)
            return item.color;
        if (word.substr(0, item.root.size()) != item.root)
            continue;
        const auto ending = word.substr(item.root.size());
        if (ending == U"ый" || ending == U"ий" || ending == U"ым" ||
            ending == U"им")
            return item.color;
    }
    return std::nullopt;
}

} // namespace smart_home::nlu::detail

namespace smart_home::nlu {

std::string normalizeRussianText(std::string_view text) {
    return detail::parseRussianText(text).normalized();
}

} // namespace smart_home::nlu
