#pragma once

#include <cstdint>
#include <string_view>

namespace smart_home::zigbee2mqtt {

// JSON допускает пробельные управляющие символы. В MQTT-темах исключаем
// также управляющие символы и кодовые позиции, зарезервированные как
// noncharacters.
inline bool validUtf8(std::string_view text, bool mqtt = false) noexcept {
    for (std::size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i++]);
        std::uint32_t cp = first;
        if (first >= 0x80) {
            if (first < 0xc2 || first > 0xf4)
                return false;
            const unsigned count = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
            if (text.size() - i < count)
                return false;
            cp = first & (0x3f >> count);
            for (unsigned n = 0; n < count; ++n) {
                const auto byte = static_cast<unsigned char>(text[i++]);
                if ((byte & 0xc0) != 0x80)
                    return false;
                cp = (cp << 6) | (byte & 0x3f);
            }
            if ((count == 2 && cp < 0x800) || (count == 3 && cp < 0x10000) ||
                (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff)
                return false;
        }
        if (mqtt && (cp < 0x20 || (cp >= 0x7f && cp <= 0x9f) ||
                     (cp >= 0xfdd0 && cp <= 0xfdef) || (cp & 0xffff) >= 0xfffe))
            return false;
    }
    return true;
}

} // namespace smart_home::zigbee2mqtt
