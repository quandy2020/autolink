/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/bridge/base64.hpp"

namespace autolink {
namespace tools {
namespace foxglove {

std::string Base64Encode(std::string_view input) {
    constexpr const char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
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

}  // namespace foxglove
}  // namespace tools
}  // namespace autolink
