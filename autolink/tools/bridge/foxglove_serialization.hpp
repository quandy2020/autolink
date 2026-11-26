/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <cstdint>
#include <cstring>

#include <nlohmann/json.hpp>

#include "autolink/tools/bridge/foxglove_common.hpp"

namespace autolink {
namespace tools {
namespace foxglove {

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
    return j;
}

}  // namespace foxglove
}  // namespace tools
}  // namespace autolink
