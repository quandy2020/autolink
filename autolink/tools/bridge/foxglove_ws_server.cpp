/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/bridge/foxglove_ws_server.hpp"

#include <array>
#include <chrono>
#include <cstring>

#include "civetweb.h"
#include "glog/logging.h"

#include "autolink/tools/bridge/foxglove_serialization.hpp"

namespace autolink {
namespace tools {
namespace foxglove {

const char* FoxgloveWsServer::kSubprotocolList[] = {kSubprotocol, nullptr};

FoxgloveWsServer::FoxgloveWsServer(BridgeOptions options)
    : options_(std::move(options)) {
    subprotocols_.nb_subprotocols = 1;
    subprotocols_.subprotocols = kSubprotocolList;
}

FoxgloveWsServer::~FoxgloveWsServer() {
    Stop();
}

bool FoxgloveWsServer::Start() {
    if (running_) {
        return true;
    }

    mg_init_library(0);

    const std::string port = options_.host + ":" + std::to_string(options_.port);
    const char* options[] = {
        "listening_ports",
        port.c_str(),
        "num_threads",
        "4",
        "enable_websocket_ping_pong",
        "yes",
        nullptr,
    };

    struct mg_callbacks callbacks = {};
    context_ = mg_start(&callbacks, this, options);
    if (context_ == nullptr) {
        LOG(ERROR) << "Failed to start Foxglove WebSocket server on " << port;
        return false;
    }

    // Root path: Foxglove Studio connects to ws://host:port/
    mg_set_websocket_handler_with_subprotocols(
        context_, "/", &subprotocols_, ConnectCallback, ReadyCallback,
        DataCallback, CloseCallback, this);

    running_ = true;
    LOG(INFO) << "Foxglove bridge listening on ws://" << port
              << " (subprotocol " << kSubprotocol << ")";
    return true;
}

void FoxgloveWsServer::Stop() {
    if (!running_) {
        return;
    }
    running_ = false;
    if (context_ != nullptr) {
        mg_stop(context_);
        context_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clients_.clear();
    }
    mg_exit_library();
}

bool FoxgloveWsServer::IsRunning() const {
    return running_;
}

void FoxgloveWsServer::SetSubscribeHandler(SubscribeHandler handler) {
    subscribe_handler_ = std::move(handler);
}

void FoxgloveWsServer::SetUnsubscribeHandler(UnsubscribeHandler handler) {
    unsubscribe_handler_ = std::move(handler);
}

std::vector<ChannelId> FoxgloveWsServer::AddChannels(
    const std::vector<ChannelWithoutId>& channels) {
    std::vector<ChannelId> ids;
    std::vector<Channel> advertised;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& ch : channels) {
            ChannelId id = next_channel_id_++;
            Channel channel(id, ch);
            channels_.emplace(id, channel);
            ids.push_back(id);
            advertised.push_back(channel);
        }
    }

    if (advertised.empty()) {
        return ids;
    }

    nlohmann::json channels_json = nlohmann::json::array();
    for (const auto& ch : advertised) {
        channels_json.push_back(ChannelToJson(ch));
    }
    const std::string msg =
        nlohmann::json{{"op", "advertise"}, {"channels", channels_json}}.dump();

    std::vector<mg_connection*> conns;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        conns.reserve(clients_.size());
        for (auto& [conn, _] : clients_) {
            conns.push_back(conn);
        }
    }
    for (auto* conn : conns) {
        SendText(conn, msg);
    }
    return ids;
}

void FoxgloveWsServer::RemoveChannels(
    const std::vector<ChannelId>& channel_ids) {
    if (channel_ids.empty()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (ChannelId id : channel_ids) {
            channels_.erase(id);
            for (auto& [conn, client] : clients_) {
                (void)conn;
                auto it = client.subscriptions_by_channel.find(id);
                if (it != client.subscriptions_by_channel.end()) {
                    client.subscription_ids.erase(it->second);
                    client.subscriptions_by_channel.erase(it);
                }
            }
        }
    }

    const std::string msg =
        nlohmann::json{{"op", "unadvertise"}, {"channelIds", channel_ids}}
            .dump();
    std::vector<mg_connection*> conns;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [conn, _] : clients_) {
            conns.push_back(conn);
        }
    }
    for (auto* conn : conns) {
        SendText(conn, msg);
    }
}

