/******************************************************************************
 * Copyright 2026 The Openbot Authors (duyongquan)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *****************************************************************************/

#include "autolink/record/file/chunk_codec.hpp"

#include <cstdint>
#include <cstring>
#include <limits>

#include <bzlib.h>
#include <lz4.h>

#include "autolink/common/log.hpp"

namespace autolink {
namespace record {
namespace {

constexpr size_t kSizePrefix = 8;
constexpr uint64_t kMaxUncompressed = 512ull * 1024ull * 1024ull;

void PutU64Le(char* out, uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        out[i] = static_cast<char>((value >> (8 * i)) & 0xff);
    }
}

bool GetU64Le(const char* in, size_t size, uint64_t* value) {
    if (size < kSizePrefix || value == nullptr) {
        return false;
    }
    uint64_t decoded = 0;
    for (int i = 0; i < 8; ++i) {
        decoded |= static_cast<uint64_t>(static_cast<unsigned char>(in[i]))
                   << (8 * i);
    }
    *value = decoded;
    return true;
}

bool CompressLz4(const std::string& src, std::string* dst) {
    if (src.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        AERROR << "LZ4 source larger than INT_MAX";
        return false;
    }
    const int bound = LZ4_compressBound(static_cast<int>(src.size()));
    dst->assign(kSizePrefix + static_cast<size_t>(bound), '\0');
    PutU64Le(&(*dst)[0], src.size());
    const int written = LZ4_compress_default(
        src.data(), &(*dst)[kSizePrefix], static_cast<int>(src.size()), bound);
    if (written <= 0) {
        AERROR << "LZ4_compress_default failed";
        return false;
    }
    dst->resize(kSizePrefix + static_cast<size_t>(written));
    return true;
}

bool DecompressLz4(const std::string& src, std::string* dst) {
    uint64_t raw_size = 0;
    if (!GetU64Le(src.data(), src.size(), &raw_size) ||
        raw_size > kMaxUncompressed) {
        AERROR << "LZ4 uncompressed size missing or too large: " << raw_size;
        return false;
    }
    if (raw_size > static_cast<uint64_t>(std::numeric_limits<int>::max()) ||
        src.size() - kSizePrefix >
            static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    if (raw_size == 0) {
        dst->clear();
        return true;
    }
    dst->assign(static_cast<size_t>(raw_size), '\0');
    const int decoded = LZ4_decompress_safe(
        src.data() + kSizePrefix, &(*dst)[0],
        static_cast<int>(src.size() - kSizePrefix),
        static_cast<int>(raw_size));
    if (decoded < 0 || static_cast<uint64_t>(decoded) != raw_size) {
        AERROR << "LZ4_decompress_safe failed, decoded=" << decoded
               << " expect=" << raw_size;
        return false;
    }
    return true;
}

bool CompressBz2(const std::string& src, std::string* dst) {
    if (src.size() > std::numeric_limits<unsigned int>::max()) {
        return false;
    }
    unsigned int dest_len =
        static_cast<unsigned int>(src.size() + src.size() / 100 + 600);
    dst->assign(kSizePrefix + dest_len, '\0');
    PutU64Le(&(*dst)[0], src.size());
    const int rc = BZ2_bzBuffToBuffCompress(
        &(*dst)[kSizePrefix], &dest_len, const_cast<char*>(src.data()),
        static_cast<unsigned int>(src.size()), 9, 0, 30);
    if (rc != BZ_OK) {
        AERROR << "BZ2_bzBuffToBuffCompress failed, rc=" << rc;
        return false;
    }
    dst->resize(kSizePrefix + dest_len);
    return true;
}

bool DecompressBz2(const std::string& src, std::string* dst) {
    uint64_t raw_size = 0;
    if (!GetU64Le(src.data(), src.size(), &raw_size) ||
        raw_size > kMaxUncompressed ||
        raw_size > std::numeric_limits<unsigned int>::max() ||
        src.size() - kSizePrefix >
            std::numeric_limits<unsigned int>::max()) {
        AERROR << "BZ2 uncompressed size missing or too large: " << raw_size;
        return false;
    }
    unsigned int dest_len = static_cast<unsigned int>(raw_size);
    dst->assign(static_cast<size_t>(raw_size), '\0');
    const int rc = BZ2_bzBuffToBuffDecompress(
        &(*dst)[0], &dest_len,
        const_cast<char*>(src.data() + kSizePrefix),
        static_cast<unsigned int>(src.size() - kSizePrefix), 0, 0);
    if (rc != BZ_OK || dest_len != raw_size) {
        AERROR << "BZ2_bzBuffToBuffDecompress failed, rc=" << rc;
        return false;
    }
    return true;
}

}  // namespace

bool CompressChunkBody(proto::CompressType type, const std::string& src,
                       std::string* dst) {
    if (dst == nullptr) {
        return false;
    }
    switch (type) {
        case proto::CompressType::COMPRESS_NONE:
            *dst = src;
            return true;
        case proto::CompressType::COMPRESS_LZ4:
            return CompressLz4(src, dst);
        case proto::CompressType::COMPRESS_BZ2:
            return CompressBz2(src, dst);
        default:
            AERROR << "Unknown record compress type: " << type;
            return false;
    }
}

bool DecompressChunkBody(proto::CompressType type, const std::string& src,
                         std::string* dst) {
    if (dst == nullptr) {
        return false;
    }
    switch (type) {
        case proto::CompressType::COMPRESS_NONE:
            *dst = src;
            return true;
        case proto::CompressType::COMPRESS_LZ4:
            return DecompressLz4(src, dst);
        case proto::CompressType::COMPRESS_BZ2:
            return DecompressBz2(src, dst);
        default:
            AERROR << "Unknown record compress type: " << type;
            return false;
    }
}

}  // namespace record
}  // namespace autolink
