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

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace autolink {
namespace action {

// UUID size (16 bytes for RFC-4122 compliant UUID)
constexpr size_t UUID_SIZE = 16;

// Goal UUID type
using GoalUUID = std::array<uint8_t, UUID_SIZE>;

// Goal status enumeration — numeric values match ROS 2 action goal states
// (action_msgs/msg/GoalStatus and https://design.ros2.org/articles/actions.html
// "Goal States": UNKNOWN..ABORTED = 0..6).
enum class GoalStatus : int8_t {
    UNKNOWN = 0,
    ACCEPTED = 1,
    EXECUTING = 2,
    CANCELING = 3,
    SUCCEEDED = 4,
    CANCELED = 5,
    ABORTED = 6
};

// Goal response enumeration
enum class GoalResponse : int8_t {
    REJECT = 1,
    ACCEPT_AND_EXECUTE = 2,
    ACCEPT_AND_DEFER = 3
};

// Cancel response enumeration (server cancel callback return value)
enum class CancelResponse : int8_t { REJECT = 1, ACCEPT = 2 };

// Cancel goal service error codes — values match ROS 2
// action_msgs/srv/CancelGoal.
enum class CancelGoalErrorCode : int8_t {
    ERROR_NONE = 0,
    ERROR_REJECTED = 1,
    ERROR_UNKNOWN_GOAL_ID = 2,
    ERROR_GOAL_TERMINATED = 3
};

// Terminal result codes only; values match ROS 2 terminal GoalStatus values.
enum class ResultCode : int8_t {
    UNKNOWN = 0,
    SUCCEEDED = 4,
    CANCELED = 5,
    ABORTED = 6
};

// Goal info structure
struct GoalInfo {
    GoalUUID goal_id;
    int64_t stamp;  // Timestamp in nanoseconds
};

/**
 * @brief Configurable options for an action Server (aligned with ROS 2
 *        rcl_action_server_options_t).
 */
struct ServerOptions {
    /// How long terminal goal results are retained before expiration.
    /// Matches ROS 2 default (15 minutes). Zero or negative disables TTL.
    std::chrono::nanoseconds result_timeout = std::chrono::minutes(15);

    /// Upper bound on cached terminal results to prevent unbounded memory
    /// growth under high goal churn. Zero disables the cap.
    std::size_t max_stored_results = 1024;

    /// Maximum number of recent terminal goal entries included in /status
    /// broadcasts alongside all active goals.
    std::size_t max_status_terminal_entries = 64;
};

/**
 * @brief Fast, collision-resistant hash functor for GoalUUID that does not
 *        depend on std::hash<GoalUUID> (safe even when
 *        AUTOLINK_SKIP_GOAL_UUID_STD_HASH is defined).
 */
struct GoalUUIDHash {
    size_t operator()(const GoalUUID& uuid) const noexcept {
        uint64_t lo = 0;
        uint64_t hi = 0;
        std::memcpy(&lo, uuid.data(), sizeof(lo));
        std::memcpy(&hi, uuid.data() + sizeof(lo), sizeof(hi));
        // SplitMix64 avalanche combination of the two 64-bit halves.
        uint64_t h = lo ^ (hi * 0x9e3779b97f4a7c15ULL + 0x9e3779b97f4a7c15ULL +
                           (lo << 6) + (lo >> 2));
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 27;
        h *= 0x94d049bb133111ebULL;
        h ^= h >> 31;
        return static_cast<size_t>(h);
    }
};

/**
 * @brief Convert a goal UUID to a human-readable string.
 *
 * @param goal_id The goal UUID to convert.
 * @return std::string A string representation of the UUID.
 */
std::string ToString(const GoalUUID& goal_id);

/** ROS 2–aligned status name for logging (matches GoalStatus enum). */
std::string ToString(GoalStatus status);

/** ROS 2–aligned terminal status name for logging (matches ResultCode). */
std::string ToString(ResultCode code);

/** ROS 2–aligned cancel error code name for logging. */
std::string ToString(CancelGoalErrorCode code);

/** True if \p status is a terminal goal state in ROS 2 terms. */
bool IsTerminalGoalStatus(GoalStatus status);

/**
 * @brief Generate a new unique goal UUID (thread-safe, RFC-4122 v4).
 *
 * @return GoalUUID A new unique goal UUID.
 */
GoalUUID GenerateGoalUUID();

/**
 * @brief Check if a goal UUID is valid (not all zeros).
 *
 * @param goal_id The goal UUID to check.
 * @return true if valid, false otherwise.
 */
bool IsValidGoalUUID(const GoalUUID& goal_id);

/** True when all UUID bytes are zero (cancel-all request in ROS 2 action spec). */
inline bool IsZeroGoalUUID(const GoalUUID& goal_id) {
    return !IsValidGoalUUID(goal_id);
}

}  // namespace action
}  // namespace autolink

#ifndef AUTOLINK_SKIP_GOAL_UUID_STD_HASH
// Hash / order for GoalUUID in autolink-only builds. Skip when linking with ROS
// (rclcpp_action already specializes std::hash for the same array type).
namespace std {
template <>
struct hash<autolink::action::GoalUUID> {
    size_t operator()(const autolink::action::GoalUUID& uuid) const noexcept {
        return autolink::action::GoalUUIDHash{}(uuid);
    }
};

// Less than operator for GoalUUID to use in map
template <>
struct less<autolink::action::GoalUUID> {
    bool operator()(const autolink::action::GoalUUID& lhs,
                    const autolink::action::GoalUUID& rhs) const {
        return lhs < rhs;
    }
};
}  // namespace std
#endif  // AUTOLINK_SKIP_GOAL_UUID_STD_HASH
