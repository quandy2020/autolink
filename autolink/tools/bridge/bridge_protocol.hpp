/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *
 * Autolink WebSocket protocol.
 *****************************************************************************/

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace autolink {
namespace tools {
namespace bridge {

constexpr char kSubprotocol[] = "autolink.websocket.v1";
constexpr char kFoxgloveSubprotocol[] = "foxglove.websocket.v1";
constexpr uint16_t kDefaultPort = 8765;

using ChannelId = uint32_t;
using SubscriptionId = uint32_t;

enum class BinaryOpcode : uint8_t {
    MESSAGE_DATA = 1,
    TIME = 2,
    SERVICE_CALL_RESPONSE = 3,
    ASSET_RESPONSE = 4,
};

enum class ClientOpcode : uint8_t {
    MESSAGE_DATA = 1,
    SERVICE_CALL_REQUEST = 2,
    ACKNOWLEDGED_MESSAGE_DATA = 3,
    TIMED_MESSAGE_DATA = 4,
};

struct ReaderQos {
    uint32_t depth = 1;
    bool best_effort = false;
    bool transient_local = false;

    bool operator!=(const ReaderQos& other) const {
        return depth != other.depth || best_effort != other.best_effort ||
               transient_local != other.transient_local;
    }
};

struct ChannelWithoutId {
    std::string topic;
    std::string encoding;
    std::string schema_name;
    std::string schema;  // base64-encoded FileDescriptorSet for protobuf
    std::optional<std::string> schema_encoding;
    std::string protobuf_schema;  // Optional alternative for JSON channels.
    bool retain_latest = false;
    std::optional<ReaderQos> reader_qos = std::nullopt;
};

struct Channel : ChannelWithoutId {
    ChannelId id = 0;

    Channel() = default;
    Channel(ChannelId channel_id, ChannelWithoutId ch)
        : ChannelWithoutId(std::move(ch)), id(channel_id) {}
};

using GraphEdges = std::map<std::string, std::set<std::string>>;

struct ConnectionGraph {
    std::set<std::string> nodes;
    GraphEdges publishers;
    GraphEdges subscribers;
    GraphEdges services;
    GraphEdges service_callers;
};

struct BridgeOptions {
    static constexpr unsigned kMinSendTimeoutMs = 100;
    static constexpr unsigned kMaxSendTimeoutMs = 30'000;
    static constexpr unsigned kMaxServiceThreads = 16;
    std::string host = "127.0.0.1";
    uint16_t port = kDefaultPort;
    /** "autolink" or "foxglove". Exactly one subprotocol is offered. */
    std::string subprotocol = "autolink";
    /** "protobuf" (default) or "json". */
    std::string encoding = "protobuf";
    std::string server_name = "autolink_bridge";
    std::vector<std::string> capabilities;
    std::vector<std::string> topic_whitelist;
    std::vector<std::string> service_whitelist;
    std::vector<std::string> call_service_whitelist;
    std::vector<std::string> client_topic_whitelist;
    std::vector<std::string> parameter_whitelist;
    std::string descriptor_set;
    std::string asset_root;
    std::vector<std::string> asset_uri_allowlist;
    std::vector<std::string> allowed_origins;
    std::string tls_certificate;
    std::string auth_token_file;
    bool allow_browser_token = false;
    bool allow_parameter_write = false;
    bool allow_parameter_read = true;
    bool allow_parameter_subscribe = true;
    bool publish_time = false;
    bool system_info = false;
    bool client_count = false;
    bool allow_raw_topics = false;
    bool allow_raw_publish = false;
    size_t send_buffer_limit = 10'000'000;
    unsigned send_timeout_ms = 2000;
    bool prioritize_control = false;
    unsigned num_threads = 4;
    unsigned service_threads = 2;
    unsigned max_clients = 0;
    bool connection_graph = true;
};

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
