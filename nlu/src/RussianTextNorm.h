#pragma once

#include "devices/types/Color.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace smart_home::nlu::detail {

struct Word {
    std::u32string text;
    std::size_t begin;
    std::size_t end;
    bool quoted;
};

struct WordSpan {
    std::size_t begin = 0;
    std::size_t end = 0;
};

struct RussianText {
    std::string_view source;
    std::vector<Word> words;
    bool semicolon = false;

    std::string normalized() const;
    bool has(std::u32string_view word) const;
    std::string_view original(WordSpan span) const;
    std::optional<std::string_view> quotedName(std::size_t index) const;
};

RussianText parseRussianText(std::string_view text, bool strip_address = false);
bool validName(std::string_view text);

struct NameMatch {
    WordSpan span;
    int quality = 0;
};

std::optional<NameMatch> matchName(const RussianText &text,
                                   std::string_view name, bool whole = false,
                                   std::size_t begin = 0);
std::optional<int> integer(std::u32string_view word);
struct SpokenNumber {
    int value;
    std::size_t end;
};
std::optional<SpokenNumber> spokenNumber(const RussianText &text,
                                         std::size_t begin);
std::optional<std::size_t> ordinal(std::u32string_view word);
std::optional<Color> spokenColor(std::u32string_view word);
std::string utf8(std::u32string_view text);

} // namespace smart_home::nlu::detail
