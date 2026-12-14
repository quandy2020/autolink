/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "autolink/tools/bridge/bridge_protocol.hpp"

namespace autolink {
namespace tools {
namespace bridge {

inline uint32_t ReadUint32LE(const char* buf) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(buf);
    return static_cast<uint32_t>(bytes[0]) |
           (static_cast<uint32_t>(bytes[1]) << 8) |
           (static_cast<uint32_t>(bytes[2]) << 16) |
           (static_cast<uint32_t>(bytes[3]) << 24);
}

inline void WriteUint32LE(uint8_t* buf, uint32_t val) {
    buf[0] = static_cast<uint8_t>(val & 0xff);
    buf[1] = static_cast<uint8_t>((val >> 8) & 0xff);
    buf[2] = static_cast<uint8_t>((val >> 16) & 0xff);
    buf[3] = static_cast<uint8_t>((val >> 24) & 0xff);
}

inline void WriteUint64LE(uint8_t* buf, uint64_t val) {
    for (int i = 0; i < 8; ++i) {
        buf[i] = static_cast<uint8_t>((val >> (8 * i)) & 0xff);
    }
}

inline constexpr char kAssetBackpressure[] =
    "Asset response queue is full. Retry after reading pending responses.";

inline std::optional<uint32_t> BinaryAssetRequestId(
    const nlohmann::json& request) {
    if (!request.contains("op") || request["op"] != "fetchAsset" ||
        !request.contains("encoding") || request["encoding"] != "binary") {
        return std::nullopt;
    }
    const auto id = request.find("requestId");
    if (id == request.end() || !id->is_number_unsigned() ||
        id->get<uint64_t>() > std::numeric_limits<uint32_t>::max()) {
        return std::nullopt;
    }
    return id->get<uint32_t>();
}

inline std::string AssetResponse(uint32_t id, std::string_view bytes,
                                 std::string_view error) {
    std::string response(10, '\0');
    auto* header = reinterpret_cast<uint8_t*>(response.data());
    header[0] = static_cast<uint8_t>(BinaryOpcode::ASSET_RESPONSE);
    WriteUint32LE(header + 1, id);
    header[5] = error.empty() ? 0 : 1;
    WriteUint32LE(header + 6, static_cast<uint32_t>(error.size()));
    response.append(error.empty() ? bytes : error);
    return response;
}

inline nlohmann::json ChannelToJson(const Channel& c) {
    nlohmann::json j = {
        {"id", c.id},
        {"topic", c.topic},
        {"encoding", c.encoding},
        {"schemaName", c.schema_name},
        {"schema", c.schema},
    };
    if (c.schema_encoding.has_value()) {
        j["schemaEncoding"] = *c.schema_encoding;
    }
    if (!c.protobuf_schema.empty()) {
        j["protobufSchema"] = c.protobuf_schema;
    }
    return j;
}

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
