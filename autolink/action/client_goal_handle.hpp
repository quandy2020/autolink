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
 *
 * @file client_goal_handle.hpp
 * @brief Native goal evidence with exception-only local invalidation.
 */

#pragma once

#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

#include "autolink/action/exceptions.hpp"
#include "autolink/action/types.hpp"
#include "autolink/common/log.hpp"

namespace autolink {
namespace action {

// Forward declaration
template <typename ActionT>
class Client;

/**
 * @class ClientGoalHandle
 * @brief Class for interacting with goals sent from action clients.
 *
 * Use this class to check the status of a goal as well as get the result.
 * This class is not meant to be created by a user, instead it is created
 * when a goal has been accepted.
 *
 * @tparam ActionT The action type, which should have Goal, Feedback, and
 * Result types defined.
 */
template <typename ActionT>
class ClientGoalHandle
{
public:
    using Goal = typename ActionT::Goal;
    using Feedback = typename ActionT::Feedback;
    using Result = typename ActionT::Result;

    /**
     * @brief A wrapper that defines the result of an action.
     */
    struct WrappedResult {
        /// The unique identifier of the goal
        GoalUUID goal_id{};
        /// A status to indicate if the goal was canceled, aborted, or succeeded
        ResultCode code{static_cast<ResultCode>(0)};
        /// User defined fields sent back with an action
        std::shared_ptr<Result> result;
    };

    using FeedbackCallback =
        std::function<void(std::shared_ptr<ClientGoalHandle<ActionT>>,
                           std::shared_ptr<const Feedback>)>;
    using ResultCallback = std::function<void(const WrappedResult&)>;

    /**
     * @brief Get the unique ID for the goal.
     */
    const GoalUUID& GetGoalId() const {
        return goal_info_.goal_id;
    }

    /**
     * @brief Get the time when the goal was accepted.
     */
    int64_t GetGoalStamp() const {
        return goal_info_.stamp;
    }

    /**
     * @brief Status as int8_t; same encoding as ROS 2 action_msgs/GoalStatus
     * (see https://design.ros2.org/articles/actions.html): 0=unknown,
     * 1=accepted, 2=executing, 3=canceling, 4=succeeded, 5=canceled, 6=aborted.
     */
    int8_t GetStatus() const;

    /** Typed goal status (same values as GetStatus()). */
    GoalStatus GetGoalStatus() const;

    /** Terminal: status == succeeded (4). */
    bool IsSucceeded() const;

    /** Terminal: status == aborted (6). */
    bool IsAborted() const;

    /** Terminal: status == canceled (5). */
    bool IsCanceled() const;

    /**
     * @brief Check if an action client has subscribed to feedback for the goal.
     */
    bool IsFeedbackAware() const;

    /**
     * @brief Check if an action client has requested the result for the goal.
     */
    bool IsResultAware() const;

    /**
     * @brief Get a future to the goal result.
     *
     * @throws UnawareGoalHandleError If the goal handle is unaware of the
     * result.
     */
    std::shared_future<WrappedResult> AsyncGetResult();

    virtual ~ClientGoalHandle();

    /**
     * @brief Construct a new ClientGoalHandle object.
     */
    ClientGoalHandle(const GoalInfo& goal_info,
                     FeedbackCallback feedback_callback,
                     ResultCallback result_callback);

    // Client needs access to these private methods
    template <typename T>
    friend class Client;

private:
    void SetFeedbackCallback(FeedbackCallback callback);
    void SetResultCallback(ResultCallback callback);
    void CallFeedbackCallback(
        std::shared_ptr<ClientGoalHandle<ActionT>> shared_this,
        std::shared_ptr<const Feedback> feedback_message);

    /// Returns the previous value of awareness
    bool SetResultAwareness(bool awareness);

    void SetStatus(int8_t status);
    void SetResult(const WrappedResult& wrapped_result);
    void Invalidate(const UnawareGoalHandleError& ex);
    bool IsInvalidated() const;

    bool HasTerminalResult() const;
    void SetOwnerRuntime(const std::shared_ptr<void>& runtime);
    bool BelongsTo(const std::shared_ptr<void>& runtime) const;
    void SetMonitorReleaseCallback(std::function<void()> callback);

