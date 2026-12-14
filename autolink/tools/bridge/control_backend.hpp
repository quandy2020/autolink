/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

namespace autolink {
namespace tools {
namespace bridge {

using ClientId = uint64_t;
enum class PollNoticeKind { ParameterValues, ServiceCatalog };
struct ControlReply {
    ClientId client;
    std::shared_ptr<const std::string> payload;
    // Notices with a commit callback may be deferred under backpressure.
    // The control worker invokes it synchronously only after queue admission.
    std::function<void()> on_enqueued = {};
    std::shared_ptr<const std::string> follow_up = {};
    PollNoticeKind kind = PollNoticeKind::ParameterValues;
};

// FetchAsset runs independently from the stateful control methods.
class ControlBackend
{
public:
    virtual ~ControlBackend() = default;
    virtual nlohmann::json Handle(
        ClientId client, const nlohmann::json& request, std::string binary,
        std::chrono::steady_clock::time_point deadline,
        const std::atomic<bool>* cancelled,
        std::string* binary_reply, std::vector<ControlReply>* notices) = 0;
    virtual nlohmann::json FetchAsset(const nlohmann::json& request,
                                     const std::atomic<bool>& cancelled,
                                     const std::function<bool(size_t)>& can_read,
                                     std::string* binary_reply) const = 0;
    virtual void PruneClients(
        const std::unordered_set<ClientId>& connected) = 0;
    virtual void SetEventWakeup(std::function<void()> wakeup) = 0;
    virtual std::vector<ControlReply> DrainEvents() = 0;
    virtual uint64_t DroppedParameterEvents() const = 0;
    virtual uint64_t ServiceTopologyRefreshes() const = 0;
    virtual std::vector<ControlReply> PollServiceCatalog(
        const std::unordered_set<ClientId>& connected) = 0;
    virtual std::vector<ControlReply> Poll(
        const std::unordered_set<ClientId>& connected) = 0;
};

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
