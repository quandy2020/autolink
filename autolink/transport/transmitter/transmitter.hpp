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

#include <cstdint>
#include <memory>
#include <string>

#include "autolink/event/perf_event_cache.hpp"
#include "autolink/transport/common/endpoint.hpp"
#include "autolink/transport/message/message_info.hpp"
#include "autolink/transport/shm/loaned_message.hpp"

namespace autolink {
namespace transport {

using autolink::event::PerfEventCache;
using autolink::event::TransPerf;

template <typename M>
class Transmitter : public Endpoint
{
public:
    using MessagePtr = std::shared_ptr<M>;

    explicit Transmitter(const RoleAttributes& attr);
    virtual ~Transmitter();

    virtual void Enable() = 0;
    virtual void Disable() = 0;

    virtual bool AcquireMessage(std::shared_ptr<M>& msg) = 0;

    virtual void Enable(const RoleAttributes& opposite_attr);
    virtual void Disable(const RoleAttributes& opposite_attr);

    virtual bool Transmit(const MessagePtr& msg);
    virtual bool Transmit(const MessagePtr& msg,
                          const MessageInfo& msg_info) = 0;

    // iceoryx-style zero-copy loan / publish API.
    // Default implementation falls back to a local allocation + Transmit().
    virtual LoanedMessage<M> Loan(size_t payload_bytes = 0) {
        if constexpr (std::is_same<M, message::ZeroCopyBuffer>::value) {
            return LoanedMessage<M>::FromLocal(
                std::make_shared<M>(payload_bytes));
        } else {
            (void)payload_bytes;
            return LoanedMessage<M>::FromLocal(std::make_shared<M>());
        }
    }
    virtual bool Publish(LoanedMessage<M>&& loan) {
        if (!loan) {
            return false;
        }
        msg_info_.set_seq_num(NextSeqNum());
        msg_info_.set_msg_seq_num(seq_num_);
        msg_info_.set_send_time(Time::Now().ToNanosecond());
        return Publish(std::move(loan), msg_info_);
    }
    virtual bool Publish(LoanedMessage<M>&& loan, const MessageInfo& msg_info) {
        if (!loan) {
            return false;
        }
        auto local = loan.TakeLocal();
        if (!local) {
            return false;
        }
        return Transmit(local, msg_info);
    }

    uint64_t NextSeqNum() {
        return ++seq_num_;
    }

    uint64_t seq_num() const {
        return seq_num_;
    }

protected:
    uint64_t seq_num_;
    MessageInfo msg_info_;
};

template <typename M>
Transmitter<M>::Transmitter(const RoleAttributes& attr)
    : Endpoint(attr), seq_num_(0) {
    msg_info_.set_sender_id(this->id_);
    msg_info_.set_seq_num(this->seq_num_);
}

template <typename M>
Transmitter<M>::~Transmitter() {}

template <typename M>
bool Transmitter<M>::Transmit(const MessagePtr& msg) {
    msg_info_.set_seq_num(NextSeqNum());
    msg_info_.set_msg_seq_num(seq_num_);
    msg_info_.set_send_time(Time::Now().ToNanosecond());
    PerfEventCache::Instance()->AddTransportEvent(
        TransPerf::TRANSMIT_BEGIN, attr_.channel_id(), msg_info_.seq_num());
    return Transmit(msg, msg_info_);
}

template <typename M>
void Transmitter<M>::Enable(const RoleAttributes& opposite_attr) {
    (void)opposite_attr;
    Enable();
}

template <typename M>
void Transmitter<M>::Disable(const RoleAttributes& opposite_attr) {
    (void)opposite_attr;
    Disable();
}

}  // namespace transport
}  // namespace autolink
