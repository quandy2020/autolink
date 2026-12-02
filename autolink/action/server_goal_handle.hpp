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

#include <functional>
#include <memory>
#include <mutex>
#include <utility>

#include "autolink/action/types.hpp"
#include "autolink/common/log.hpp"

namespace autolink {
namespace action {

// Forward declaration
template <typename ActionT>
class Server;

// Forward declaration for friend
template <typename ActionT>
class ServerGoalHandle;

/**
 * @class ServerGoalHandle
 * @brief Class to interact with goals on a server.
 *
 * Goal state machine aligns with ROS 2 action design:
 *   ACCEPTED  --Execute()-->  EXECUTING
 *   ACCEPTED  --Cancel----->  CANCELING
 *   ACCEPTED  --Abort()---->  ABORTED
 *   EXECUTING --Cancel----->  CANCELING
 *   EXECUTING --Succeed()-->  SUCCEEDED
 *   EXECUTING --Abort()---->  ABORTED
 *   CANCELING --Succeed()-->  SUCCEEDED
 *   CANCELING --Canceled()->  CANCELED
 *   CANCELING --Abort()---->  ABORTED
 *
 * @tparam ActionT The action type, which should have Goal, Feedback, and
 * Result types defined.
 */
template <typename ActionT>
class ServerGoalHandle
{
public:
    using Goal = typename ActionT::Goal;
    using Feedback = typename ActionT::Feedback;
    using Result = typename ActionT::Result;

    using TerminalCallback =
        std::function<void(const GoalUUID&, std::shared_ptr<Result>)>;
    using TerminalStatusCallback = std::function<void(
        const GoalUUID&, GoalStatus, std::shared_ptr<Result>)>;

    /**
     * @brief Get the user provided message describing the goal.
     */
    const std::shared_ptr<const Goal> GetGoal() const {
        return goal_;
    }

    /**
     * @brief Get the unique identifier of the goal.
     */
    const GoalUUID& GetGoalId() const {
        return uuid_;
    }

    /**
     * @brief Check if client has requested this goal be cancelled.
     */
    bool IsCanceling() const;

    /**
     * @brief Transition ACCEPTED or EXECUTING to CANCELING after cancel is
     * accepted. Called by Server::HandleCancelGoal; not for application use.
     *
     * @return true if the goal transitioned to CANCELING.
     */
    bool NotifyCancelRequestAccepted();

    /**
     * @brief Check if goal is accepted, executing, or canceling.
     *
     * @return false if goal has reached a terminal state.
     */
    bool IsActive() const;

    /**
     * @brief Check if goal is executing.
     */
    bool IsExecuting() const;

    /**
     * @brief Send an update about the progress of a goal.
     *
     * Allowed while the goal is EXECUTING or CANCELING (ROS 2 semantics).
     */
    void PublishFeedback(std::shared_ptr<Feedback> feedback_msg);

    /**
     * @brief Get the current status of the goal.
     */
    GoalStatus GetStatus() const;

    /** Same encoding as ROS 2 action_msgs/GoalStatus (0..6). */
    int8_t GetStatusCode() const {
        return static_cast<int8_t>(GetStatus());
    }

    bool IsSucceeded() const;
    bool IsAborted() const;
    bool IsCanceled() const;

    /**
     * @brief Indicate that a goal could not be reached and has been aborted.
     *
     * Valid from ACCEPTED, EXECUTING, or CANCELING (ROS 2 semantics).
     */
    void Abort(std::shared_ptr<Result> result_msg);

    /**
     * @brief Indicate that a goal has succeeded.
     *
     * Valid from EXECUTING or CANCELING (ROS 2 semantics).
     */
    void Succeed(std::shared_ptr<Result> result_msg);

    /**
     * @brief Indicate that a goal has been canceled.
     *
     * Valid from CANCELING.
     */
    void Canceled(std::shared_ptr<Result> result_msg);

    /**
     * @brief Indicate that the server is starting to execute a goal.
     *
     * Transitions ACCEPTED -> EXECUTING. Idempotent if already EXECUTING
     * (e.g., when goal was accepted with ACCEPT_AND_EXECUTE).
     */
    void Execute();

