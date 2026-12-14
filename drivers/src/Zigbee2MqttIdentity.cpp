#include "Zigbee2MqttIdentity.h"
#include "Zigbee2MqttUtf8.h"

#include <set>
#include <stdexcept>

namespace smart_home::zigbee2mqtt {
namespace {

constexpr std::string_view hex = "0123456789ABCDEF";
constexpr std::string_view separator = "/ep/";
constexpr std::size_t ieee_length = 18;

bool unescaped(unsigned char byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
           (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' ||
           byte == '-';
}

} // namespace

std::string normalizeIeee(std::string_view address) {
    if (address.size() != ieee_length ||
        (address.substr(0, 2) != "0x" && address.substr(0, 2) != "0X"))
        return {};
    std::string normalized("0x");
    for (char c : address.substr(2)) {
        if (c >= 'A' && c <= 'F')
            c += 'a' - 'A';
        if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f'))
            return {};
        normalized += c;
    }
    return normalized;
}

std::string channelKey(const std::string &ieee, std::string_view endpoint) {
    if (endpoint.empty())
        return ieee;
    std::string result(ieee);
    result += separator;
    for (unsigned char byte : endpoint) {
        if (unescaped(byte)) {
            result += static_cast<char>(byte);
        } else {
            result += '%';
            result += hex[byte >> 4];
            result += hex[byte & 15];
        }
    }
    return result;
}

bool isCanonicalKey(std::string_view key) {
    const auto address = key.substr(0, ieee_length);
    if (address.size() != ieee_length || address != normalizeIeee(address))
        return false;
    key.remove_prefix(ieee_length);
    if (key.empty())
        return true;
    if (key.size() <= separator.size() ||
        key.substr(0, separator.size()) != separator)
        return false;
    key.remove_prefix(separator.size());
    std::string endpoint;
    while (!key.empty()) {
        if (unescaped(key.front())) {
            endpoint += key.front();
            key.remove_prefix(1);
        } else {
            if (key.size() < 3 || key.front() != '%')
                return false;
            const auto hi = hex.find(key[1]);
            const auto lo = hex.find(key[2]);
            if (hi == hex.npos || lo == hex.npos)
                return false;
            const auto byte = static_cast<unsigned char>(hi * 16 + lo);
            if (!byte || unescaped(byte))
                return false;
            endpoint += static_cast<char>(byte);
            key.remove_prefix(3);
        }
    }
    return validUtf8(endpoint);
}

bool isManualKey(std::string_view key) {
    return !key.empty() && key.find_first_of("+#") == key.npos &&
           key.find('\0') == key.npos && key != "bridge" &&
           key.substr(0, 7) != "bridge/" && key.front() != '/' &&
           key.back() != '/';
}

void validateLegacyBindings(const Zigbee2MqttConfig &config) {
    std::set<std::string_view> targets;
    for (const auto &[old_key, target] : config.legacy_bindings) {
        if (!isManualKey(old_key) || !validUtf8(old_key) ||
            isCanonicalKey(old_key) || !isCanonicalKey(target) ||
            !targets.insert(target).second)
            throw std::invalid_argument(
                "Invalid or ambiguous Zigbee legacy binding");
    }
}

} // namespace smart_home::zigbee2mqtt
