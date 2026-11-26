/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *
 * WebSocket bridge protocol constants compatible with foxglove.websocket.v1
 * (public wire format). Implemented in-tree with civetweb; no Foxglove SDK.
 *****************************************************************************/

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace autolink {
namespace tools {
namespace foxglove {

constexpr char kSubprotocol[] = "foxglove.websocket.v1";
constexpr uint16_t kDefaultPort = 8765;

using ChannelId = uint32_t;
using SubscriptionId = uint32_t;

enum class BinaryOpcode : uint8_t {
    MESSAGE_DATA = 1,
};

struct ChannelWithoutId {
    std::string topic;
    std::string encoding;
    std::string schema_name;
    std::string schema;  // base64-encoded FileDescriptorSet for protobuf
    std::optional<std::string> schema_encoding;
};

struct Channel : ChannelWithoutId {
    ChannelId id = 0;

    Channel() = default;
    Channel(ChannelId channel_id, ChannelWithoutId ch)
        : ChannelWithoutId(std::move(ch)), id(channel_id) {}
};

struct BridgeOptions {
    std::string host = "0.0.0.0";
    uint16_t port = kDefaultPort;
    /** "protobuf" (default) or "json". */
    std::string encoding = "protobuf";
    std::string server_name = "autolink_bridge";
};

}  // namespace foxglove
}  // namespace tools
}  // namespace autolink