void FoxgloveWsServer::BroadcastMessage(ChannelId channel_id,
                                        uint64_t timestamp_ns,
                                        const uint8_t* payload,
                                        size_t payload_size) {
    struct Target {
        mg_connection* conn;
        SubscriptionId sub_id;
    };
    std::vector<Target> targets;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [conn, client] : clients_) {
            auto it = client.subscriptions_by_channel.find(channel_id);
            if (it != client.subscriptions_by_channel.end()) {
                targets.push_back({conn, it->second});
            }
        }
    }
    if (targets.empty()) {
        return;
    }

    std::array<uint8_t, 1 + 4 + 8> header{};
    header[0] = static_cast<uint8_t>(BinaryOpcode::MESSAGE_DATA);
    WriteUint64LE(header.data() + 5, timestamp_ns);

    std::vector<uint8_t> frame(header.size() + payload_size);
    for (const auto& target : targets) {
        WriteUint32LE(header.data() + 1, target.sub_id);
        std::memcpy(frame.data(), header.data(), header.size());
        if (payload_size > 0) {
            std::memcpy(frame.data() + header.size(), payload, payload_size);
        }
        SendBinary(target.conn, frame.data(), frame.size());
    }
}

bool FoxgloveWsServer::HasSubscribers(ChannelId channel_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [_, client] : clients_) {
        if (client.subscriptions_by_channel.count(channel_id) > 0) {
            return true;
        }
    }
    return false;
}

void FoxgloveWsServer::SendText(mg_connection* conn, const std::string& text) {
    if (conn == nullptr) {
        return;
    }
    mg_lock_connection(conn);
    mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_TEXT, text.data(), text.size());
    mg_unlock_connection(conn);
}

void FoxgloveWsServer::SendBinary(mg_connection* conn, const uint8_t* data,
                                  size_t size) {
    if (conn == nullptr) {
        return;
    }
    mg_lock_connection(conn);
    mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_BINARY,
                       reinterpret_cast<const char*>(data), size);
    mg_unlock_connection(conn);
}

void FoxgloveWsServer::SendServerInfo(mg_connection* conn) {
    const auto session_id = std::to_string(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    nlohmann::json info = {
        {"op", "serverInfo"},
        {"name", options_.server_name},
        {"capabilities", nlohmann::json::array()},
        {"supportedEncodings", nlohmann::json::array({"protobuf", "json"})},
        {"metadata", nlohmann::json::object()},
        {"sessionId", session_id},
    };
    SendText(conn, info.dump());
}

void FoxgloveWsServer::SendAdvertiseAll(mg_connection* conn) {
    nlohmann::json channels_json = nlohmann::json::array();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [_, channel] : channels_) {
            channels_json.push_back(ChannelToJson(channel));
        }
    }
    if (channels_json.empty()) {
        return;
    }
    SendText(conn,
             nlohmann::json{{"op", "advertise"}, {"channels", channels_json}}
                 .dump());
}

void FoxgloveWsServer::HandleTextMessage(mg_connection* conn, const char* data,
                                         size_t data_len) {
    nlohmann::json payload;
    try {
        payload = nlohmann::json::parse(data, data + data_len);
    } catch (const std::exception& e) {
        LOG(WARNING) << "Invalid Foxglove JSON: " << e.what();
        return;
    }
    if (!payload.contains("op") || !payload["op"].is_string()) {
        return;
    }
    const std::string op = payload["op"].get<std::string>();
    if (op == "subscribe") {
        HandleSubscribe(conn, payload);
    } else if (op == "unsubscribe") {
        HandleUnsubscribe(conn, payload);
    } else {
        // MVP: ignore unsupported ops (parameters, services, advertise, ...).
        VLOG(1) << "Ignoring unsupported Foxglove op: " << op;
    }
}

