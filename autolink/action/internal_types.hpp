/**
 * Copyright 2025 The Openbot Authors (duyongquan)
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
 */

#pragma once

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "autolink/action/types.hpp"
#include "autolink/message/message_traits.hpp"
#include "autolink/message/protobuf_factory.hpp"
#include "autolink/proto/action.pb.h"

namespace autolink {
namespace action {
namespace internal {

namespace wire {

// Exact proto3 unsigned varint length in bytes (1..10).
inline std::size_t VarintSize64(uint64_t value) noexcept {
    std::size_t size = 1;
    while (value >= 0x80ULL) {
        value >>= 7;
        ++size;
    }
    return size;
}

inline uint8_t* WriteVarint64(uint8_t* p, uint64_t value) noexcept {
    while (value >= 0x80ULL) {
        *p++ = static_cast<uint8_t>(value | 0x80ULL);
        value >>= 7;
    }
    *p++ = static_cast<uint8_t>(value);
    return p;
}

// Proto3 int32/int64 field with field number in [1, 15] (1-byte tag).
inline std::size_t Int64FieldSize(int64_t value) noexcept {
    return value == 0 ? 0 : 1 + VarintSize64(static_cast<uint64_t>(value));
}

inline std::size_t UInt32FieldSize(uint32_t value) noexcept {
    return value == 0 ? 0 : 1 + VarintSize64(static_cast<uint64_t>(value));
}

inline std::size_t BytesFieldSize(std::size_t payload_size) noexcept {
    return payload_size == 0
               ? 0
               : 1 + VarintSize64(static_cast<uint64_t>(payload_size)) +
                     payload_size;
}

// proto::GoalUUID { bytes uuid = 1; } with 16-byte payload:
//   inner = tag(1) + len(1) + 16 = 18 bytes
//   outer field (tag 1..15) = tag(1) + len(1) + 18 = 20 bytes
constexpr std::size_t kGoalUuidFieldWireSize = 20;

inline void CopyUuidToProto(const GoalUUID& uuid, proto::GoalUUID* proto_uuid) {
    proto_uuid->set_uuid(uuid.data(), uuid.size());
}

inline GoalUUID CopyUuidFromProto(const proto::GoalUUID& proto_uuid) noexcept {
    GoalUUID uuid{};
    if (proto_uuid.uuid().size() == UUID_SIZE) {
        std::memcpy(uuid.data(), proto_uuid.uuid().data(), UUID_SIZE);
    }
    return uuid;
}

}  // namespace wire

// Discovery publishes RPC endpoints only when all four serialization methods
// exist. Using direct protobuf array serialization avoids allocating temporary
// outer strings and double-serializing payloads in SHM transport.
template <typename Derived, typename ProtoT>
class EnvelopeSerializer
{
public:
    bool SerializeToString(std::string* output) const {
        if (!output) {
            return false;
        }
        ProtoT proto_msg = static_cast<const Derived*>(this)->ToProto();
        return proto_msg.SerializeToString(output);
    }

    bool ParseFromString(const std::string& input) {
        ProtoT proto_msg;
        if (!proto_msg.ParseFromString(input)) {
            return false;
        }
        static_cast<Derived*>(this)->FromProto(proto_msg);
        return true;
    }

    bool SerializeToArray(void* data, int size) const {
        if (size < 0 || (data == nullptr && size != 0)) {
            return false;
        }
        ProtoT proto_msg = static_cast<const Derived*>(this)->ToProto();
        const std::size_t byte_size = proto_msg.ByteSizeLong();
        if (byte_size > static_cast<std::size_t>(size)) {
            return false;
        }
        if (byte_size == 0) {
            return true;
        }
        return proto_msg.SerializeToArray(data, static_cast<int>(byte_size));
    }

    bool ParseFromArray(const void* data, int size) {
        if (size < 0 || (data == nullptr && size != 0)) {
            return false;
        }
        ProtoT proto_msg;
        if (!proto_msg.ParseFromArray(data, size)) {
            return false;
        }
        static_cast<Derived*>(this)->FromProto(proto_msg);
        return true;
    }

