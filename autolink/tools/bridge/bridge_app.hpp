/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <chrono>
#include <memory>
#include <regex>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "autolink/autolink.hpp"
#include "autolink/service_discovery/specific_manager/manager.hpp"
#include "autolink/tools/bridge/bridge_protocol.hpp"
#include "autolink/tools/bridge/foxglove_adapt.hpp"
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
    using WriterSet = std::set<std::tuple<std::string, int32_t, uint64_t>>;

    struct ChannelEntry {
        bridge::ChannelId id;
        std::string message_type;
        std::string proto_desc;
        std::shared_ptr<const bridge::ProtobufSchema> json_codec;
        WriterSet retained_writers;
        bridge::ReaderQos reader_qos;
        std::shared_ptr<const bridge::ProtobufSchema> foxglove_source;
        bridge::FoxgloveKind foxglove = bridge::FoxgloveKind::kNone;
        bool reading = false;
        std::chrono::steady_clock::time_point retry_reader_at{};
    };

    void RemoveReader(const std::string& topic, ChannelEntry& entry);
    void RefreshTopology(bool graph_requested, uint64_t graph_epoch);
    void CreateReader(const std::string& topic, ChannelEntry& entry);
    void AddMetricsChannels();
    void PublishMetrics(const bridge::WebSocketServer::Demand& demand,
                        std::chrono::steady_clock::time_point now);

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
    std::chrono::steady_clock::time_point next_metrics_{};
    bridge::ChannelId system_info_channel_ = 0;
    bridge::ChannelId client_count_channel_ = 0;
    uint64_t demand_revision_ = 0;
    uint64_t graph_epoch_ = 0;
};

}  // namespace tools
}  // namespace autolink