void FoxgloveWsServer::HandleSubscribe(mg_connection* conn,
                                       const nlohmann::json& payload) {
    if (!payload.contains("subscriptions") ||
        !payload["subscriptions"].is_array()) {
        return;
    }
    for (const auto& sub : payload["subscriptions"]) {
        if (!sub.contains("id") || !sub.contains("channelId")) {
            continue;
        }
        const auto sub_id = sub["id"].get<SubscriptionId>();
        const auto channel_id = sub["channelId"].get<ChannelId>();

        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto client_it = clients_.find(conn);
            auto channel_it = channels_.find(channel_id);
            if (client_it == clients_.end() || channel_it == channels_.end()) {
                continue;
            }
            auto& client = client_it->second;
            if (client.subscription_ids.count(sub_id) > 0 ||
                client.subscriptions_by_channel.count(channel_id) > 0) {
                continue;
            }
            client.subscription_ids.insert(sub_id);
            client.subscriptions_by_channel.emplace(channel_id, sub_id);
            ok = true;
        }
        if (ok && subscribe_handler_) {
            subscribe_handler_(channel_id, conn);
        }
    }
}

void FoxgloveWsServer::HandleUnsubscribe(mg_connection* conn,
                                         const nlohmann::json& payload) {
    if (!payload.contains("subscriptionIds") ||
        !payload["subscriptionIds"].is_array()) {
        return;
    }
    std::vector<ChannelId> removed_channels;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto client_it = clients_.find(conn);
        if (client_it == clients_.end()) {
            return;
        }
        auto& client = client_it->second;
        for (const auto& id_json : payload["subscriptionIds"]) {
            const auto sub_id = id_json.get<SubscriptionId>();
            client.subscription_ids.erase(sub_id);
            for (auto it = client.subscriptions_by_channel.begin();
                 it != client.subscriptions_by_channel.end();) {
                if (it->second == sub_id) {
                    removed_channels.push_back(it->first);
                    it = client.subscriptions_by_channel.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    if (unsubscribe_handler_) {
        for (ChannelId channel_id : removed_channels) {
            unsubscribe_handler_(channel_id, conn);
        }
    }
}

void FoxgloveWsServer::OnConnect(mg_connection* /*conn*/) {}

void FoxgloveWsServer::OnReady(mg_connection* conn) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clients_.emplace(conn, ClientInfo{});
    }
    SendServerInfo(conn);
    SendAdvertiseAll(conn);
}

void FoxgloveWsServer::OnClose(const mg_connection* conn) {
    std::vector<ChannelId> channels;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = clients_.find(const_cast<mg_connection*>(conn));
        if (it == clients_.end()) {
            return;
        }
        for (const auto& [channel_id, _] : it->second.subscriptions_by_channel) {
            channels.push_back(channel_id);
        }
        clients_.erase(it);
    }
    if (unsubscribe_handler_) {
        auto* mutable_conn = const_cast<mg_connection*>(conn);
        for (ChannelId channel_id : channels) {
            unsubscribe_handler_(channel_id, mutable_conn);
        }
    }
}

bool FoxgloveWsServer::OnData(mg_connection* conn, int bits, char* data,
                              size_t data_len) {
    const int opcode = bits & 0xf;
    if (opcode == MG_WEBSOCKET_OPCODE_TEXT) {
        HandleTextMessage(conn, data, data_len);
    } else if (opcode == MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE) {
        return false;
    }
    // Ignore client binary (clientPublish not in MVP).
    return true;
}

int FoxgloveWsServer::ConnectCallback(const mg_connection* conn,
                                      void* user_data) {
    auto* self = static_cast<FoxgloveWsServer*>(user_data);
    self->OnConnect(const_cast<mg_connection*>(conn));
    return 0;  // accept
}

void FoxgloveWsServer::ReadyCallback(mg_connection* conn, void* user_data) {
    static_cast<FoxgloveWsServer*>(user_data)->OnReady(conn);
}

int FoxgloveWsServer::DataCallback(mg_connection* conn, int bits, char* data,
                                   size_t data_len, void* user_data) {
    return static_cast<FoxgloveWsServer*>(user_data)->OnData(conn, bits, data,
                                                             data_len)
               ? 1
               : 0;
}

void FoxgloveWsServer::CloseCallback(const mg_connection* conn,
                                     void* user_data) {
    static_cast<FoxgloveWsServer*>(user_data)->OnClose(conn);
}

}  // namespace foxglove
}  // namespace tools
}  // namespace autolink
