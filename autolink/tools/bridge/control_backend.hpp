/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

namespace autolink {
namespace tools {
namespace bridge {

using ClientId = uint64_t;
struct ControlReply {
    ClientId client;
    std::shared_ptr<const std::string> payload;
};

// FetchAsset runs independently from the stateful control methods.
class ControlBackend
{
public:
    virtual ~ControlBackend() = default;
    virtual nlohmann::json Handle(
        ClientId client, const nlohmann::json& request, std::string binary,
        std::chrono::steady_clock::time_point deadline,
        std::string* binary_reply, std::vector<ControlReply>* notices) = 0;
    virtual nlohmann::json FetchAsset(const nlohmann::json& request,
                                     std::string* binary_reply) const = 0;
    virtual void PruneClients(
        const std::unordered_set<ClientId>& connected) = 0;
    virtual std::vector<ControlReply> Poll(
        const std::unordered_set<ClientId>& connected) = 0;
};

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
