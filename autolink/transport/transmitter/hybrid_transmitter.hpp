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

#include <chrono>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "autolink/common/global_data.hpp"
#include "autolink/common/log.hpp"
#include "autolink/common/types.hpp"
#include "autolink/proto/role_attributes.pb.h"
#include "autolink/proto/transport_conf.pb.h"
#include "autolink/task/task.hpp"
#include "autolink/transport/message/history.hpp"
#include "autolink/transport/transmitter/intra_transmitter.hpp"
#include "autolink/transport/transmitter/shm_transmitter.hpp"
#include "autolink/transport/transmitter/transmitter.hpp"

#if AUTOLINK_ENABLE_FASTDDS
#include "autolink/transport/transmitter/rtps_transmitter.hpp"
#endif

namespace autolink {
namespace transport {

using autolink::proto::OptionalMode;
using autolink::proto::QosDurabilityPolicy;
using autolink::proto::RoleAttributes;

template <typename M>
class HybridTransmitter : public Transmitter<M>
{
public:
    using MessagePtr = std::shared_ptr<M>;
    using HistoryPtr = std::shared_ptr<History<M>>;
    using TransmitterPtr = std::shared_ptr<Transmitter<M>>;
    using TransmitterMap =
        std::unordered_map<OptionalMode, TransmitterPtr, std::hash<int>>;
    using ReceiverMap =
        std::unordered_map<OptionalMode, std::set<uint64_t>, std::hash<int>>;
    using CommunicationModePtr = std::shared_ptr<proto::CommunicationMode>;
    using MappingTable =
        std::unordered_map<Relation, OptionalMode, std::hash<int>>;

    HybridTransmitter(const RoleAttributes& attr,
                      const ParticipantPtr& participant);
    virtual ~HybridTransmitter();

    void Enable() override;
    void Disable() override;
    void Enable(const RoleAttributes& opposite_attr) override;
    void Disable(const RoleAttributes& opposite_attr) override;

    bool Transmit(const MessagePtr& msg, const MessageInfo& msg_info) override;

    bool AcquireMessage(std::shared_ptr<M>& msg);

    LoanedMessage<M> Loan(size_t payload_bytes = 0) override;
    bool Publish(LoanedMessage<M>&& loan, const MessageInfo& msg_info) override;

    // When enabled (e.g., Service response_transmitter_), if no peer has been
    // matched yet via topology, fall back to SHM so a brand-new cross-process
    // client's first request before topology propagation still gets its reply.
    void SetFallbackShmOnNoPeer(bool enable) {
        std::lock_guard<std::mutex> lock(mutex_);
        fallback_shm_on_no_peer_ = enable;
    }

private:
    void InitMode();
    void ObtainConfig();
    void InitHistory();
    void InitTransmitters();
    void ClearTransmitters();
    void InitReceivers();
    void ClearReceivers();
    void TransmitHistoryMsg(const RoleAttributes& opposite_attr);
    /**
     * @brief Replay an owned history snapshot without retaining the original transmitter.
     * @param attr Dedicated history-channel attributes copied before scheduling.
     * @param mode Transport selected while the parent mapping is still alive.
     * @param participant Shared RTPS participant retained for the replay lifetime.
     * @param msgs Cached messages whose shared owners survive parent destruction.
     */
    static void ThreadFunc(
        const RoleAttributes& attr, OptionalMode mode,
        const ParticipantPtr& participant,
        const std::vector<typename History<M>::CachedMessage>& msgs);
    Relation GetRelation(const RoleAttributes& opposite_attr);

    HistoryPtr history_;
    TransmitterMap transmitters_;
    ReceiverMap receivers_;
    std::mutex mutex_;

    CommunicationModePtr mode_;
    MappingTable mapping_table_;
    ParticipantPtr participant_;
    bool fallback_shm_on_no_peer_ = false;
};

template <typename M>
HybridTransmitter<M>::HybridTransmitter(const RoleAttributes& attr,
                                        const ParticipantPtr& participant)
    : Transmitter<M>(attr),
      history_(nullptr),
      mode_(nullptr),
      participant_(participant) {
    InitMode();
    ObtainConfig();
    InitHistory();
    InitTransmitters();
    InitReceivers();
}

template <typename M>
HybridTransmitter<M>::~HybridTransmitter() {
    ClearReceivers();
    ClearTransmitters();
}

template <typename M>
void HybridTransmitter<M>::Enable() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& item : transmitters_) {
        item.second->Enable();
    }
}

