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
#include <memory>
#include <type_traits>
#include <utility>

#include "autolink/message/zero_copy_buffer.hpp"
#include "autolink/transport/shm/segment.hpp"

namespace autolink {
namespace transport {

template <typename M>
class Transmitter;
template <typename M>
class ShmTransmitter;
template <typename M>
class HybridTransmitter;

// Move-only RAII write handle inspired by iceoryx's `Sample<T>`.
// Obtained via `Writer<M>::Loan()` and committed via `Writer<M>::Publish()`.
// When SHM-backed, the user writes directly into shared memory with zero
// serialization and zero copies; destroying an unpublished LoanedMessage
// automatically releases the SHM chunk write-lock so blocks never leak.
template <typename M>
class LoanedMessage
{
public:
    LoanedMessage() = default;

    ~LoanedMessage() {
        Reset();
    }

    LoanedMessage(const LoanedMessage&) = delete;
    LoanedMessage& operator=(const LoanedMessage&) = delete;

    LoanedMessage(LoanedMessage&& other) noexcept
        : segment_(std::move(other.segment_)),
          wb_(other.wb_),
          shm_active_(other.shm_active_),
          ptr_(other.ptr_),
          local_msg_(std::move(other.local_msg_)),
          shm_buf_view_(std::move(other.shm_buf_view_)) {
        other.shm_active_ = false;
        other.ptr_ = nullptr;
        other.wb_ = WritableBlock{};
        if constexpr (std::is_same<M, message::ZeroCopyBuffer>::value) {
            if (shm_active_) {
                ptr_ = &shm_buf_view_;
            }
        }
    }

    LoanedMessage& operator=(LoanedMessage&& other) noexcept {
        if (this != &other) {
            Reset();
            segment_ = std::move(other.segment_);
            wb_ = other.wb_;
            shm_active_ = other.shm_active_;
            ptr_ = other.ptr_;
            local_msg_ = std::move(other.local_msg_);
            shm_buf_view_ = std::move(other.shm_buf_view_);
            other.shm_active_ = false;
            other.ptr_ = nullptr;
            other.wb_ = WritableBlock{};
            if constexpr (std::is_same<M, message::ZeroCopyBuffer>::value) {
                if (shm_active_) {
                    ptr_ = &shm_buf_view_;
                }
            }
        }
        return *this;
    }

    explicit operator bool() const {
        return ptr_ != nullptr;
    }

    M* get() {
        return ptr_;
    }
    const M* get() const {
        return ptr_;
    }
    M* operator->() {
        return ptr_;
    }
    const M* operator->() const {
        return ptr_;
    }
    M& operator*() {
        return *ptr_;
    }
    const M& operator*() const {
        return *ptr_;
    }

    bool is_shm_backed() const {
        return shm_active_;
    }

    void Reset() {
        if (shm_active_ && segment_ != nullptr) {
            segment_->ReleaseWrittenBlock(wb_, /*published=*/false);
        }
        shm_active_ = false;
        segment_.reset();
        wb_ = WritableBlock{};
        local_msg_.reset();
        ptr_ = nullptr;
    }

private:
    friend class Transmitter<M>;
    friend class ShmTransmitter<M>;
    friend class HybridTransmitter<M>;

    // Used internally by ShmTransmitter::Loan for trivially-copyable POD types.
    static LoanedMessage FromShmPod(SegmentPtr seg, const WritableBlock& wb) {
        LoanedMessage loan;
        loan.segment_ = std::move(seg);
        loan.wb_ = wb;
        loan.shm_active_ = true;
        loan.ptr_ = reinterpret_cast<M*>(wb.buf);
        return loan;
    }

    // Used internally by ShmTransmitter::Loan for variable-size ZeroCopyBuffer.
    static LoanedMessage FromShmBuffer(SegmentPtr seg, const WritableBlock& wb,
                                       size_t payload_cap,
                                       size_t initial_size) {
        LoanedMessage loan;
        loan.segment_ = std::move(seg);
        loan.wb_ = wb;
        loan.shm_active_ = true;
        if constexpr (std::is_same<M, message::ZeroCopyBuffer>::value) {
            loan.shm_buf_view_ = message::ZeroCopyBuffer::AttachWritableShm(
                wb.buf, payload_cap, initial_size);
            loan.ptr_ = &loan.shm_buf_view_;
        }
        return loan;
    }

    // Used internally when publishing to in-process-only subscribers (no SHM).
    static LoanedMessage FromLocal(std::shared_ptr<M> msg) {
        LoanedMessage loan;
        loan.local_msg_ = std::move(msg);
        loan.ptr_ = loan.local_msg_.get();
        return loan;
    }

    // Detaches the SHM write block for commit in ShmTransmitter::PublishLoan.
    WritableBlock ReleaseShmOwnership() {
        shm_active_ = false;
        ptr_ = nullptr;
        WritableBlock out = wb_;
        wb_ = WritableBlock{};
        segment_.reset();
        return out;
    }

    std::shared_ptr<M> TakeLocal() {
        ptr_ = nullptr;
        return std::move(local_msg_);
    }

    SegmentPtr segment_;
    WritableBlock wb_;
    bool shm_active_ = false;
    M* ptr_ = nullptr;
    std::shared_ptr<M> local_msg_;
    // Only populated when M == message::ZeroCopyBuffer and shm_active_ == true.
    typename std::conditional<std::is_same<M, message::ZeroCopyBuffer>::value,
                              message::ZeroCopyBuffer, char>::type
        shm_buf_view_{};
};

}  // namespace transport
}  // namespace autolink