    int ByteSize() const {
        const std::size_t n = static_cast<const Derived*>(this)->ByteSizeLong();
        if (n > static_cast<std::size_t>(INT_MAX)) {
            return INT_MAX;
        }
        return static_cast<int>(n);
    }

    static void GetDescriptorString(const std::string& /*type*/,
                                    std::string* desc_str) {
        if (!desc_str) {
            return;
        }
        message::ProtobufFactory::Instance()->GetDescriptorString(
            std::string(ProtoT::descriptor()->full_name()), desc_str);
    }
};

// SendGoal service request - wrapper around protobuf with conversion
template <typename ActionT>
class SendGoalRequest
    : public EnvelopeSerializer<SendGoalRequest<ActionT>,
                                proto::SendGoalRequest>
{
public:
    SendGoalRequest() {}

    // The wire envelope is shared by C++ protobuf and Python bytes actions.
    static std::string TypeName() {
        return std::string(proto::SendGoalRequest::descriptor()->full_name());
    }

    // Public members for direct access (compatible with struct usage)
    GoalUUID goal_id{};
    typename ActionT::Goal goal;

    // Convert GoalUUID to proto::GoalUUID
    static proto::GoalUUID GoalUUIDToProto(const GoalUUID& uuid) {
        proto::GoalUUID proto_uuid;
        wire::CopyUuidToProto(uuid, &proto_uuid);
        return proto_uuid;
    }

    // Convert proto::GoalUUID to GoalUUID
    static GoalUUID ProtoToGoalUUID(const proto::GoalUUID& proto_uuid) {
        return wire::CopyUuidFromProto(proto_uuid);
    }

    // Convert to protobuf message
    proto::SendGoalRequest ToProto() const {
        proto::SendGoalRequest proto_msg;
        wire::CopyUuidToProto(goal_id, proto_msg.mutable_goal_id());

        std::string goal_str;
        if (message::SerializeToString(goal, &goal_str) && !goal_str.empty()) {
            proto_msg.set_goal(std::move(goal_str));
        }
        return proto_msg;
    }

    // Convert from protobuf message
    void FromProto(const proto::SendGoalRequest& proto_msg) {
        goal_id = wire::CopyUuidFromProto(proto_msg.goal_id());
        if (!proto_msg.goal().empty()) {
            message::ParseFromString(proto_msg.goal(), &goal);
        }
    }

    std::size_t ByteSizeLong() const {
        const int payload_size = message::ByteSize(goal);
        if (payload_size < 0) {
            return ToProto().ByteSizeLong();
        }
        return wire::kGoalUuidFieldWireSize +
               wire::BytesFieldSize(static_cast<std::size_t>(payload_size));
    }
};

// SendGoal service response - wrapper around protobuf
class SendGoalResponse
    : public EnvelopeSerializer<SendGoalResponse, proto::SendGoalResponse>
{
public:
    SendGoalResponse() : accepted(false), stamp(0) {}

    static std::string TypeName() {
        return std::string(proto::SendGoalResponse::descriptor()->full_name());
    }

    proto::SendGoalResponse ToProto() const {
        proto::SendGoalResponse proto_msg;
        proto_msg.set_accepted(accepted);
        int64_t sec = stamp / 1000000000LL;
        int64_t rem = stamp % 1000000000LL;
        if (rem < 0) {
            --sec;
            rem += 1000000000LL;
        }
        proto_msg.set_stamp_sec(sec);
        proto_msg.set_stamp_nanosec(static_cast<uint32_t>(rem));
        return proto_msg;
    }

    void FromProto(const proto::SendGoalResponse& proto_msg) {
        accepted = proto_msg.accepted();
        stamp = static_cast<int64_t>(proto_msg.stamp_sec()) * 1000000000LL +
                proto_msg.stamp_nanosec();
    }

    std::size_t ByteSizeLong() const {
        int64_t sec = stamp / 1000000000LL;
        int64_t rem = stamp % 1000000000LL;
        if (rem < 0) {
            --sec;
            rem += 1000000000LL;
        }
        const uint32_t nsec = static_cast<uint32_t>(rem);
        return (accepted ? 2u : 0u) + wire::Int64FieldSize(sec) +
               wire::UInt32FieldSize(nsec);
    }

    // Public members for direct access (compatible with struct usage)
    bool accepted;
    int64_t stamp;
};

// CancelGoal service request
class CancelGoalRequest
    : public EnvelopeSerializer<CancelGoalRequest, proto::CancelGoalRequest>
{
public:
    CancelGoalRequest() {}

    static std::string TypeName() {
        return std::string(proto::CancelGoalRequest::descriptor()->full_name());
    }

    // Public member for direct access
    GoalUUID goal_id{};

    proto::CancelGoalRequest ToProto() const {
        proto::CancelGoalRequest proto_msg;
        wire::CopyUuidToProto(goal_id, proto_msg.mutable_goal_id());
        return proto_msg;
    }

    void FromProto(const proto::CancelGoalRequest& proto_msg) {
        if (proto_msg.has_goal_id()) {
            goal_id = wire::CopyUuidFromProto(proto_msg.goal_id());
        } else {
            goal_id = GoalUUID{};
        }
    }

    std::size_t ByteSizeLong() const {
        return wire::kGoalUuidFieldWireSize;
    }
};

// CancelGoal service response - wrapper aligned with ROS 2 CancelGoal.srv
class CancelGoalResponse
    : public EnvelopeSerializer<CancelGoalResponse, proto::CancelGoalResponse>
{
public:
    CancelGoalResponse()
        : return_code(static_cast<int8_t>(CancelGoalErrorCode::ERROR_NONE)),
          goals_canceling(0) {}

    static std::string TypeName() {
        return std::string(
            proto::CancelGoalResponse::descriptor()->full_name());
    }

    proto::CancelGoalResponse ToProto() const {
        proto::CancelGoalResponse proto_msg;
        proto_msg.set_return_code(static_cast<int32_t>(return_code));
        for (const auto& uuid : canceling_goal_ids) {
            wire::CopyUuidToProto(uuid, proto_msg.add_goals_canceling());
        }
        return proto_msg;
    }

    void FromProto(const proto::CancelGoalResponse& proto_msg) {
        return_code = static_cast<int8_t>(proto_msg.return_code());
        canceling_goal_ids.clear();
        if (return_code ==
            static_cast<int8_t>(CancelGoalErrorCode::ERROR_NONE)) {
            canceling_goal_ids.reserve(
                static_cast<std::size_t>(proto_msg.goals_canceling_size()));
            for (const auto& goal : proto_msg.goals_canceling()) {
                if (goal.uuid().size() != UUID_SIZE) {
                    continue;
                }
                canceling_goal_ids.push_back(wire::CopyUuidFromProto(goal));
            }
        }
        goals_canceling = static_cast<int32_t>(canceling_goal_ids.size());
    }

    std::size_t ByteSizeLong() const {
        return wire::Int64FieldSize(static_cast<int64_t>(return_code)) +
               canceling_goal_ids.size() * wire::kGoalUuidFieldWireSize;
    }

    // Public members for direct access
    int8_t return_code;
    int32_t goals_canceling;
    std::vector<GoalUUID> canceling_goal_ids;
};

// GetResult service request - wrapper
class GetResultRequest
    : public EnvelopeSerializer<GetResultRequest, proto::GetResultRequest>
{
public:
    GetResultRequest() {}

    static std::string TypeName() {
        return std::string(proto::GetResultRequest::descriptor()->full_name());
    }

    // Public member for direct access
    GoalUUID goal_id{};

    proto::GetResultRequest ToProto() const {
        proto::GetResultRequest proto_msg;
        wire::CopyUuidToProto(goal_id, proto_msg.mutable_goal_id());
        return proto_msg;
    }

    void FromProto(const proto::GetResultRequest& proto_msg) {
        if (proto_msg.has_goal_id()) {
            goal_id = wire::CopyUuidFromProto(proto_msg.goal_id());
        } else {
            goal_id = GoalUUID{};
        }
    }

    std::size_t ByteSizeLong() const {
        return wire::kGoalUuidFieldWireSize;
    }
};

// GetResult service response - wrapper
template <typename ActionT>
class GetResultResponse
    : public EnvelopeSerializer<GetResultResponse<ActionT>,
                                proto::GetResultResponse>
{
public:
    GetResultResponse() : status(0) {}

    static std::string TypeName() {
        return std::string(proto::GetResultResponse::descriptor()->full_name());
    }

    // Public members for direct access
    int8_t status;
    typename ActionT::Result result;

    proto::GetResultResponse ToProto() const {
        proto::GetResultResponse proto_msg;
        proto_msg.set_status(static_cast<int32_t>(status));
        std::string result_str;
        if (message::SerializeToString(result, &result_str) &&
            !result_str.empty()) {
            proto_msg.set_result(std::move(result_str));
        }
        return proto_msg;
    }

    void FromProto(const proto::GetResultResponse& proto_msg) {
        status = static_cast<int8_t>(proto_msg.status());
        if (!proto_msg.result().empty()) {
            message::ParseFromString(proto_msg.result(), &result);
        }
    }

    std::size_t ByteSizeLong() const {
        const int payload_size = message::ByteSize(result);
        if (payload_size < 0) {
            return ToProto().ByteSizeLong();
        }
        return wire::Int64FieldSize(static_cast<int64_t>(status)) +
               wire::BytesFieldSize(static_cast<std::size_t>(payload_size));
    }
};

// Feedback message - wrapper
template <typename ActionT>
class FeedbackMessage
    : public EnvelopeSerializer<FeedbackMessage<ActionT>,
                                proto::FeedbackMessage>
{
public:
    FeedbackMessage() {}

    static std::string TypeName() {
        return std::string(proto::FeedbackMessage::descriptor()->full_name());
    }

    // Public members for direct access
    GoalUUID goal_id{};
    typename ActionT::Feedback feedback;

    proto::FeedbackMessage ToProto() const {
        proto::FeedbackMessage proto_msg;
        wire::CopyUuidToProto(goal_id, proto_msg.mutable_goal_id());

        std::string feedback_str;
        if (message::SerializeToString(feedback, &feedback_str) &&
            !feedback_str.empty()) {
            proto_msg.set_feedback(std::move(feedback_str));
        }
        return proto_msg;
    }

    void FromProto(const proto::FeedbackMessage& proto_msg) {
        if (proto_msg.has_goal_id()) {
            goal_id = wire::CopyUuidFromProto(proto_msg.goal_id());
        } else {
            goal_id = GoalUUID{};
        }
        if (!proto_msg.feedback().empty()) {
            message::ParseFromString(proto_msg.feedback(), &feedback);
        }
    }

    std::size_t ByteSizeLong() const {
        const int payload_size = message::ByteSize(feedback);
        if (payload_size < 0) {
            return ToProto().ByteSizeLong();
        }
        return wire::kGoalUuidFieldWireSize +
               wire::BytesFieldSize(static_cast<std::size_t>(payload_size));
    }

    // Same bytes as proto::FeedbackMessage, written straight into the SHM
    // block: 20-byte goal_id field, then the feedback payload. Skips the
    // temporary protobuf and the intermediate feedback string.
    bool SerializeToArray(void* data, int size) const {
        if (size < 0 || (data == nullptr && size != 0)) {
            return false;
        }
        const int payload = message::ByteSize(feedback);
        if (payload < 0) {
            return EnvelopeSerializer<
                FeedbackMessage<ActionT>,
                proto::FeedbackMessage>::SerializeToArray(data, size);
        }
        const auto payload_n = static_cast<std::size_t>(payload);
        const bool has_payload = payload_n > 0;
        const std::size_t total =
            wire::kGoalUuidFieldWireSize +
            (has_payload ? (1 + wire::VarintSize64(payload_n) + payload_n)
                         : 0);
        if (total > static_cast<std::size_t>(size)) {
            return false;
        }
        auto* p = static_cast<uint8_t*>(data);
        *p++ = 0x0A;
        *p++ = 18;
        *p++ = 0x0A;
        *p++ = static_cast<uint8_t>(UUID_SIZE);
        std::memcpy(p, goal_id.data(), UUID_SIZE);
        p += UUID_SIZE;
        if (has_payload) {
            *p++ = 0x12;
            p = wire::WriteVarint64(p, payload_n);
            if (!message::SerializeToArray(feedback, p, payload)) {
                return false;
            }
        }
        return true;
    }
};

// Status message - internal action status broadcast (binary wire format).
struct GoalStatusInfo {
    GoalUUID goal_id{};
    int8_t status{0};
};

struct StatusMessage {
    std::vector<GoalStatusInfo> status_list;

