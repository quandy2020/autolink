/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <string>
#include <string_view>

namespace autolink {
namespace tools {
namespace bridge {

std::string Base64Encode(std::string_view input);
bool Base64Decode(std::string_view input, std::string* output);

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