template <typename M>
void HybridTransmitter<M>::Disable() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& item : transmitters_) {
        item.second->Disable();
    }
}

template <typename M>
void HybridTransmitter<M>::Enable(const RoleAttributes& opposite_attr) {
    auto relation = GetRelation(opposite_attr);
    if (relation == NO_RELATION) {
        return;
    }

    uint64_t id = opposite_attr.id();
    std::lock_guard<std::mutex> lock(mutex_);
    const auto mode = mapping_table_[relation];
    auto it = transmitters_.find(mode);
    if (it == transmitters_.end() || it->second == nullptr) {
        AERROR << "HybridTransmitter: no transmitter for mode="
               << static_cast<int>(mode)
               << " (RTPS requires -DAUTOLINK_ENABLE_FASTDDS=ON).";
        return;
    }
    if (!receivers_[mode].insert(id).second) {
        return;
    }
    it->second->Enable(opposite_attr);
    TransmitHistoryMsg(opposite_attr);
}

template <typename M>
void HybridTransmitter<M>::Disable(const RoleAttributes& opposite_attr) {
    auto relation = GetRelation(opposite_attr);
    if (relation == NO_RELATION) {
        return;
    }

    uint64_t id = opposite_attr.id();
    std::lock_guard<std::mutex> lock(mutex_);
    const auto mode = mapping_table_[relation];
    auto it = transmitters_.find(mode);
    if (it == transmitters_.end() || it->second == nullptr) {
        return;
    }
    receivers_[mode].erase(id);
    it->second->Disable(opposite_attr);
}

template <typename M>
bool HybridTransmitter<M>::Transmit(const MessagePtr& msg,
                                    const MessageInfo& msg_info) {
    std::lock_guard<std::mutex> lock(mutex_);
    history_->Add(msg, msg_info);
    // INTRA/SHM: only send when Hybrid has matched peers.
    // RTPS: DDS discovery matches endpoints; do not require Hybrid peer
    // bookkeeping (avoids Service/Action response races on DIFF_HOST).
    bool ok = true;
    bool sent = false;
    for (auto& item : transmitters_) {
        if (item.second == nullptr) {
            continue;
        }
        auto recv_it = receivers_.find(item.first);
        const bool has_peer =
            recv_it != receivers_.end() && !recv_it->second.empty();
        // INTRA/SHM: only transmit when Hybrid actually has matched peers on
        // that transport (avoids creating SHM segments and double-serializing
        // for same-process-only channels or channels with 0 subscribers).
        // RTPS: DDS discovery matches endpoints directly.
        if (!has_peer && item.first != OptionalMode::RTPS) {
            continue;
        }
        sent = true;
        if (!item.second->Transmit(msg, msg_info)) {
            ok = false;
        }
    }
    if (!sent && fallback_shm_on_no_peer_) {
        auto shm_it = transmitters_.find(OptionalMode::SHM);
        if (shm_it != transmitters_.end() && shm_it->second != nullptr) {
            shm_it->second->Enable();
            if (!shm_it->second->Transmit(msg, msg_info)) {
                ok = false;
            }
        }
    }
    // Publishing with 0 matched subscribers is normal (history_ still retains
    // messages for late joiners); do not fail Write().
    return ok;
}

template <typename M>
bool HybridTransmitter<M>::AcquireMessage(std::shared_ptr<M>& msg) {
    bool result = false;
    for (auto& item : transmitters_) {
        if (item.second == nullptr) {
            continue;
        }
        result = item.second->AcquireMessage(msg);
        if (result) {
            return true;
        }
    }
    return false;
}

