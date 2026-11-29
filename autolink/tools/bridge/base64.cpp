/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/bridge/base64.hpp"

#include <cstdint>
#include <utility>

namespace autolink {
namespace tools {
namespace bridge {

namespace {
constexpr const char kAlphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
}  // namespace

std::string Base64Encode(std::string_view input) {
    std::string result;
    result.reserve((input.size() + 2) / 3 * 4);

    const auto* data = reinterpret_cast<const unsigned char*>(input.data());
    size_t i = 0;
    for (; i + 2 < input.size(); i += 3) {
        result.push_back(kAlphabet[data[i] >> 2]);
        result.push_back(
            kAlphabet[((data[i] & 0b11) << 4) | (data[i + 1] >> 4)]);
        result.push_back(
            kAlphabet[((data[i + 1] & 0b1111) << 2) | (data[i + 2] >> 6)]);
        result.push_back(kAlphabet[data[i + 2] & 0b111111]);
    }
    switch (input.size() - i) {
        case 2:
            result.push_back(kAlphabet[data[i] >> 2]);
            result.push_back(
                kAlphabet[((data[i] & 0b11) << 4) | (data[i + 1] >> 4)]);
            result.push_back(kAlphabet[(data[i + 1] & 0b1111) << 2]);
            result.push_back('=');
            break;
        case 1:
            result.push_back(kAlphabet[data[i] >> 2]);
            result.push_back(kAlphabet[(data[i] & 0b11) << 4]);
            result.push_back('=');
            result.push_back('=');
            break;
        default:
            break;
    }
    return result;
}

bool Base64Decode(std::string_view input, std::string* output) {
    if (input.size() % 4 != 0) {
        return false;
    }
    std::string result;
    result.reserve(input.size() / 4 * 3);
    const std::string_view alphabet(kAlphabet);
    for (size_t offset = 0; offset < input.size(); offset += 4) {
        uint32_t value = 0;
        unsigned padding = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const char c = input[offset + i];
            value <<= 6;
            if (c == '=') {
                if (i < 2 || offset + 4 != input.size()) {
                    return false;
                }
                ++padding;
            } else {
                const auto digit = alphabet.find(c);
                if (padding || digit == std::string_view::npos) {
                    return false;
                }
                value |= static_cast<uint32_t>(digit);
            }
        }
        if ((padding == 1 && (value & 0xff) != 0) ||
            (padding == 2 && (value & 0xffff) != 0)) {
            return false;
        }
        result.push_back(static_cast<char>(value >> 16));
        if (padding < 2) {
            result.push_back(static_cast<char>(value >> 8));
        }
        if (padding == 0) {
            result.push_back(static_cast<char>(value));
        }
    }
    *output = std::move(result);
    return true;
}

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
