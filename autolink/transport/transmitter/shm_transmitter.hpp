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

#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <type_traits>

#include "autolink/common/global_data.hpp"
#include "autolink/common/log.hpp"
#include "autolink/common/util.hpp"
#include "autolink/message/arena_message_wrapper.hpp"
#include "autolink/message/message_traits.hpp"
#include "autolink/transport/shm/notifier_factory.hpp"
#include "autolink/transport/shm/protobuf_arena_manager.hpp"
#include "autolink/transport/shm/readable_info.hpp"
#include "autolink/transport/shm/segment_factory.hpp"
#include "autolink/transport/transmitter/transmitter.hpp"

namespace autolink {
namespace transport {

template <typename T, typename U>
struct type_check : std::is_same<typename std::decay<T>::type, U>::type {};

template <typename M>
class ShmTransmitter : public Transmitter<M>
{
public:
    using MessagePtr = std::shared_ptr<M>;

    explicit ShmTransmitter(const RoleAttributes& attr);
    virtual ~ShmTransmitter();

    void Enable() override;
    void Disable() override;

    void Enable(const RoleAttributes& opposite_attr) override;
    void Disable(const RoleAttributes& opposite_attr) override;

    using Transmitter<M>::Transmit;
    bool Transmit(const MessagePtr& msg, const MessageInfo& msg_info) override;

    bool AcquireMessage(std::shared_ptr<M>& msg) override;

    // iceoryx-style zero-copy SHM loan / publish for trivially-copyable POD
    // types and variable-size ZeroCopyBuffer.
    LoanedMessage<M> Loan(size_t payload_bytes = 0) override;
    using Transmitter<M>::Publish;
    bool Publish(LoanedMessage<M>&& loan, const MessageInfo& msg_info) override;
    bool PublishWithLocalRef(LoanedMessage<M>&& loan,
                             const MessageInfo& msg_info,
                             std::shared_ptr<M>* local_zero_copy_out);

private:
    bool Transmit(const M& msg, const MessageInfo& msg_info);