    static constexpr std::size_t kGoalStatusInfoWireSize =
        UUID_SIZE + sizeof(int8_t);

    static constexpr std::size_t WireSizeForCount(std::size_t count) noexcept {
        return sizeof(uint32_t) + count * kGoalStatusInfoWireSize;
    }

    bool SerializeToArray(void* data, int size) const {
        if (size < 0 || (data == nullptr && size != 0)) {
            return false;
        }
        if (status_list.size() > UINT32_MAX) {
            return false;
        }
        const uint32_t count = static_cast<uint32_t>(status_list.size());
        const std::size_t total_size = WireSizeForCount(count);
        if (total_size > static_cast<std::size_t>(size)) {
            return false;
        }
        auto* ptr = static_cast<char*>(data);
        std::memcpy(ptr, &count, sizeof(count));
        ptr += sizeof(count);
        for (const auto& info : status_list) {
            std::memcpy(ptr, info.goal_id.data(), UUID_SIZE);
            ptr += UUID_SIZE;
            std::memcpy(ptr, &info.status, sizeof(info.status));
            ptr += sizeof(info.status);
        }
        return true;
    }

    bool ParseFromArray(const void* data, int size) {
        status_list.clear();
        if (!data || size < static_cast<int>(sizeof(uint32_t))) {
            return false;
        }
        const auto* ptr = static_cast<const char*>(data);
        uint32_t count = 0;
        std::memcpy(&count, ptr, sizeof(count));
        const std::size_t expected = WireSizeForCount(count);
        if (static_cast<std::size_t>(size) != expected) {
            return false;
        }
        status_list.reserve(count);
        ptr += sizeof(count);
        for (uint32_t i = 0; i < count; ++i) {
            GoalStatusInfo info;
            std::memcpy(info.goal_id.data(), ptr, UUID_SIZE);
            ptr += UUID_SIZE;
            std::memcpy(&info.status, ptr, sizeof(info.status));
            ptr += sizeof(info.status);
            status_list.push_back(info);
        }
        return true;
    }

    bool SerializeToString(std::string* output) const {
        if (!output) {
            return false;
        }
        if (status_list.size() > UINT32_MAX) {
            return false;
        }
        const std::size_t total_size = WireSizeForCount(status_list.size());
        output->resize(total_size);
        return SerializeToArray(output->data(), static_cast<int>(total_size));
    }

    bool ParseFromString(const std::string& input) {
        if (input.size() > static_cast<std::size_t>(INT_MAX)) {
            return false;
        }
        return ParseFromArray(input.data(), static_cast<int>(input.size()));
    }

    std::size_t ByteSizeLong() const noexcept {
        if (status_list.size() > UINT32_MAX) {
            return 0;
        }
        return WireSizeForCount(status_list.size());
    }

    int ByteSize() const noexcept {
        const std::size_t n = ByteSizeLong();
        if (n > static_cast<std::size_t>(INT_MAX)) {
            return INT_MAX;
        }
        return static_cast<int>(n);
    }

    static std::string TypeName() {
        return "autolink.action.internal.StatusMessage";
    }
};

}  // namespace internal
}  // namespace action
}  // namespace autolink
