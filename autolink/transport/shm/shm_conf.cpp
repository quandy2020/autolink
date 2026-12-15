/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *****************************************************************************/

#include "autolink/transport/shm/shm_conf.hpp"

#include <algorithm>
#include <cstdlib>

#include "autolink/common/log.hpp"

namespace autolink {
namespace transport {
namespace {

uint64_t ParseByteSize(const char* text) {
    if (text == nullptr || *text == '\0') {
        return 0;
    }
    char* end = nullptr;
    const double value = std::strtod(text, &end);
    if (end == text || value <= 0.0) {
        return 0;
    }
    while (*end == ' ') {
        ++end;
    }
    uint64_t mul = 1;
    if (*end == 'k' || *end == 'K') {
        mul = 1024ull;
    } else if (*end == 'm' || *end == 'M') {
        mul = 1024ull * 1024ull;
    } else if (*end == 'g' || *end == 'G') {
        mul = 1024ull * 1024ull * 1024ull;
    }
    return static_cast<uint64_t>(value * static_cast<double>(mul));
}

}  // namespace

ShmConf::ShmConf() {
    Update(MESSAGE_SIZE_16K);
}

ShmConf::ShmConf(const uint64_t& real_msg_size) {
    Update(real_msg_size);
}

ShmConf::~ShmConf() {}

void ShmConf::Update(const uint64_t& real_msg_size) {
    ceiling_msg_size_ = GetCeilingMessageSize(real_msg_size);
    block_buf_size_ = GetBlockBufSize(ceiling_msg_size_);
    block_num_ = GetBlockNum(ceiling_msg_size_);
    managed_shm_size_ = EXTRA_SIZE + STATE_SIZE +
                        (BLOCK_SIZE + block_buf_size_) * block_num_ +
                        (BLOCK_SIZE + ARENA_MESSAGE_SIZE) * ARENA_BLOCK_NUM;
}

const uint64_t ShmConf::EXTRA_SIZE = 1024 * 4;
const uint64_t ShmConf::STATE_SIZE = 1024;
const uint64_t ShmConf::BLOCK_SIZE = 1024;
const uint64_t ShmConf::MESSAGE_INFO_SIZE = 1024;

const uint32_t ShmConf::ARENA_BLOCK_NUM = 512;
const uint64_t ShmConf::ARENA_MESSAGE_SIZE = 1024;

const uint32_t ShmConf::BLOCK_NUM_16K = 512;
const uint64_t ShmConf::MESSAGE_SIZE_16K = 1024 * 16;

const uint32_t ShmConf::BLOCK_NUM_128K = 128;
const uint64_t ShmConf::MESSAGE_SIZE_128K = 1024 * 128;

const uint32_t ShmConf::BLOCK_NUM_1M = 64;
const uint64_t ShmConf::MESSAGE_SIZE_1M = 1024 * 1024;

const uint32_t ShmConf::BLOCK_NUM_8M = 32;
const uint64_t ShmConf::MESSAGE_SIZE_8M = 1024 * 1024 * 8;

const uint32_t ShmConf::BLOCK_NUM_16M = 16;
const uint64_t ShmConf::MESSAGE_SIZE_16M = 1024 * 1024 * 16;

const uint32_t ShmConf::BLOCK_NUM_64M = 16;
const uint64_t ShmConf::MESSAGE_SIZE_64M = 1024ull * 1024ull * 64ull;

const uint32_t ShmConf::BLOCK_NUM_128M = 8;
const uint64_t ShmConf::MESSAGE_SIZE_128M = 1024ull * 1024ull * 128ull;

// OccupancyGrid ~50 MiB; Voxel-SLAM /map_pmap can exceed 64 MiB.
// Ceiling tracks real_msg_size; default max is 256 MiB.
const uint32_t ShmConf::BLOCK_NUM_MORE = 8;
const uint64_t ShmConf::MESSAGE_SIZE_MORE = 1024ull * 1024ull * 256ull;

uint64_t ShmConf::MaxCeilingMessageSize() {
    if (const char* env = std::getenv("AUTOLINK_SHM_MAX_MSG_SIZE")) {
        const uint64_t from_env = ParseByteSize(env);
        if (from_env >= MESSAGE_SIZE_16M) {
            return from_env;
        }
    }
    return MESSAGE_SIZE_MORE;
}

uint64_t ShmConf::GetCeilingMessageSize(const uint64_t& real_msg_size) {
    uint64_t ceiling_msg_size = MESSAGE_SIZE_16K;
    if (real_msg_size <= MESSAGE_SIZE_16K) {
        ceiling_msg_size = MESSAGE_SIZE_16K;
    } else if (real_msg_size <= MESSAGE_SIZE_128K) {
        ceiling_msg_size = MESSAGE_SIZE_128K;
    } else if (real_msg_size <= MESSAGE_SIZE_1M) {
        ceiling_msg_size = MESSAGE_SIZE_1M;
    } else if (real_msg_size <= MESSAGE_SIZE_8M) {
        ceiling_msg_size = MESSAGE_SIZE_8M;
    } else if (real_msg_size <= MESSAGE_SIZE_64M) {
        // Skip the 16 MiB tier: Voxel-SLAM maps grow through it and Foxglove
        // holds all 16 blocks. 8–64 MiB uses 64 MiB blocks.
        ceiling_msg_size = MESSAGE_SIZE_64M;
    } else if (real_msg_size <= MESSAGE_SIZE_128M) {
        ceiling_msg_size = MESSAGE_SIZE_128M;
    } else {
        const uint64_t max_c = MaxCeilingMessageSize();
        // Exact real_msg_size recreates SHM on every growing /argus/cloud_map
        // write; Autoviz then reads a truncated previous mapping.
        constexpr uint64_t kBucket = 16ull * 1024ull * 1024ull;
        uint64_t rounded =
            ((real_msg_size + kBucket - 1ull) / kBucket) * kBucket;
        if (rounded < real_msg_size) {
            rounded = max_c;
        }
        ceiling_msg_size = std::min(rounded, max_c);
    }
    return ceiling_msg_size;
}

uint64_t ShmConf::GetBlockBufSize(const uint64_t& ceiling_msg_size) {
    return ceiling_msg_size + MESSAGE_INFO_SIZE;
}

uint32_t ShmConf::GetBlockNum(const uint64_t& ceiling_msg_size) {
    uint32_t num = 0;
    switch (ceiling_msg_size) {
        case MESSAGE_SIZE_16K:
            num = BLOCK_NUM_16K;
            break;
        case MESSAGE_SIZE_128K:
            num = BLOCK_NUM_128K;
            break;
        case MESSAGE_SIZE_1M:
            num = BLOCK_NUM_1M;
            break;
        case MESSAGE_SIZE_8M:
            num = BLOCK_NUM_8M;
            break;
        case MESSAGE_SIZE_16M:
            num = BLOCK_NUM_16M;
            break;
        case MESSAGE_SIZE_64M:
            num = BLOCK_NUM_64M;
            break;
        case MESSAGE_SIZE_128M:
            num = BLOCK_NUM_128M;
            break;
        case MESSAGE_SIZE_MORE:
            num = BLOCK_NUM_MORE;
            break;
        default:
            if (ceiling_msg_size > MESSAGE_SIZE_16M) {
                // Keep ~1 GiB of block buffers so a 64 MiB occupancy channel
                // does not allocate 32 × 64 MiB.
                constexpr uint64_t kBudget = 1024ull * 1024ull * 1024ull;
                const uint64_t buf = ceiling_msg_size + MESSAGE_INFO_SIZE;
                num = static_cast<uint32_t>(
                    std::max<uint64_t>(4, std::min<uint64_t>(
                                             BLOCK_NUM_64M, kBudget / buf)));
            } else {
                AERROR << "unknown ceiling_msg_size[" << ceiling_msg_size
                       << "]";
            }
            break;
    }
    return num;
}

}  // namespace transport
}  // namespace autolink
