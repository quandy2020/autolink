/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <CLI/CLI.hpp>

namespace autolink {
namespace tools {

void ConfigureBridge(CLI::App& app);
void SetupBridge(CLI::App& app);

}  // namespace tools
}  // namespace autolink
