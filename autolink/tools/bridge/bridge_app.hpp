/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <chrono>
#include <memory>
#include <regex>
#include <string>
#include <unordered_map>
#include <vector>

#include "autolink/autolink.hpp"
#include "autolink/service_discovery/specific_manager/manager.hpp"
#include "autolink/tools/bridge/bridge_protocol.hpp"
#include "autolink/tools/bridge/websocket_server.hpp"

namespace autolink {
namespace tools {

namespace bridge {
class ProtobufSchema;
}  // namespace bridge

// Start, Refresh and Stop all run on the calling thread.
class BridgeApp
{
public:
    explicit BridgeApp(bridge::BridgeOptions options);
    ~BridgeApp();

    bool Start();
    void Refresh();
    void WaitForWork();
    void Stop();

private:
    struct ChannelEntry {
        bridge::ChannelId id;
        std::string message_type;
        std::string proto_desc;
        std::shared_ptr<const bridge::ProtobufSchema> json_codec;
        bool reading = false;
    };

    void RemoveReader(const std::string& topic, ChannelEntry& entry);
    void RefreshTopology(bool graph_requested);
    void CreateReader(const std::string& topic, ChannelEntry& entry);

    bridge::BridgeOptions options_;
    std::vector<std::regex> topic_whitelist_;
    std::vector<std::regex> service_whitelist_;
    std::shared_ptr<Node> node_;
    std::shared_ptr<bridge::WebSocketServer> server_;
    std::vector<service_discovery::Manager::ChangeConnection>
        topology_listeners_;
    std::unordered_map<std::string, ChannelEntry> channels_;
    uint32_t pending_queue_size_ = 50;
    std::chrono::steady_clock::time_point next_discovery_{};
    std::chrono::steady_clock::time_point next_clock_{};
    uint64_t demand_revision_ = 0;
    bool graph_requested_ = false;
};

}  // namespace tools
}  // namespace autolink