template <typename M>
LoanedMessage<M> HybridTransmitter<M>::Loan(size_t payload_bytes) {
    if constexpr (message::IsZeroCopy<M>::value) {
        const std::size_t bytes = message::IsZeroCopyPod<M>::value
                                      ? sizeof(M)
                                      : payload_bytes;
        if (bytes < message::kZeroCopyLoanMinBytes) {
            return Transmitter<M>::Loan(payload_bytes);
        }
        std::shared_ptr<ShmTransmitter<M>> shm_tx;
        bool use_shm = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto shm_it = transmitters_.find(OptionalMode::SHM);
            if (shm_it != transmitters_.end() && shm_it->second != nullptr) {
                auto shm_r = receivers_.find(OptionalMode::SHM);
                const bool has_shm =
                    shm_r != receivers_.end() && !shm_r->second.empty();
                auto intra_r = receivers_.find(OptionalMode::INTRA);
                const bool has_intra =
                    intra_r != receivers_.end() && !intra_r->second.empty();
                if (has_shm || !has_intra) {
                    shm_tx = std::static_pointer_cast<ShmTransmitter<M>>(
                        shm_it->second);
                    use_shm = (shm_tx != nullptr);
                }
            }
        }
        if (use_shm) {
            auto loan = shm_tx->Loan(payload_bytes);
            if (loan) {
                return loan;
            }
        }
    }
    return Transmitter<M>::Loan(payload_bytes);
}

