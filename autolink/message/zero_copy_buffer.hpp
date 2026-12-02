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

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace autolink {
namespace message {

// Inline header stored at byte 0 of a SHM block for variable-size zero-copy
// payloads. Strictly standard-layout and trivially copyable for cross-process
// SHM safety.
struct alignas(8) ZeroCopyHeader {
    static constexpr uint64_t kMagic = 0x414C5A4350425546ULL;  // "ALZCPBUF"

    uint64_t magic = kMagic;
    uint64_t seq = 0;
    uint64_t timestamp = 0;
    uint64_t aux = 0;
    uint64_t payload_size = 0;
    uint64_t capacity = 0;
};

static_assert(std::is_trivially_copyable<ZeroCopyHeader>::value &&
                  std::is_standard_layout<ZeroCopyHeader>::value,
              "ZeroCopyHeader must be trivially copyable and standard layout");

// Variable-size zero-copy payload handle backed either directly by a
// reference-counted SHM chunk (zero serialization, zero copy across processes)
// or by a local heap buffer (for in-process-only or standalone usage).
class ZeroCopyBuffer
{
public:
    ZeroCopyBuffer() : header_(&local_header_) {}

    explicit ZeroCopyBuffer(size_t payload_bytes)
        : header_(&local_header_), local_storage_(payload_bytes) {
        local_header_.payload_size = payload_bytes;
        local_header_.capacity = payload_bytes;
        data_ = local_storage_.data();
    }

    ZeroCopyBuffer(const ZeroCopyBuffer& other)
        : local_header_(*other.header_),
          header_(&local_header_),
          shm_holder_(other.shm_holder_),
          shm_backed_(other.shm_backed_) {
        if (other.is_shm_backed()) {
            header_ = other.header_;
            data_ = other.data_;
        } else {
            local_storage_ = other.local_storage_;
            data_ = local_storage_.data();
        }
    }

    ZeroCopyBuffer& operator=(const ZeroCopyBuffer& other) {
        if (this != &other) {
            local_header_ = *other.header_;
            shm_holder_ = other.shm_holder_;
            shm_backed_ = other.shm_backed_;
            if (other.is_shm_backed()) {
                local_storage_.clear();
                header_ = other.header_;
                data_ = other.data_;
            } else {
                local_storage_ = other.local_storage_;
                header_ = &local_header_;
                data_ = local_storage_.data();
            }
        }
        return *this;
    }

    ZeroCopyBuffer(ZeroCopyBuffer&& other) noexcept
        : local_header_(*other.header_),
          header_(&local_header_),
          local_storage_(std::move(other.local_storage_)),
          shm_holder_(std::move(other.shm_holder_)),
          shm_backed_(other.shm_backed_) {
        if (shm_backed_ || shm_holder_ != nullptr) {
            header_ = other.header_;
            data_ = other.data_;
        } else {
            data_ = local_storage_.data();
        }
        other.header_ = &other.local_header_;
        other.data_ = nullptr;
        other.shm_backed_ = false;
    }

    ZeroCopyBuffer& operator=(ZeroCopyBuffer&& other) noexcept {
        if (this != &other) {
            local_header_ = *other.header_;
            local_storage_ = std::move(other.local_storage_);
            shm_holder_ = std::move(other.shm_holder_);
            shm_backed_ = other.shm_backed_;
            if (shm_backed_ || shm_holder_ != nullptr) {
                header_ = other.header_;
                data_ = other.data_;
            } else {
                header_ = &local_header_;
                data_ = local_storage_.data();
            }
            other.header_ = &other.local_header_;
            other.data_ = nullptr;
            other.shm_backed_ = false;
        }
        return *this;
    }

    // Constructs a zero-copy view directly over an owned SHM block.
    // `holder` keeps the underlying SHM ReadableBlock read-lock alive until
    // the last shared_ptr<ZeroCopyBuffer> is destroyed.
    static std::shared_ptr<ZeroCopyBuffer> FromShmBlock(
        std::shared_ptr<void> holder, uint8_t* block_buf,
        uint64_t total_bytes) {
        if (block_buf == nullptr || total_bytes < sizeof(ZeroCopyHeader)) {
            return nullptr;
        }
        auto* hdr = reinterpret_cast<ZeroCopyHeader*>(block_buf);
        if (hdr->magic != ZeroCopyHeader::kMagic ||
            sizeof(ZeroCopyHeader) + hdr->payload_size > total_bytes) {
            return nullptr;
        }
        auto view = std::make_shared<ZeroCopyBuffer>();
        view->shm_holder_ = std::move(holder);
        view->header_ = hdr;
        view->data_ = block_buf + sizeof(ZeroCopyHeader);
        return view;
    }

    // Initializes a writable zero-copy view over an acquired SHM write block.
    static ZeroCopyBuffer AttachWritableShm(uint8_t* block_buf,
                                            size_t payload_capacity,
                                            size_t initial_size) {
        ZeroCopyBuffer view;
        auto* hdr = reinterpret_cast<ZeroCopyHeader*>(block_buf);
        hdr->magic = ZeroCopyHeader::kMagic;
        hdr->seq = 0;
        hdr->timestamp = 0;
        hdr->aux = 0;
        hdr->payload_size =
            initial_size <= payload_capacity ? initial_size : payload_capacity;
        hdr->capacity = payload_capacity;
        view.header_ = hdr;
        view.data_ = block_buf + sizeof(ZeroCopyHeader);
        view.shm_backed_ = true;
        return view;
    }

    uint8_t* data() {
        return data_;
    }
    const uint8_t* data() const {
        return data_;
    }

    size_t size() const {
        return static_cast<size_t>(header_->payload_size);
    }
    size_t capacity() const {
        return static_cast<size_t>(header_->capacity);
    }

    bool resize(size_t n) {
        if (is_shm_backed()) {
            if (n > header_->capacity) {
                return false;
            }
            header_->payload_size = n;
            return true;
        }
        local_storage_.resize(n);
        data_ = local_storage_.data();
        local_header_.payload_size = n;
        local_header_.capacity = local_storage_.capacity();
        return true;
    }

    uint64_t seq() const {
        return header_->seq;
    }
    void set_seq(uint64_t v) {
        header_->seq = v;
    }

    uint64_t timestamp() const {
        return header_->timestamp;
    }
    void set_timestamp(uint64_t v) {
        header_->timestamp = v;
    }

    uint64_t aux() const {
        return header_->aux;
    }
    void set_aux(uint64_t v) {
        header_->aux = v;
    }

    bool is_shm_backed() const {
        return shm_backed_ || shm_holder_ != nullptr;
    }

    size_t WireBytes() const {
        return sizeof(ZeroCopyHeader) + static_cast<size_t>(header_->payload_size);
    }

    // Fallback serializer interface so ZeroCopyBuffer also satisfies
    // HasSerializer<T> (for RTPS / record / non-SHM paths).
    static std::string TypeName() {
        return "autolink.message.ZeroCopyBuffer";
    }
    size_t ByteSizeLong() const {
        return WireBytes();
    }
    bool SerializeToArray(void* out, int size) const {
        const size_t need = WireBytes();
        if (out == nullptr || size < 0 || static_cast<size_t>(size) < need) {
            return false;
        }
        std::memcpy(out, header_, sizeof(ZeroCopyHeader));
        if (header_->payload_size > 0 && data_ != nullptr) {
            std::memcpy(static_cast<uint8_t*>(out) + sizeof(ZeroCopyHeader),
                        data_, static_cast<size_t>(header_->payload_size));
        }
        return true;
    }
    bool ParseFromArray(const void* in, int size) {
        if (in == nullptr || size < static_cast<int>(sizeof(ZeroCopyHeader))) {
            return false;
        }
        ZeroCopyHeader hdr;
        std::memcpy(&hdr, in, sizeof(ZeroCopyHeader));
        if (hdr.magic != ZeroCopyHeader::kMagic ||
            sizeof(ZeroCopyHeader) + hdr.payload_size >
                static_cast<size_t>(size)) {
            return false;
        }
        shm_holder_.reset();
        shm_backed_ = false;
        local_header_ = hdr;
        local_storage_.resize(static_cast<size_t>(hdr.payload_size));
        if (hdr.payload_size > 0) {
            std::memcpy(local_storage_.data(),
                        static_cast<const uint8_t*>(in) + sizeof(ZeroCopyHeader),
                        static_cast<size_t>(hdr.payload_size));
        }
        header_ = &local_header_;
        data_ = local_storage_.data();
        return true;
    }
    bool SerializeToString(std::string* out) const {
        if (out == nullptr) {
            return false;
        }
        out->resize(WireBytes());
        return SerializeToArray(const_cast<char*>(out->data()),
                                static_cast<int>(out->size()));
    }
    bool ParseFromString(const std::string& in) {
        return ParseFromArray(in.data(), static_cast<int>(in.size()));
    }

private:
    ZeroCopyHeader local_header_;
    ZeroCopyHeader* header_ = nullptr;
    uint8_t* data_ = nullptr;
    std::vector<uint8_t> local_storage_;
    std::shared_ptr<void> shm_holder_;
    bool shm_backed_ = false;
};

}  // namespace message
}  // namespace autolink