    virtual ~ServerGoalHandle();

    /**
     * @brief Construct a new ServerGoalHandle object (legacy 5-arg signature).
     */
    ServerGoalHandle(
        const GoalUUID& uuid, std::shared_ptr<const Goal> goal,
        TerminalCallback on_terminal_state,
        std::function<void(const GoalUUID&)> on_executing,
        std::function<void(std::shared_ptr<Feedback>)> publish_feedback);

    /**
     * @brief Construct a new ServerGoalHandle object with explicit initial
     * status and terminal status notification (used by Server).
     */
    ServerGoalHandle(
        const GoalUUID& uuid, std::shared_ptr<const Goal> goal,
        GoalStatus initial_status,
        TerminalStatusCallback on_terminal_status,
        std::function<void(const GoalUUID&)> on_executing,
        std::function<void(std::shared_ptr<Feedback>)> publish_feedback);

private:
    void NotifyTerminal(GoalStatus final_status,
                        std::shared_ptr<Result> result_msg);

    GoalUUID uuid_;
    std::shared_ptr<const Goal> goal_;
    mutable std::mutex status_mutex_;
    GoalStatus status_;

    TerminalStatusCallback on_terminal_status_;
    std::function<void(const GoalUUID&)> on_executing_;
    std::function<void(std::shared_ptr<Feedback>)> publish_feedback_;
};

template <typename ActionT>
ServerGoalHandle<ActionT>::ServerGoalHandle(
    const GoalUUID& uuid, std::shared_ptr<const Goal> goal,
    TerminalCallback on_terminal_state,
    std::function<void(const GoalUUID&)> on_executing,
    std::function<void(std::shared_ptr<typename ActionT::Feedback>)>
        publish_feedback)
    : uuid_(uuid),
      goal_(std::move(goal)),
      status_(GoalStatus::ACCEPTED),
      on_terminal_status_(
          on_terminal_state
              ? TerminalStatusCallback(
                    [cb = std::move(on_terminal_state)](
                        const GoalUUID& id, GoalStatus /*status*/,
                        std::shared_ptr<Result> res) { cb(id, std::move(res)); })
              : TerminalStatusCallback{}),
      on_executing_(std::move(on_executing)),
      publish_feedback_(std::move(publish_feedback)) {}

template <typename ActionT>
ServerGoalHandle<ActionT>::ServerGoalHandle(
    const GoalUUID& uuid, std::shared_ptr<const Goal> goal,
    GoalStatus initial_status,
    TerminalStatusCallback on_terminal_status,
    std::function<void(const GoalUUID&)> on_executing,
    std::function<void(std::shared_ptr<typename ActionT::Feedback>)>
        publish_feedback)
    : uuid_(uuid),
      goal_(std::move(goal)),
      status_(initial_status),
      on_terminal_status_(std::move(on_terminal_status)),
      on_executing_(std::move(on_executing)),
      publish_feedback_(std::move(publish_feedback)) {}

template <typename ActionT>
ServerGoalHandle<ActionT>::~ServerGoalHandle() {
    bool need_abort = false;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        if (!IsTerminalGoalStatus(status_)) {
            status_ = GoalStatus::ABORTED;
            need_abort = true;
        }
    }
    // Invoke callback outside status_mutex_ so re-entrant status queries
    // cannot deadlock and the terminal status is explicitly ABORTED.
    if (need_abort) {
        NotifyTerminal(GoalStatus::ABORTED, std::make_shared<Result>());
    }
}

template <typename ActionT>
void ServerGoalHandle<ActionT>::NotifyTerminal(
    GoalStatus final_status, std::shared_ptr<Result> result_msg) {
    if (!on_terminal_status_) {
        return;
    }
    if (!result_msg) {
        result_msg = std::make_shared<Result>();
    }
    on_terminal_status_(uuid_, final_status, std::move(result_msg));
}

template <typename ActionT>
bool ServerGoalHandle<ActionT>::IsCanceling() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_ == GoalStatus::CANCELING;
}

template <typename ActionT>
bool ServerGoalHandle<ActionT>::NotifyCancelRequestAccepted() {
    std::lock_guard<std::mutex> lock(status_mutex_);
    if (status_ == GoalStatus::ACCEPTED || status_ == GoalStatus::EXECUTING) {
        status_ = GoalStatus::CANCELING;
        return true;
    }
    return false;
}