    GoalInfo goal_info_;  ///< Immutable identity and remote acceptance timestamp.
    std::exception_ptr invalidate_exception_{nullptr};  ///< Local uncertainty, never terminal proof.

    bool is_result_aware_{false};  ///< A native result monitor has been installed.
    bool promise_settled_{false};  ///< Promise has a remote value or a local exception.
    bool terminal_received_{false};  ///< Only a matching remote terminal result sets this.
    std::promise<WrappedResult> result_promise_;  ///< One observable value or exception.
    std::shared_future<WrappedResult> result_future_;  ///< Shared immutable result channel.

    FeedbackCallback feedback_callback_{nullptr};  ///< User callback invoked outside locks.
    ResultCallback result_callback_{nullptr};  ///< Receives actual terminal evidence only.
    int8_t status_{static_cast<int8_t>(GoalStatus::ACCEPTED)};  ///< Observed remote status.

    std::weak_ptr<void> owner_runtime_;  ///< Owning Client::Runtime identity.
    std::function<void()> on_monitor_release_;  ///< Fired when local monitoring stops.

    mutable std::recursive_mutex handle_mutex_;  ///< Protects promise, status and callbacks.
};

template <typename ActionT>
ClientGoalHandle<ActionT>::ClientGoalHandle(const GoalInfo& goal_info,
                                            FeedbackCallback feedback_callback,
                                            ResultCallback result_callback)
    : goal_info_(goal_info),
      result_future_(result_promise_.get_future()),
      feedback_callback_(std::move(feedback_callback)),
      result_callback_(std::move(result_callback)) {}

template <typename ActionT>
ClientGoalHandle<ActionT>::~ClientGoalHandle() {
    // Releasing a local handle cannot prove the remote goal has stopped.
    std::function<void()> release_cb;
    try {
        std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
        release_cb = std::move(on_monitor_release_);
        on_monitor_release_ = nullptr;
        if (!promise_settled_) {
            result_promise_.set_exception(
                std::make_exception_ptr(UnawareGoalHandleError()));
            promise_settled_ = true;
        }
    } catch (...) {
    }
    if (release_cb) {
        try {
            release_cb();
        } catch (...) {
        }
    }
}

template <typename ActionT>
int8_t ClientGoalHandle<ActionT>::GetStatus() const {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    return status_;
}

template <typename ActionT>
GoalStatus ClientGoalHandle<ActionT>::GetGoalStatus() const {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    return static_cast<GoalStatus>(status_);
}

template <typename ActionT>
bool ClientGoalHandle<ActionT>::IsSucceeded() const {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    return status_ == static_cast<int8_t>(GoalStatus::SUCCEEDED);
}

template <typename ActionT>
bool ClientGoalHandle<ActionT>::IsAborted() const {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    return status_ == static_cast<int8_t>(GoalStatus::ABORTED);
}

template <typename ActionT>
bool ClientGoalHandle<ActionT>::IsCanceled() const {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    return status_ == static_cast<int8_t>(GoalStatus::CANCELED);
}

template <typename ActionT>
bool ClientGoalHandle<ActionT>::IsFeedbackAware() const {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    return feedback_callback_ != nullptr;
}

template <typename ActionT>
bool ClientGoalHandle<ActionT>::IsResultAware() const {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    return is_result_aware_;
}

template <typename ActionT>
std::shared_future<typename ClientGoalHandle<ActionT>::WrappedResult>
ClientGoalHandle<ActionT>::AsyncGetResult() {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    if (this->IsInvalidated()) {
        std::rethrow_exception(invalidate_exception_);
    }
    if (!is_result_aware_) {
        throw UnawareGoalHandleError("Goal handle is not aware of the result");
    }
    return result_future_;
}

template <typename ActionT>
void ClientGoalHandle<ActionT>::SetFeedbackCallback(FeedbackCallback callback) {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    feedback_callback_ = std::move(callback);
}

template <typename ActionT>
void ClientGoalHandle<ActionT>::SetResultCallback(ResultCallback callback) {
    WrappedResult ready_result;
    bool invoke_now = false;
    {
        std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
        if (terminal_received_ && callback) {
            ready_result = result_future_.get();
            invoke_now = true;
        } else {
            result_callback_ = std::move(callback);
        }
    }
    if (invoke_now) {
        callback(ready_result);
    }
}

template <typename ActionT>
void ClientGoalHandle<ActionT>::CallFeedbackCallback(
    std::shared_ptr<ClientGoalHandle<ActionT>> shared_this,
    std::shared_ptr<const Feedback> feedback_message) {
    FeedbackCallback callback;
    {
        std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
        callback = feedback_callback_;
    }
    if (callback) {
        ADEBUG << "CallFeedbackCallback: calling user feedback callback";
        callback(std::move(shared_this), std::move(feedback_message));
    } else {
        ADEBUG << "CallFeedbackCallback: feedback callback is null";
    }
}

template <typename ActionT>
bool ClientGoalHandle<ActionT>::SetResultAwareness(bool awareness) {
    bool previous = false;
    std::function<void()> release_cb;
    {
        std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
        previous = is_result_aware_;
        is_result_aware_ = awareness;
        if (!awareness) {
            release_cb = std::move(on_monitor_release_);
            on_monitor_release_ = nullptr;
        }
    }
    if (release_cb) {
        try {
            release_cb();
        } catch (...) {
        }
    }
    return previous;
}

template <typename ActionT>
void ClientGoalHandle<ActionT>::SetStatus(int8_t status) {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    if (terminal_received_ ||
        status_ == static_cast<int8_t>(GoalStatus::SUCCEEDED) ||
        status_ == static_cast<int8_t>(GoalStatus::CANCELED) ||
        status_ == static_cast<int8_t>(GoalStatus::ABORTED)) {
        return;
    }
    status_ = status;
}

template <typename ActionT>
void ClientGoalHandle<ActionT>::SetResult(const WrappedResult& wrapped_result) {
    const bool terminal = wrapped_result.code == ResultCode::SUCCEEDED ||
                          wrapped_result.code == ResultCode::CANCELED ||
                          wrapped_result.code == ResultCode::ABORTED;
    if (!terminal || wrapped_result.goal_id != goal_info_.goal_id) {
        throw std::runtime_error("result is not a matching remote terminal");
    }
    ResultCallback callback;
    {
        std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
        if (terminal_received_) {
            return;
        }
        terminal_received_ = true;
        on_monitor_release_ = nullptr;
        status_ = static_cast<int8_t>(wrapped_result.code);
        if (!promise_settled_) {
            result_promise_.set_value(wrapped_result);
            promise_settled_ = true;
        }
        callback = result_callback_;
    }
    // A late real terminal still reaches cancellation ownership even when a
    // previously reported local exception cannot be replaced in the promise.
    try {
        if (callback) {
            callback(wrapped_result);
        }
    } catch (...) {
        AERROR << "native result callback threw";
    }
}

template <typename ActionT>
void ClientGoalHandle<ActionT>::Invalidate(const UnawareGoalHandleError& ex) {
    std::function<void()> release_cb;
    {
        std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
        if (terminal_received_) {
            return;
        }
        invalidate_exception_ = std::make_exception_ptr(ex);
        is_result_aware_ = false;
        release_cb = std::move(on_monitor_release_);
        on_monitor_release_ = nullptr;
        if (!promise_settled_) {
            result_promise_.set_exception(invalidate_exception_);
            promise_settled_ = true;
        }
    }
    if (release_cb) {
        try {
            release_cb();
        } catch (...) {
        }
    }
}

template <typename ActionT>
bool ClientGoalHandle<ActionT>::IsInvalidated() const {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    return invalidate_exception_ != nullptr;
}

template <typename ActionT>
bool ClientGoalHandle<ActionT>::HasTerminalResult() const {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    return terminal_received_;
}

template <typename ActionT>
void ClientGoalHandle<ActionT>::SetOwnerRuntime(
    const std::shared_ptr<void>& runtime) {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    owner_runtime_ = runtime;
}

template <typename ActionT>
bool ClientGoalHandle<ActionT>::BelongsTo(
    const std::shared_ptr<void>& runtime) const {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    auto locked = owner_runtime_.lock();
    return locked != nullptr && locked == runtime;
}

template <typename ActionT>
void ClientGoalHandle<ActionT>::SetMonitorReleaseCallback(
    std::function<void()> callback) {
    std::lock_guard<std::recursive_mutex> lock(handle_mutex_);
    if (!is_result_aware_ || terminal_received_) {
        return;
    }
    on_monitor_release_ = std::move(callback);
}

}  // namespace action
}  // namespace autolink
