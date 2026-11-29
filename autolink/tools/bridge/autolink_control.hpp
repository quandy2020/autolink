/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <memory>

#include "autolink/tools/bridge/bridge_protocol.hpp"
#include "autolink/tools/bridge/control_backend.hpp"

namespace autolink {
class Node;

namespace tools {
namespace bridge {

// Validates configuration before the server starts accepting connections.
std::unique_ptr<ControlBackend> CreateAutolinkControl(
    const BridgeOptions& options, const std::shared_ptr<Node>& node);

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