template <typename ActionT>
bool ServerGoalHandle<ActionT>::IsActive() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_ == GoalStatus::ACCEPTED ||
           status_ == GoalStatus::EXECUTING || status_ == GoalStatus::CANCELING;
}

template <typename ActionT>
bool ServerGoalHandle<ActionT>::IsExecuting() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_ == GoalStatus::EXECUTING;
}

template <typename ActionT>
void ServerGoalHandle<ActionT>::PublishFeedback(
    std::shared_ptr<typename ActionT::Feedback> feedback_msg) {
    if (!feedback_msg) {
        AWARN << "PublishFeedback: received null feedback message";
        return;
    }

    const GoalStatus current_status = GetStatus();
    if (current_status != GoalStatus::EXECUTING &&
        current_status != GoalStatus::CANCELING) {
        AWARN << "PublishFeedback: goal is not executing or canceling. "
                 "Current status: "
              << ToString(current_status) << ". Goal ID: " << ToString(uuid_);
        return;
    }

    if (publish_feedback_) {
        publish_feedback_(std::move(feedback_msg));
    } else {
        AWARN << "ServerGoalHandle::PublishFeedback: publish_feedback_ "
                 "callback is null for goal ID: "
              << ToString(uuid_);
    }
}

template <typename ActionT>
GoalStatus ServerGoalHandle<ActionT>::GetStatus() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_;
}

template <typename ActionT>
bool ServerGoalHandle<ActionT>::IsSucceeded() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_ == GoalStatus::SUCCEEDED;
}

template <typename ActionT>
bool ServerGoalHandle<ActionT>::IsAborted() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_ == GoalStatus::ABORTED;
}

template <typename ActionT>
bool ServerGoalHandle<ActionT>::IsCanceled() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_ == GoalStatus::CANCELED;
}

template <typename ActionT>
void ServerGoalHandle<ActionT>::Execute() {
    bool should_call_callback = false;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        if (status_ == GoalStatus::ACCEPTED) {
            status_ = GoalStatus::EXECUTING;
            ADEBUG << "ServerGoalHandle::Execute: status changed to EXECUTING "
                      "for goal ID: "
                   << ToString(uuid_);
            should_call_callback = (on_executing_ != nullptr);
        } else if (status_ == GoalStatus::EXECUTING) {
            // Idempotent when goal was already started via ACCEPT_AND_EXECUTE.
            return;
        } else {
            AWARN << "ServerGoalHandle::Execute: status is not ACCEPTED, "
                     "current status="
                  << ToString(status_) << " for goal ID: " << ToString(uuid_);
            return;
        }
    }
    if (should_call_callback) {
        on_executing_(uuid_);
    }
}

template <typename ActionT>
void ServerGoalHandle<ActionT>::Abort(
    std::shared_ptr<typename ActionT::Result> result_msg) {
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        if (status_ != GoalStatus::ACCEPTED &&
            status_ != GoalStatus::EXECUTING &&
            status_ != GoalStatus::CANCELING) {
            return;
        }
        status_ = GoalStatus::ABORTED;
    }
    NotifyTerminal(GoalStatus::ABORTED, std::move(result_msg));
}

template <typename ActionT>
void ServerGoalHandle<ActionT>::Succeed(
    std::shared_ptr<typename ActionT::Result> result_msg) {
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        if (status_ != GoalStatus::EXECUTING &&
            status_ != GoalStatus::CANCELING) {
            return;
        }
        status_ = GoalStatus::SUCCEEDED;
    }
    NotifyTerminal(GoalStatus::SUCCEEDED, std::move(result_msg));
}

template <typename ActionT>
void ServerGoalHandle<ActionT>::Canceled(
    std::shared_ptr<typename ActionT::Result> result_msg) {
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        if (status_ != GoalStatus::CANCELING) {
            return;
        }
        status_ = GoalStatus::CANCELED;
    }
    NotifyTerminal(GoalStatus::CANCELED, std::move(result_msg));
}

}  // namespace action
}  // namespace autolink