    SegmentPtr segment_;
    uint64_t channel_id_;
    uint64_t host_id_;
    NotifierPtr notifier_;
    std::atomic<int> serialized_receiver_count_;
    std::atomic<int> arena_receiver_count_;
    bool arena_transmit_;
};

template <typename M>
bool ShmTransmitter<M>::AcquireMessage(std::shared_ptr<M>& msg) {
    if (this->enabled_) {
        auto msg_o = msg.get();
        auto arena_manager = ProtobufArenaManager::Instance();
        if (!arena_manager->Enable() ||
            !arena_manager->EnableSegment(this->attr_.channel_id())) {
            ADEBUG << "arena manager enable failed.";
            return false;
        }
        arena_manager->AcquireArenaMessage(channel_id_, msg);
        if (msg.get() != msg_o) {
            return true;
        } else {
            return false;
        }
    }
    return false;
}

template <typename M>
ShmTransmitter<M>::ShmTransmitter(const RoleAttributes& attr)
    : Transmitter<M>(attr),
      segment_(nullptr),
      channel_id_(attr.channel_id()),
      notifier_(nullptr),
      serialized_receiver_count_(0),
      arena_receiver_count_(0) {
    host_id_ = common::Hash(attr.host_ip());
    arena_transmit_ = common::GlobalData::Instance()->IsChannelEnableArenaShm(
                          this->attr_.channel_id()) &&
                      !type_check<M, message::RawMessage>::value &&
                      !type_check<M, message::PyMessageWrap>::value;
}

template <typename M>
ShmTransmitter<M>::~ShmTransmitter() {
    Disable();
}

template <typename M>
void ShmTransmitter<M>::Enable(const RoleAttributes& opposite_attr) {
    if (arena_transmit_) {
        if (opposite_attr.message_type() ==
                message::MessageType<message::RawMessage>() ||
            opposite_attr.message_type() ==
                message::MessageType<message::PyMessageWrap>()) {
            serialized_receiver_count_.fetch_add(1);
        } else {
            arena_receiver_count_.fetch_add(1);
        }
    } else {
        serialized_receiver_count_.fetch_add(1);
    }
    if (!this->enabled_) {
        this->Enable();
    }
}

template <typename M>
void ShmTransmitter<M>::Disable(const RoleAttributes& opposite_attr) {
    if (this->enabled_) {
        if (arena_transmit_) {
            if (opposite_attr.message_type() ==
                    message::MessageType<message::RawMessage>() ||
                opposite_attr.message_type() ==
                    message::MessageType<message::PyMessageWrap>()) {
                serialized_receiver_count_.fetch_sub(1);
            } else {
                arena_receiver_count_.fetch_sub(1);
            }
            // Keep SHM enabled once brought up; see serialized path below.
        } else {
            serialized_receiver_count_.fetch_sub(1);
            // Keep SHM enabled once brought up so record playback and other
            // publishers can continue after subscribers disconnect or join late.
        }
    }
}

template <typename M>
void ShmTransmitter<M>::Enable() {
    if (this->enabled_) {
        return;
    }

    if (serialized_receiver_count_.load() == 0 &&
        arena_receiver_count_.load() == 0) {
        // Service/Client channels may start sending before topology callbacks
        // update opposite role counts. Enable eagerly to avoid dropping
        // request/response traffic in local SHM mode.
        ADEBUG << "no discovered shm receiver yet, enable transmitter eagerly.";
    }

    if (arena_transmit_) {
        auto arena_manager = ProtobufArenaManager::Instance();
        if (!arena_manager->Enable() ||
            !arena_manager->EnableSegment(this->attr_.channel_id())) {
            AERROR << "arena manager enable failed.";
            return;
        }
    }

    segment_ = SegmentFactory::CreateSegment(channel_id_);
    notifier_ = NotifierFactory::CreateNotifier();
    this->enabled_ = true;
}

template <typename M>
void ShmTransmitter<M>::Disable() {
    if (this->enabled_) {
        segment_ = nullptr;
        notifier_ = nullptr;
        this->enabled_ = false;
    }
}

template <typename M>
bool ShmTransmitter<M>::Transmit(const MessagePtr& msg,
                                 const MessageInfo& msg_info) {
    return Transmit(*msg, msg_info);
}

template <typename M>
bool ShmTransmitter<M>::Transmit(const M& msg, const MessageInfo& msg_info) {
    if (!this->enabled_) {
        ADEBUG << "not enable.";
        return false;
    }

    ReadableInfo readable_info;
    WritableBlock arena_wb;
    WritableBlock wb;

    readable_info.set_host_id(host_id_);
    readable_info.set_channel_id(channel_id_);
    readable_info.set_arena_block_index(-1);
    readable_info.set_block_index(-1);

    if (arena_transmit_) {
        // std::size_t msg_size = sizeof(message::ArenaMessageWrapper);
        std::size_t msg_size = 1024;
        if (!segment_->AcquireArenaBlockToWrite(msg_size, &arena_wb)) {
            AWARN_EVERY(50) << "acquire block failed.";
            return false;
        }

        ADEBUG << "arena block index: " << arena_wb.index;
        auto arena_manager = ProtobufArenaManager::Instance();
        auto msg_wrapper = arena_manager->CreateMessageWrapper();
        arena_manager->SetMessageChannelId(msg_wrapper.get(), channel_id_);
        M* msg_p;
        // arena_manager->CreateMessage(msg_wrapper.get(), msg);
        if (!message::SerializeToArenaMessageWrapper(msg, msg_wrapper.get(),
                                                     &msg_p)) {
            AERROR << "serialize to arena message wrapper failed.";
            segment_->ReleaseArenaWrittenBlock(arena_wb);
            return false;
        }
        auto segment = arena_manager->GetSegment(channel_id_);
        // auto msg_n =
        // std::shared_ptr<M>(
        // msg_p, [arena_manager, segment, msg_wrapper](M* p) {
        // auto related_blocks =
        //     arena_manager->GetMessageRelatedBlocks(msg_wrapper.get());
        // for (auto block_index : related_blocks) {
        //   // segment->ReleaseBlockForWriteByIndex(block_index);
        //   segment->RemoveBlockWriteLock(block_index);
        // }
        // });
        // for (auto block_index :
        //      arena_manager->GetMessageRelatedBlocks(msg_wrapper.get())) {
        //   segment->LockBlockForWriteByIndex(block_index);
        // }
        memcpy(arena_wb.buf, msg_wrapper->GetData(), msg_size);
        arena_wb.block->set_msg_size(msg_size);

        char* msg_info_addr = reinterpret_cast<char*>(arena_wb.buf) + msg_size;
        if (!msg_info.SerializeTo(msg_info_addr, MessageInfo::kSize)) {
            AERROR << "serialize message info failed.";
            segment_->ReleaseArenaWrittenBlock(arena_wb);
            return false;
        }
        arena_wb.block->set_msg_info_size(MessageInfo::kSize);
        readable_info.set_arena_block_index(arena_wb.index);
        if (serialized_receiver_count_.load() > 0) {
            std::size_t msg_size = message::ByteSize(msg);
            if (!segment_->AcquireBlockToWrite(msg_size, &wb)) {
                AWARN_EVERY(50) << "acquire block failed.";
                return false;
            }

            ADEBUG << "block index: " << wb.index;
            if (!message::SerializeToArray(msg, wb.buf,
                                           static_cast<int>(msg_size))) {
                AERROR << "serialize to array failed.";
                segment_->ReleaseWrittenBlock(wb);
                return false;
            }
            wb.block->set_msg_size(msg_size);

            char* msg_info_addr = reinterpret_cast<char*>(wb.buf) + msg_size;
            if (!msg_info.SerializeTo(msg_info_addr, MessageInfo::kSize)) {
                AERROR << "serialize message info failed.";
                segment_->ReleaseWrittenBlock(wb);
                return false;
            }
            wb.block->set_msg_info_size(MessageInfo::kSize);
            segment_->ReleaseWrittenBlock(wb);
            segment_->ReleaseArenaWrittenBlock(arena_wb);
            readable_info.set_block_index(wb.index);
        } else {
            segment_->ReleaseArenaWrittenBlock(arena_wb);
        }
    } else {
        std::size_t msg_size = 0;
        if constexpr (message::IsZeroCopyPod<M>::value) {
            msg_size = sizeof(M);
        } else {
            msg_size = message::ByteSize(msg);
        }
        if (!segment_->AcquireBlockToWrite(msg_size, &wb)) {
            AWARN_EVERY(50) << "acquire block failed.";
            return false;
        }

        ADEBUG << "block index: " << wb.index;
        // POD Write() is the automatic path: one memcpy into the block, and
        // the reader aliases that block. Explicit Loan() is only faster once
        // the payload reaches message::kZeroCopyLoanMinBytes, because the
        // caller fills the chunk in place.
        if constexpr (message::IsZeroCopyPod<M>::value) {
            std::memcpy(wb.buf, &msg, sizeof(M));
        } else {
            if (!message::SerializeToArray(msg, wb.buf,
                                           static_cast<int>(msg_size))) {
                AERROR << "serialize to array failed.";
                segment_->ReleaseWrittenBlock(wb, /*published=*/false);
                return false;
            }
        }
        wb.block->set_msg_size(msg_size);

        char* msg_info_addr = reinterpret_cast<char*>(wb.buf) + msg_size;
        if (!msg_info.SerializeTo(msg_info_addr, MessageInfo::kSize)) {
            AERROR << "serialize message info failed.";
            segment_->ReleaseWrittenBlock(wb, /*published=*/false);
            return false;
        }
        wb.block->set_msg_info_size(MessageInfo::kSize);
        const uint64_t gen = segment_->ReleaseWrittenBlock(wb, true);
        readable_info.set_block_index(wb.index);
        readable_info.set_block_gen(gen);
    }

    ADEBUG << "Writing sharedmem message: "
           << common::GlobalData::GetChannelById(channel_id_)
           << " to normal block: " << readable_info.block_index()
           << " to arena block: " << readable_info.arena_block_index();
    return notifier_->Notify(readable_info);
}

template <typename M>
LoanedMessage<M> ShmTransmitter<M>::Loan(size_t payload_bytes) {
    if constexpr (message::IsZeroCopyPod<M>::value) {
        (void)payload_bytes;
        if (!this->enabled_) {
            this->Enable();
        }
        if (!this->enabled_ || segment_ == nullptr) {
            return LoanedMessage<M>();
        }
        WritableBlock wb;
        if (!segment_->AcquireBlockToWrite(sizeof(M), &wb)) {
            return LoanedMessage<M>();
        }
        return LoanedMessage<M>::FromShmPod(segment_, wb);
    } else if constexpr (message::IsZeroCopyBuffer<M>::value) {
        if (!this->enabled_) {
            this->Enable();
        }
        if (!this->enabled_ || segment_ == nullptr) {
            return LoanedMessage<M>();
        }
        const size_t total = sizeof(message::ZeroCopyHeader) + payload_bytes;
        WritableBlock wb;
        if (!segment_->AcquireBlockToWrite(total, &wb)) {
            return LoanedMessage<M>();
        }
        const size_t ceiling = static_cast<size_t>(segment_->ceiling_msg_size());
        const size_t cap = (ceiling > sizeof(message::ZeroCopyHeader))
                               ? (ceiling - sizeof(message::ZeroCopyHeader))
                               : payload_bytes;
        return LoanedMessage<M>::FromShmBuffer(segment_, wb, cap, payload_bytes);
    } else {
        return Transmitter<M>::Loan(payload_bytes);
    }
}

template <typename M>
bool ShmTransmitter<M>::Publish(LoanedMessage<M>&& loan,
                                const MessageInfo& msg_info) {
    return PublishWithLocalRef(std::move(loan), msg_info, nullptr);
}

template <typename M>
bool ShmTransmitter<M>::PublishWithLocalRef(
    LoanedMessage<M>&& loan, const MessageInfo& msg_info,
    std::shared_ptr<M>* local_zero_copy_out) {
    if (!loan) {
        return false;
    }
    if (!loan.is_shm_backed()) {
        auto local = loan.TakeLocal();
        if (!local) {
            return false;
        }
        if (local_zero_copy_out != nullptr) {
            *local_zero_copy_out = local;
        }
        return Transmit(local, msg_info);
    }
    if (!this->enabled_ || segment_ == nullptr || notifier_ == nullptr) {
        loan.Reset();
        return false;
    }

    std::size_t msg_size = 0;
    if constexpr (message::IsZeroCopyPod<M>::value) {
        msg_size = sizeof(M);
    } else if constexpr (message::IsZeroCopyBuffer<M>::value) {
        msg_size = loan->WireBytes();
    } else {
        loan.Reset();
        return false;
    }

    WritableBlock wb = loan.ReleaseShmOwnership();
    wb.block->set_msg_size(msg_size);
    char* msg_info_addr = reinterpret_cast<char*>(wb.buf) + msg_size;
    if (!msg_info.SerializeTo(msg_info_addr, MessageInfo::kSize)) {
        AERROR << "serialize message info failed.";
        segment_->ReleaseWrittenBlock(wb, /*published=*/false);
        return false;
    }
    wb.block->set_msg_info_size(MessageInfo::kSize);

    uint64_t gen = 0;
    if (local_zero_copy_out != nullptr) {
        gen = segment_->CommitWrittenBlockForLocalRead(wb);
        SegmentPtr seg_ref = segment_;
        auto rb = std::shared_ptr<ReadableBlock>(
            new ReadableBlock(wb), [seg_ref](ReadableBlock* p) {
                seg_ref->ReleaseReadBlock(*p);
                delete p;
            });
        rb->generation = gen;
        if constexpr (message::IsZeroCopyPod<M>::value) {
            *local_zero_copy_out =
                std::shared_ptr<M>(rb, reinterpret_cast<M*>(rb->buf));
        } else if constexpr (message::IsZeroCopyBuffer<M>::value) {
            *local_zero_copy_out =
                message::ZeroCopyBuffer::FromShmBlock(rb, rb->buf, msg_size);
        }
    } else {
        gen = segment_->ReleaseWrittenBlock(wb, /*published=*/true);
    }

    ReadableInfo readable_info;
    readable_info.set_host_id(host_id_);
    readable_info.set_channel_id(channel_id_);
    readable_info.set_arena_block_index(-1);
    readable_info.set_block_index(static_cast<int32_t>(wb.index));
    readable_info.set_block_gen(gen);
    return notifier_->Notify(readable_info);
}

}  // namespace transport
}  // namespace autolink
