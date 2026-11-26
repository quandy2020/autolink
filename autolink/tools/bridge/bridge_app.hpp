/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "autolink/autolink.hpp"
#include "autolink/base/signal.hpp"
#include "autolink/message/raw_message.hpp"
#include "autolink/proto/topology_change.pb.h"
#include "autolink/tools/bridge/foxglove_common.hpp"
#include "autolink/tools/bridge/foxglove_ws_server.hpp"

struct mg_connection;

namespace autolink {
namespace tools {

class BridgeApp : public std::enable_shared_from_this<BridgeApp> {
public:
    explicit BridgeApp(foxglove::BridgeOptions options);
    ~BridgeApp();

    bool Start();
    void Stop();
    bool IsRunning() const;

private:
    struct ChannelEntry {
        foxglove::ChannelId id = 0;
        std::string topic;
        std::string message_type;
        std::string proto_desc;
        std::shared_ptr<ReaderBase> reader;
        int subscriber_count = 0;
    };

    foxglove::BridgeOptions options_;
    std::shared_ptr<Node> node_;
    std::unique_ptr<foxglove::FoxgloveWsServer> server_;
    base::Connection<const proto::ChangeMsg&> change_conn_;
    std::atomic<bool> running_{false};

    mutable std::mutex mutex_;
    std::unordered_map<std::string, ChannelEntry> channels_by_topic_;
    std::unordered_map<foxglove::ChannelId, std::string> topic_by_id_;

    void TopologyCallback(const proto::ChangeMsg& msg);
    void FindNewChannel(const proto::RoleAttributes& role_attr);
    void OnSubscribe(foxglove::ChannelId channel_id, mg_connection* conn);
    void OnUnsubscribe(foxglove::ChannelId channel_id, mg_connection* conn);
    bool EnsureReader(ChannelEntry* entry);
    void OnRawMessage(const std::shared_ptr<message::RawMessage>& message,
                      foxglove::ChannelId channel_id,
                      const std::string& message_type);
};

}  // namespace tools
}  // namespace autolink
