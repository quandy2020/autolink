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

#include "autolink/action/types.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <thread>

namespace autolink {
namespace action {

std::string ToString(const GoalUUID& goal_id) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(36, '-');
    size_t pos = 0;
    for (size_t i = 0; i < goal_id.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            ++pos;  // '-' already initialized
        }
        const uint8_t b = goal_id[i];
        out[pos++] = kHex[b >> 4];
        out[pos++] = kHex[b & 0x0F];
    }
    return out;
}

namespace {

std::mt19937_64& ThreadLocalUuidEngine() {
    static std::atomic<uint64_t> thread_counter{0};
    thread_local std::mt19937_64 engine = []() {
        std::random_device rd;
        const uint64_t s1 =
            (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
        const uint64_t s2 = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const uint64_t s3 =
            static_cast<uint64_t>(
                std::hash<std::thread::id>{}(std::this_thread::get_id())) ^
            (thread_counter.fetch_add(1, std::memory_order_relaxed) *
             0x9e3779b97f4a7c15ULL);
        std::seed_seq seq{
            static_cast<uint32_t>(s1), static_cast<uint32_t>(s1 >> 32),
            static_cast<uint32_t>(s2), static_cast<uint32_t>(s2 >> 32),
            static_cast<uint32_t>(s3), static_cast<uint32_t>(s3 >> 32)};
        return std::mt19937_64(seq);
    }();
    return engine;
}

}  // namespace

GoalUUID GenerateGoalUUID() {
    auto& gen = ThreadLocalUuidEngine();
    const uint64_t hi = gen();
    const uint64_t lo = gen();

    GoalUUID uuid{};
    std::memcpy(uuid.data(), &hi, sizeof(hi));
    std::memcpy(uuid.data() + sizeof(hi), &lo, sizeof(lo));

    // Set version (4) and variant bits according to RFC 4122.
    uuid[6] = static_cast<uint8_t>((uuid[6] & 0x0F) | 0x40);  // Version 4
    uuid[8] = static_cast<uint8_t>((uuid[8] & 0x3F) | 0x80);  // Variant 10

    return uuid;
}

bool IsValidGoalUUID(const GoalUUID& goal_id) {
    uint64_t lo = 0;
    uint64_t hi = 0;
    std::memcpy(&lo, goal_id.data(), sizeof(lo));
    std::memcpy(&hi, goal_id.data() + sizeof(lo), sizeof(hi));
    return (lo | hi) != 0;
}

std::string ToString(GoalStatus status) {
    switch (status) {
        case GoalStatus::UNKNOWN:
            return "UNKNOWN";
        case GoalStatus::ACCEPTED:
            return "ACCEPTED";
        case GoalStatus::EXECUTING:
            return "EXECUTING";
        case GoalStatus::CANCELING:
            return "CANCELING";
        case GoalStatus::SUCCEEDED:
            return "SUCCEEDED";
        case GoalStatus::CANCELED:
            return "CANCELED";
        case GoalStatus::ABORTED:
            return "ABORTED";
    }
    return "INVALID(" + std::to_string(static_cast<int>(status)) + ")";
}

std::string ToString(ResultCode code) {
    switch (code) {
        case ResultCode::UNKNOWN:
            return "UNKNOWN";
        case ResultCode::SUCCEEDED:
            return "SUCCEEDED";
        case ResultCode::CANCELED:
            return "CANCELED";
        case ResultCode::ABORTED:
            return "ABORTED";
    }
    return "INVALID(" + std::to_string(static_cast<int>(code)) + ")";
}

std::string ToString(CancelGoalErrorCode code) {
    switch (code) {
        case CancelGoalErrorCode::ERROR_NONE:
            return "ERROR_NONE";
        case CancelGoalErrorCode::ERROR_REJECTED:
            return "ERROR_REJECTED";
        case CancelGoalErrorCode::ERROR_UNKNOWN_GOAL_ID:
            return "ERROR_UNKNOWN_GOAL_ID";
        case CancelGoalErrorCode::ERROR_GOAL_TERMINATED:
            return "ERROR_GOAL_TERMINATED";
    }
    return "INVALID(" + std::to_string(static_cast<int>(code)) + ")";
}

bool IsTerminalGoalStatus(GoalStatus status) {
    return status == GoalStatus::SUCCEEDED || status == GoalStatus::CANCELED ||
           status == GoalStatus::ABORTED;
}

}  // namespace action
}  // namespace autolink