template <typename M>
bool HybridTransmitter<M>::Publish(LoanedMessage<M>&& loan,
                                   const MessageInfo& msg_info) {
    if (!loan) {
        return false;
    }
    if (!loan.is_shm_backed()) {
        auto local = loan.TakeLocal();
        if (!local) {
            return false;
        }
        return Transmit(local, msg_info);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto shm_it = transmitters_.find(OptionalMode::SHM);
    if (shm_it == transmitters_.end() || shm_it->second == nullptr) {
        loan.Reset();
        return false;
    }
    auto shm_tx = std::static_pointer_cast<ShmTransmitter<M>>(shm_it->second);
    auto intra_r = receivers_.find(OptionalMode::INTRA);
    const bool has_intra =
        intra_r != receivers_.end() && !intra_r->second.empty();
    auto rtps_it = transmitters_.find(OptionalMode::RTPS);
    const bool has_rtps =
        rtps_it != transmitters_.end() && rtps_it->second != nullptr;

    if (!has_intra && !has_rtps) {
        return shm_tx->Publish(std::move(loan), msg_info);
    }

    std::shared_ptr<M> local_msg;
    bool ok = shm_tx->PublishWithLocalRef(std::move(loan), msg_info, &local_msg);
    if (local_msg) {
        history_->Add(local_msg, msg_info);
        if (has_intra) {
            auto intra_it = transmitters_.find(OptionalMode::INTRA);
            if (intra_it != transmitters_.end() &&
                intra_it->second != nullptr) {
                if (!intra_it->second->Transmit(local_msg, msg_info)) {
                    ok = false;
                }
            }
        }
        if (has_rtps) {
            if (!rtps_it->second->Transmit(local_msg, msg_info)) {
                ok = false;
            }
        }
    }
    return ok;
}

template <typename M>
void HybridTransmitter<M>::InitMode() {
    mode_ = std::make_shared<proto::CommunicationMode>();
    mapping_table_[SAME_PROC] = mode_->same_proc();
    mapping_table_[DIFF_PROC] = mode_->diff_proc();
    mapping_table_[DIFF_HOST] = mode_->diff_host();
}

template <typename M>
void HybridTransmitter<M>::ObtainConfig() {
    auto& global_conf = common::GlobalData::Instance()->Config();
    if (false) {  // proto3: transport_conf always present
        return;
    }
    if (false) {  // proto3: communication_mode always present
        return;
    }
    mode_->CopyFrom(global_conf.transport_conf().communication_mode());

    mapping_table_[SAME_PROC] = mode_->same_proc();
    mapping_table_[DIFF_PROC] = mode_->diff_proc();
    mapping_table_[DIFF_HOST] = mode_->diff_host();
}

template <typename M>
void HybridTransmitter<M>::InitHistory() {
    HistoryAttributes history_attr(this->attr_.qos_profile().history(),
                                   this->attr_.qos_profile().depth());
    history_ = std::make_shared<History<M>>(history_attr);
    if (this->attr_.qos_profile().durability() ==
        QosDurabilityPolicy::DURABILITY_TRANSIENT_LOCAL) {
        history_->Enable();
    }
}

template <typename M>
void HybridTransmitter<M>::InitTransmitters() {
    std::set<OptionalMode> modes;
    modes.insert(mode_->same_proc());
    modes.insert(mode_->diff_proc());
    modes.insert(mode_->diff_host());
    for (auto& mode : modes) {
        switch (mode) {
            case OptionalMode::INTRA:
                transmitters_[mode] =
                    std::make_shared<IntraTransmitter<M>>(this->attr_);
                break;
            case OptionalMode::SHM:
                transmitters_[mode] =
                    std::make_shared<ShmTransmitter<M>>(this->attr_);
                break;
            case OptionalMode::RTPS:
#if AUTOLINK_ENABLE_FASTDDS
                if (participant_ == nullptr) {
                    AERROR << "HybridTransmitter: RTPS participant is null.";
                    break;
                }
                transmitters_[mode] = std::make_shared<RtpsTransmitter<M>>(
                        this->attr_, participant_);
#else
                AERROR << "HybridTransmitter: RTPS not available "
                          "(build with -DAUTOLINK_ENABLE_FASTDDS=ON).";
#endif
                break;
            default:
                transmitters_[mode] =
                    std::make_shared<ShmTransmitter<M>>(this->attr_);
                break;
        }
    }
}

template <typename M>
void HybridTransmitter<M>::ClearTransmitters() {
    for (auto& item : transmitters_) {
        if (item.second != nullptr) {
            item.second->Disable();
        }
    }
    transmitters_.clear();
}

template <typename M>
void HybridTransmitter<M>::InitReceivers() {
    std::set<uint64_t> empty;
    for (auto& item : transmitters_) {
        receivers_[item.first] = empty;
    }
}

template <typename M>
void HybridTransmitter<M>::ClearReceivers() {
    receivers_.clear();
}

template <typename M>
void HybridTransmitter<M>::TransmitHistoryMsg(
    const RoleAttributes& opposite_attr) {
    // check qos
    if (this->attr_.qos_profile().durability() !=
        QosDurabilityPolicy::DURABILITY_TRANSIENT_LOCAL) {
        return;
    }

    // get unsent messages
    std::vector<typename History<M>::CachedMessage> unsent_msgs;
    history_->GetCachedMessage(&unsent_msgs);
    if (unsent_msgs.empty()) {
        return;
    }

    // Enable(opposite_attr) holds mutex_: copy every parent-dependent value
    // before scheduling. The parent can be destroyed before this task runs.
    RoleAttributes attr;
    attr.CopyFrom(this->attr_);
    const std::string channel =
        std::to_string(this->attr_.id()) + std::to_string(opposite_attr.id());
    attr.set_channel_name(channel);
    attr.set_channel_id(common::GlobalData::RegisterChannel(channel));
    const auto relation = GetRelation(opposite_attr);
    const auto mode = (relation == NO_RELATION) ? OptionalMode::SHM
                                               : mapping_table_.at(relation);
    autolink::Async(&HybridTransmitter<M>::ThreadFunc, attr, mode,
                   participant_, unsent_msgs);
}

template <typename M>
void HybridTransmitter<M>::ThreadFunc(
    const RoleAttributes& attr, OptionalMode mode,
    const ParticipantPtr& participant,
    const std::vector<typename History<M>::CachedMessage>& msgs) {
    // All inputs are owned by the async task; never dereference its old parent.
    TransmitterPtr new_transmitter;
#if AUTOLINK_ENABLE_FASTDDS
    if (mode == OptionalMode::RTPS) {
        if (participant == nullptr) {
            AERROR << "HybridTransmitter history: RTPS participant is null.";
            return;
        }
        new_transmitter =
                std::make_shared<RtpsTransmitter<M>>(attr, participant);
    } else {
        new_transmitter = std::make_shared<ShmTransmitter<M>>(attr);
    }
#else
    (void)participant;
    if (mode == OptionalMode::INTRA) {
        new_transmitter = std::make_shared<IntraTransmitter<M>>(attr);
    } else {
        new_transmitter = std::make_shared<ShmTransmitter<M>>(attr);
    }
#endif
    new_transmitter->Enable();

    for (auto& item : msgs) {
        new_transmitter->Transmit(item.msg, item.msg_info);
        autolink::USleep(1000);
    }
    new_transmitter->Disable();
    ADEBUG << "trans threadfunc exit.";
}

template <typename M>
Relation HybridTransmitter<M>::GetRelation(
    const RoleAttributes& opposite_attr) {
    if (opposite_attr.channel_name() != this->attr_.channel_name()) {
        return NO_RELATION;
    }
    if (opposite_attr.host_ip() != this->attr_.host_ip()) {
        return DIFF_HOST;
    }
    if (opposite_attr.process_id() != this->attr_.process_id()) {
        return DIFF_PROC;
    }

    return SAME_PROC;
}

}  // namespace transport
}  // namespace autolink
