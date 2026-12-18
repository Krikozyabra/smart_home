#pragma once

#include <cstdint>
#include <string_view>

namespace smart_home::actions::detail {

inline bool isWhitespace(std::uint32_t code) noexcept {
    return code == 0x20 || (code >= 0x09 && code <= 0x0d) || code == 0x85 ||
           code == 0xa0 || code == 0x1680 ||
           (code >= 0x2000 && code <= 0x200a) || code == 0x2028 ||
           code == 0x2029 || code == 0x202f || code == 0x205f || code == 0x3000;
}

inline bool isText(std::string_view text) noexcept {
    bool nonWhitespace = false;
    for (std::size_t offset = 0; offset < text.size();) {
        const auto first = static_cast<unsigned char>(text[offset++]);
        std::uint32_t code = first;
        std::uint32_t minimum = 1;
        std::size_t continuation = 0;
        if (first >= 0xc2 && first <= 0xdf) {
            code = first & 0x1f;
            minimum = 0x80;
            continuation = 1;
        } else if (first >= 0xe0 && first <= 0xef) {
            code = first & 0x0f;
            minimum = 0x800;
            continuation = 2;
        } else if (first >= 0xf0 && first <= 0xf4) {
            code = first & 0x07;
            minimum = 0x10000;
            continuation = 3;
        } else if (first >= 0x80) {
            return false;
        }
        if (text.size() - offset < continuation)
            return false;
        for (std::size_t i = 0; i < continuation; ++i) {
            const auto next = static_cast<unsigned char>(text[offset++]);
            if ((next & 0xc0) != 0x80)
                return false;
            code = (code << 6) | (next & 0x3f);
        }
        if (code < minimum || code > 0x10ffff ||
            (code >= 0xd800 && code <= 0xdfff))
            return false;
        nonWhitespace |= !isWhitespace(code);
    }
    return nonWhitespace;
}

} // namespace smart_home::actions::detail
