/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

#include "civetweb.h"

#include "autolink/tools/bridge/foxglove_common.hpp"

namespace autolink {
namespace tools {
namespace foxglove {

/**
 * Foxglove WebSocket v1 protocol over civetweb.
 * MVP: serverInfo, advertise/unadvertise, subscribe/unsubscribe, MESSAGE_DATA.
 */
class FoxgloveWsServer {
public:
    using SubscribeHandler =
        std::function<void(ChannelId channel_id, mg_connection* conn)>;
    using UnsubscribeHandler =
        std::function<void(ChannelId channel_id, mg_connection* conn)>;

    explicit FoxgloveWsServer(BridgeOptions options);
    ~FoxgloveWsServer();

    FoxgloveWsServer(const FoxgloveWsServer&) = delete;
    FoxgloveWsServer& operator=(const FoxgloveWsServer&) = delete;

    bool Start();
    void Stop();
    bool IsRunning() const;

    void SetSubscribeHandler(SubscribeHandler handler);
    void SetUnsubscribeHandler(UnsubscribeHandler handler);

    std::vector<ChannelId> AddChannels(
        const std::vector<ChannelWithoutId>& channels);
    void RemoveChannels(const std::vector<ChannelId>& channel_ids);

    /** Send MESSAGE_DATA to every client subscribed to channel_id. */
    void BroadcastMessage(ChannelId channel_id, uint64_t timestamp_ns,
                          const uint8_t* payload, size_t payload_size);

    bool HasSubscribers(ChannelId channel_id) const;

private:
    struct ClientInfo {
        std::unordered_map<ChannelId, SubscriptionId> subscriptions_by_channel;
        std::unordered_set<SubscriptionId> subscription_ids;
    };

    BridgeOptions options_;
    mg_context* context_ = nullptr;
    std::atomic<bool> running_{false};

    SubscribeHandler subscribe_handler_;
    UnsubscribeHandler unsubscribe_handler_;

    mutable std::mutex mutex_;
    ChannelId next_channel_id_ = 1;
    std::unordered_map<ChannelId, Channel> channels_;
    std::unordered_map<mg_connection*, ClientInfo> clients_;

    // Kept alive for civetweb subprotocol registration.
    static const char* kSubprotocolList[];
    ::mg_websocket_subprotocols subprotocols_{};

    void SendText(mg_connection* conn, const std::string& text);
    void SendBinary(mg_connection* conn, const uint8_t* data, size_t size);
    void SendServerInfo(mg_connection* conn);
    void SendAdvertiseAll(mg_connection* conn);
    void HandleTextMessage(mg_connection* conn, const char* data,
                           size_t data_len);
    void HandleSubscribe(mg_connection* conn, const nlohmann::json& payload);
    void HandleUnsubscribe(mg_connection* conn, const nlohmann::json& payload);
    void OnConnect(mg_connection* conn);
    void OnReady(mg_connection* conn);
    void OnClose(const mg_connection* conn);
    bool OnData(mg_connection* conn, int bits, char* data, size_t data_len);

    static int ConnectCallback(const mg_connection* conn, void* user_data);
    static void ReadyCallback(mg_connection* conn, void* user_data);
    static int DataCallback(mg_connection* conn, int bits, char* data,
                            size_t data_len, void* user_data);
    static void CloseCallback(const mg_connection* conn, void* user_data);
};

}  // namespace foxglove
}  // namespace tools
}  // namespace autolink
