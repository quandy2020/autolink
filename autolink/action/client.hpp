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
 * @file client.hpp
 * @brief Native action transport with facade-independent asynchronous ownership.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "autolink/action/client_goal_handle.hpp"
#include "autolink/action/exceptions.hpp"
#include "autolink/action/internal_executor.hpp"
#include "autolink/action/internal_types.hpp"
#include "autolink/action/result_response_wait.hpp"
#include "autolink/action/types.hpp"
#include "autolink/common/log.hpp"
#include "autolink/common/macros.hpp"
#include "autolink/node/node.hpp"
#include "autolink/node/reader.hpp"
#include "autolink/service/client.hpp"
#include "autolink/service_discovery/topology_manager.hpp"

namespace autolink {
namespace action {

// Forward declaration
template <typename ActionT>
class Client;

/**
 * @class Client
 * @brief Action client implementation aligned with ROS 2 action semantics.
 *
 * Key properties:
 * - Fully event-driven RPCs (SendGoal, CancelGoal, Deferred GetResult) with
 *   zero per-goal OS threads and zero 100ms result polling against deferred
 *   servers (with automatic fallback for legacy non-deferred servers).
 * - Facade-independent Runtime state so committed goals survive Client release.
 * - Clean Node reader deregistration on destruction so recreating a Client on
 *   the same Node succeeds.
 *
 * @tparam ActionT The action type, which should have Goal, Feedback, and
 * Result types defined.
 */
template <typename ActionT>
class Client
{
public:
    using Goal = typename ActionT::Goal;
    using Feedback = typename ActionT::Feedback;
    using Result = typename ActionT::Result;
    using GoalHandle = ClientGoalHandle<ActionT>;
    using WrappedResult = typename GoalHandle::WrappedResult;

    /**
     * @brief Defines shared_ptr and weak_ptr for Client.
     */
    AUTOLINK_SHARED_PTR_DEFINITIONS(Client)

    /// Options for sending a goal.
    struct SendGoalOptions {
        /// Function called when the goal is accepted or rejected.
        std::function<void(std::shared_ptr<GoalHandle>)> goal_response_callback;

        /// Function called whenever feedback is received for the goal.
        typename GoalHandle::FeedbackCallback feedback_callback;

        /// Function called when the result for the goal is received.
        typename GoalHandle::ResultCallback result_callback;

        /// Register the generated UUID before the request can reach transport.
        std::function<void(const GoalUUID&)> goal_request_callback;
        /// A real negative send_goal response; unlike timeout, proves rejection.
        std::function<void(const GoalUUID&)> goal_rejection_callback;
        /// Indeterminate transmission/acceptance failure, never a terminal ACK.
        std::function<void(const GoalUUID&, std::exception_ptr)>
            goal_error_callback;

        /// Acceptance RPC timeout (default 10s).
        std::chrono::milliseconds goal_response_timeout{
            std::chrono::seconds(10)};
    };

    /**
     * @brief Construct a new Client object.
     *
     * @param node The node to create the client on.
     * @param action_name The name of the action.
     */
    explicit Client(std::shared_ptr<Node> node, const std::string& action_name)
        : node_(std::move(node)), action_name_(action_name) {
        Init();
    }

    /**
     * @brief Release subscriptions without invalidating outstanding goal evidence.
     * Committed workers and cancellation retain Runtime until they finish.
     * Destruction is not a remote stop; the invocation owner must cancel/drain.
     */
    virtual ~Client() {
        if (feedback_reader_) {
            feedback_reader_.reset();
            if (node_) {
                node_->DeleteReader(action_name_ + "/feedback");
            }
        }
        if (status_reader_) {
            status_reader_.reset();
            if (node_) {
                node_->DeleteReader(action_name_ + "/status");
            }
        }
    }

    /**
     * @brief Send an action goal and asynchronously get the result.
     */
    std::shared_future<std::shared_ptr<GoalHandle>> AsyncSendGoal(
        const Goal& goal, const SendGoalOptions& options = SendGoalOptions());

    /**
     * @brief Asynchronously get the result for an active goal.
     *
     * @throws UnknownGoalHandleError If the goal is unknown.
     */
    std::shared_future<WrappedResult> AsyncGetResult(
        std::shared_ptr<GoalHandle> goal_handle,
        typename GoalHandle::ResultCallback result_callback = nullptr);

    /**
     * @brief Asynchronously request a goal be canceled.
     *
     * @throws UnknownGoalHandleError If the goal is unknown.
     */
    std::shared_future<bool> AsyncCancelGoal(
        std::shared_ptr<GoalHandle> goal_handle);

    /**
     * @brief Cancel one generated UUID even when acceptance is still uncertain.
     */
    std::shared_future<bool> AsyncCancelGoalById(const GoalUUID& goal_id);

    /// Goal-specific cancellation transport independent of this Client facade.
    using GoalCancel = std::function<std::shared_future<bool>(const GoalUUID&)>;
    /**
     * @brief Retain cancellation services for an already registered goal.
     */
    GoalCancel MakeGoalCancelCallback() const {
        const auto runtime = runtime_;
        return [runtime](const GoalUUID& id) { return CancelById(runtime, id); };
    }

    /**
     * @brief Asynchronously request cancellation of all goals on the server.
     */
    std::shared_future<bool> AsyncCancelAllGoals();

    /**
     * @brief Check if the action server is ready.
     */
    bool ActionServerIsReady() const;

    /**
     * @brief Wait until the action server is ready (event-driven).
     */
    template <typename RatioT = std::milli>
    bool WaitForActionServer(
        std::chrono::duration<int64_t, RatioT> timeout =
            std::chrono::duration<int64_t, RatioT>(-1)) {
        return WaitForActionServerNanoseconds(
            std::chrono::duration_cast<std::chrono::nanoseconds>(timeout));
    }

private:
    /** @brief Shared transport state which outlives the public Client facade. */
    struct Runtime {
        std::shared_ptr<Node> node;  ///< Retains the native service infrastructure.
        std::shared_ptr<autolink::Client<internal::SendGoalRequest<ActionT>,
                                         internal::SendGoalResponse>>
            send_goal;
        std::shared_ptr<autolink::Client<internal::CancelGoalRequest,
                                         internal::CancelGoalResponse>>
            cancel_goal;
        std::shared_ptr<autolink::Client<internal::GetResultRequest,
                                         internal::GetResultResponse<ActionT>>>
            get_result;
        std::mutex mutex;  ///< Registry lock; never held across callbacks/handle methods.
        std::unordered_map<GoalUUID, std::weak_ptr<GoalHandle>, GoalUUIDHash>
            goal_handles;
        /// Goals awaiting SendGoalResponse (buffers early feedback if server
        /// handle_accepted runs faster than SendGoalResponse returns).
        std::unordered_map<GoalUUID, std::vector<std::shared_ptr<Feedback>>,
                           GoalUUIDHash>
            pending_early_feedbacks;
    };

    bool WaitForActionServerNanoseconds(std::chrono::nanoseconds time_out);

    void Init();

    /** @brief Monitor results using shared services without a facade pointer. */
    static std::shared_future<WrappedResult> StartResultPolling(
        const std::shared_ptr<Runtime>& runtime,
        std::shared_ptr<GoalHandle> goal_handle,
        typename GoalHandle::ResultCallback result_callback);

    /** @brief Initiate UUID cancellation using retained services outside locks. */
    static std::shared_future<bool> CancelById(
        const std::shared_ptr<Runtime>& runtime, const GoalUUID& goal_id);

    /** @brief Dispatch feedback outside the handle registry mutex. */
    static void HandleFeedback(
        const std::shared_ptr<Runtime>& runtime,
        const std::shared_ptr<internal::FeedbackMessage<ActionT>>&
            feedback_msg);

    /** @brief Apply status without holding the registry lock across a handle. */
    static void HandleStatus(
        const std::shared_ptr<Runtime>& runtime,
        const std::shared_ptr<internal::StatusMessage>& status_msg);

    std::shared_ptr<Node> node_;
    std::string action_name_;

    // Services
    std::shared_ptr<autolink::Client<internal::SendGoalRequest<ActionT>,
                                     internal::SendGoalResponse>>
        send_goal_client_;
    std::shared_ptr<autolink::Client<internal::CancelGoalRequest,
                                     internal::CancelGoalResponse>>
        cancel_goal_client_;
    std::shared_ptr<autolink::Client<internal::GetResultRequest,
                                     internal::GetResultResponse<ActionT>>>
        get_result_client_;

    // Subscribers
    std::shared_ptr<Reader<internal::FeedbackMessage<ActionT>>>
        feedback_reader_;
    std::shared_ptr<Reader<internal::StatusMessage>> status_reader_;

    std::shared_ptr<Runtime> runtime_{std::make_shared<Runtime>()};
};

template <typename ActionT>
void Client<ActionT>::Init() {
    send_goal_client_ = node_->CreateClient<internal::SendGoalRequest<ActionT>,
                                            internal::SendGoalResponse>(
        action_name_ + "/send_goal");

    cancel_goal_client_ = node_->CreateClient<internal::CancelGoalRequest,
                                              internal::CancelGoalResponse>(
        action_name_ + "/cancel_goal");

    get_result_client_ =
        node_->CreateClient<internal::GetResultRequest,
                            internal::GetResultResponse<ActionT>>(
            action_name_ + "/get_result");

    runtime_->node = node_;
    runtime_->send_goal = send_goal_client_;
    runtime_->cancel_goal = cancel_goal_client_;
    runtime_->get_result = get_result_client_;

    const std::weak_ptr<Runtime> weak_runtime = runtime_;
    auto feedback_callback =
        [weak_runtime](
            const std::shared_ptr<internal::FeedbackMessage<ActionT>>&
                message) {
            if (auto runtime = weak_runtime.lock()) {
                HandleFeedback(runtime, message);
            }
        };
    feedback_reader_ = node_->CreateReader<internal::FeedbackMessage<ActionT>>(
        action_name_ + "/feedback", feedback_callback);
    if (!feedback_reader_) {
        AERROR << "Client::Init: Failed to create feedback reader";
    }

    auto status_callback =
        [weak_runtime](
            const std::shared_ptr<internal::StatusMessage>& message) {
            if (auto runtime = weak_runtime.lock()) {
                HandleStatus(runtime, message);
            }
        };
    status_reader_ = node_->CreateReader<internal::StatusMessage>(
        action_name_ + "/status", status_callback);
}

template <typename ActionT>
std::shared_future<std::shared_ptr<typename Client<ActionT>::GoalHandle>>
Client<ActionT>::AsyncSendGoal(const Goal& goal,
                               const SendGoalOptions& options) {
    const auto runtime = runtime_;
    auto promise =
        std::make_shared<std::promise<std::shared_ptr<GoalHandle>>>();
    auto future = promise->get_future().share();
    const GoalUUID goal_id = GenerateGoalUUID();

    // These notifications are task-owned and must not escape a transport worker.
    const auto notify_response = [options](std::shared_ptr<GoalHandle> handle) {
        try {
            if (options.goal_response_callback) {
                options.goal_response_callback(std::move(handle));
            }
        } catch (...) {
            AERROR << "goal response callback threw";
        }
    };
    const auto cleanup_pending_early = [runtime, goal_id]() {
        std::lock_guard<std::mutex> lock(runtime->mutex);
        runtime->pending_early_feedbacks.erase(goal_id);
    };
    const auto notify_error = [options, goal_id, promise, notify_response,
                               cleanup_pending_early](std::exception_ptr error) {
        cleanup_pending_early();
        try {
            if (options.goal_error_callback) {
                options.goal_error_callback(goal_id, error);
            }
        } catch (...) {
            AERROR << "goal error callback threw";
        }
        try {
            promise->set_exception(error);
        } catch (...) {
        }
        notify_response(nullptr);  // Legacy callback; error is not rejection.
    };

    try {
        if (options.goal_request_callback) {
            options.goal_request_callback(goal_id);
        }
        auto request = std::make_shared<internal::SendGoalRequest<ActionT>>();
        request->goal_id = goal_id;
        request->goal = goal;
        if (!runtime->send_goal) {
            throw std::runtime_error("send_goal transport unavailable");
        }

        // Register goal_id as in-flight before transmitting so any feedback
        // published before SendGoalResponse arrives is buffered instead of lost.
        {
            std::lock_guard<std::mutex> lock(runtime->mutex);
            runtime->pending_early_feedbacks.emplace(
                goal_id, std::vector<std::shared_ptr<Feedback>>{});
        }

        struct SendCallState {
            std::atomic<bool> settled{false};
            std::atomic<internal::ActionExecutor::TimerToken> timer_token{
                internal::ActionExecutor::kInvalidTimerToken};
        };
        auto call_state = std::make_shared<SendCallState>();

        using ServiceResponseFuture = typename autolink::Client<
            internal::SendGoalRequest<ActionT>,
            internal::SendGoalResponse>::SharedFuture;

        auto response_future = runtime->send_goal->AsyncSendRequest(
            request,
            [runtime, promise, goal_id, options, call_state, notify_response,
             notify_error,
             cleanup_pending_early](ServiceResponseFuture resp_future) {
                if (call_state->settled.exchange(true,
                                                 std::memory_order_acq_rel)) {
                    return;
                }
                const auto token = call_state->timer_token.exchange(
                    internal::ActionExecutor::kInvalidTimerToken,
                    std::memory_order_acq_rel);
                if (token != internal::ActionExecutor::kInvalidTimerToken) {
                    internal::ActionExecutor::Instance().CancelTimer(token);
                }

                std::shared_ptr<internal::SendGoalResponse> response;
                std::exception_ptr get_error;
                try {
                    response = resp_future.get();
                } catch (...) {
                    get_error = std::current_exception();
                }

                // Register accepted GoalHandle immediately before dispatching
                // user callbacks so subsequent feedback/status packets hit the
                // live handle directly.
                std::shared_ptr<GoalHandle> accepted_handle;
                std::vector<std::shared_ptr<Feedback>> early_feedbacks;
                if (!get_error && response && response->accepted) {
                    GoalInfo info;
                    info.goal_id = goal_id;
                    info.stamp = response->stamp;
                    accepted_handle = std::make_shared<GoalHandle>(
                        info, options.feedback_callback,
                        options.result_callback);
                    accepted_handle->SetOwnerRuntime(runtime);
                    std::lock_guard<std::mutex> lock(runtime->mutex);
                    runtime->goal_handles[goal_id] = accepted_handle;
                    auto pit = runtime->pending_early_feedbacks.find(goal_id);
                    if (pit != runtime->pending_early_feedbacks.end()) {
                        early_feedbacks = std::move(pit->second);
                        runtime->pending_early_feedbacks.erase(pit);
                    }
                } else {
                    cleanup_pending_early();
                }

                internal::ActionExecutor::Instance().Post(
                    [runtime, promise, goal_id, options,
                     response = std::move(response), get_error,
                     accepted_handle = std::move(accepted_handle),
                     early_feedbacks = std::move(early_feedbacks),
                     notify_response, notify_error]() {
                        try {
                            if (get_error) {
                                std::rethrow_exception(get_error);
                            }
                            if (!response) {
                                throw std::runtime_error(
                                    "send_goal null transport response");
                            }
                            if (!response->accepted) {
                                try {
                                    if (options.goal_rejection_callback) {
                                        options.goal_rejection_callback(goal_id);
                                    }
                                } catch (...) {
                                    AERROR << "goal rejection callback threw";
                                }
                                promise->set_value(nullptr);
                                notify_response(nullptr);
                                return;
                            }

                            // Install result awareness before either callback
                            // or waiter can query AsyncGetResult.
                            StartResultPolling(runtime, accepted_handle,
                                               options.result_callback);
                            promise->set_value(accepted_handle);
                            notify_response(accepted_handle);
                            for (auto& fb : early_feedbacks) {
                                try {
                                    accepted_handle->CallFeedbackCallback(
                                        accepted_handle, std::move(fb));
                                } catch (...) {
                                    AERROR << "action feedback callback threw";
                                }
                            }
                        } catch (...) {
                            notify_error(std::current_exception());
                        }
                    });
            });

        if (!response_future.valid()) {
            if (!call_state->settled.exchange(true,
                                              std::memory_order_acq_rel)) {
                throw std::runtime_error(
                    "send_goal transport returned an invalid future");
            }
            return future;
        }

        // Schedule timeout only if response has not already arrived inline.
        if (!call_state->settled.load(std::memory_order_acquire)) {
            const auto timeout = options.goal_response_timeout.count() > 0
                                     ? options.goal_response_timeout
                                     : std::chrono::milliseconds(10000);
            const auto token =
                internal::ActionExecutor::Instance().ScheduleAfter(
                    timeout, [runtime, request, call_state, notify_error]() {
                        if (call_state->settled.exchange(
                                true, std::memory_order_acq_rel)) {
                            return;
                        }
                        if (runtime->send_goal) {
                            runtime->send_goal->RemovePendingRequest(request);
                        }
                        notify_error(std::make_exception_ptr(std::runtime_error(
                            "send_goal acceptance timeout; remote state "
                            "unknown")));
                    });
            call_state->timer_token.store(token, std::memory_order_release);
            // If settled raced with scheduling, cancel immediately.
            if (call_state->settled.load(std::memory_order_acquire)) {
                const auto prev = call_state->timer_token.exchange(
                    internal::ActionExecutor::kInvalidTimerToken,
                    std::memory_order_acq_rel);
                if (prev != internal::ActionExecutor::kInvalidTimerToken) {
                    internal::ActionExecutor::Instance().CancelTimer(prev);
                }
            }
        }
    } catch (...) {
        notify_error(std::current_exception());
    }
    return future;
}

template <typename ActionT>
std::shared_future<typename Client<ActionT>::WrappedResult>
Client<ActionT>::AsyncGetResult(
    std::shared_ptr<GoalHandle> goal_handle,
    typename GoalHandle::ResultCallback result_callback) {
    return StartResultPolling(runtime_, std::move(goal_handle),
                              std::move(result_callback));
}

template <typename ActionT>
std::shared_future<typename Client<ActionT>::WrappedResult>
Client<ActionT>::StartResultPolling(
    const std::shared_ptr<Runtime>& runtime,
    std::shared_ptr<GoalHandle> goal_handle,
    typename GoalHandle::ResultCallback result_callback) {
    if (!goal_handle || !runtime->get_result) {
        throw UnknownGoalHandleError();
    }
    const auto goal_id = goal_handle->GetGoalId();
    bool registered = false;
    {
        std::lock_guard<std::mutex> lock(runtime->mutex);
        const auto found = runtime->goal_handles.find(goal_id);
        if (found != runtime->goal_handles.end() &&
            found->second.lock() == goal_handle) {
            registered = true;
        }
    }

    if (!registered) {
        // Fast goals may already have completed and cleaned up their registry
        // slot before the user calls client->AsyncGetResult(handle).
        if (goal_handle->HasTerminalResult() &&
            goal_handle->BelongsTo(runtime)) {
            if (result_callback) {
                goal_handle->SetResultCallback(std::move(result_callback));
            }
            return goal_handle->AsyncGetResult();
        }
        throw UnknownGoalHandleError();
    }

    if (result_callback) {
        goal_handle->SetResultCallback(std::move(result_callback));
    }

    // SetResultAwareness returns the *previous* value. If already true,
    // another GetResult monitor is already active — return the shared future.
    if (goal_handle->SetResultAwareness(true)) {
        return goal_handle->AsyncGetResult();
    }

    // Event-driven deferred GetResult monitor (zero per-goal OS threads, zero
    // 100ms polling against deferred servers; graceful timer fallback for
    // legacy non-deferred servers).
    struct MonitorState : std::enable_shared_from_this<MonitorState> {
        std::shared_ptr<Runtime> runtime;
        std::shared_ptr<GoalHandle> goal_handle;
        GoalUUID goal_id{};
        std::mutex state_mutex;
        bool stopped{false};
        std::shared_ptr<internal::GetResultRequest> active_request;
        internal::ActionExecutor::TimerToken retry_token{
            internal::ActionExecutor::kInvalidTimerToken};

        void StopAndCleanup() {
            std::shared_ptr<internal::GetResultRequest> req_to_remove;
            internal::ActionExecutor::TimerToken token_to_cancel =
                internal::ActionExecutor::kInvalidTimerToken;
            {
                std::lock_guard<std::mutex> lk(state_mutex);
                if (stopped) {
                    return;
                }
                stopped = true;
                req_to_remove = std::move(active_request);
                token_to_cancel = retry_token;
                retry_token = internal::ActionExecutor::kInvalidTimerToken;
            }
            if (token_to_cancel !=
                internal::ActionExecutor::kInvalidTimerToken) {
                internal::ActionExecutor::Instance().CancelTimer(
                    token_to_cancel);
            }
            if (req_to_remove && runtime && runtime->get_result) {
                runtime->get_result->RemovePendingRequest(req_to_remove);
            }
            if (runtime) {
                std::lock_guard<std::mutex> lock(runtime->mutex);
                const auto found = runtime->goal_handles.find(goal_id);
                if (found != runtime->goal_handles.end() &&
                    found->second.lock() == goal_handle) {
                    runtime->goal_handles.erase(found);
                }
            }
        }

        void ScheduleRetry(std::chrono::milliseconds delay) {
            auto self = this->shared_from_this();
            std::lock_guard<std::mutex> lk(state_mutex);
            if (stopped || !goal_handle->IsResultAware() ||
                goal_handle->HasTerminalResult()) {
                return;
            }
            if (retry_token != internal::ActionExecutor::kInvalidTimerToken) {
                internal::ActionExecutor::Instance().CancelTimer(retry_token);
            }
            retry_token = internal::ActionExecutor::Instance().ScheduleAfter(
                delay, [self]() {
                    {
                        std::lock_guard<std::mutex> inner_lk(self->state_mutex);
                        self->retry_token =
                            internal::ActionExecutor::kInvalidTimerToken;
                        if (self->stopped) {
                            return;
                        }
                    }
                    self->SendRequest();
                });
        }

        void SendRequest() {
            if (!runtime || !runtime->get_result ||
                !goal_handle->IsResultAware() ||
                goal_handle->HasTerminalResult()) {
                StopAndCleanup();
                return;
            }

            auto request = std::make_shared<internal::GetResultRequest>();
            request->goal_id = goal_id;
            {
                std::lock_guard<std::mutex> lk(state_mutex);
                if (stopped) {
                    return;
                }
                active_request = request;
            }

            using ResultRespFuture = typename autolink::Client<
                internal::GetResultRequest,
                internal::GetResultResponse<ActionT>>::SharedFuture;

            auto self = this->shared_from_this();
            auto resp_future = runtime->get_result->AsyncSendRequest(
                request, [self, request](ResultRespFuture f) {
                    std::shared_ptr<internal::GetResultResponse<ActionT>>
                        response;
                    std::exception_ptr err;
                    try {
                        response = f.get();
                    } catch (...) {
                        err = std::current_exception();
                    }
                    internal::ActionExecutor::Instance().Post(
                        [self, request, response = std::move(response), err]() {
                            self->OnResponse(request, response, err);
                        });
                });

            if (!resp_future.valid()) {
                {
                    std::lock_guard<std::mutex> lk(state_mutex);
                    if (active_request == request) {
                        active_request.reset();
                    }
                }
                ScheduleRetry(std::chrono::milliseconds(50));
            }
        }

        void OnResponse(
            const std::shared_ptr<internal::GetResultRequest>& request,
            const std::shared_ptr<internal::GetResultResponse<ActionT>>&
                response,
            std::exception_ptr err) {
            {
                std::lock_guard<std::mutex> lk(state_mutex);
                if (stopped) {
                    return;
                }
                if (active_request == request) {
                    active_request.reset();
                }
            }
            if (!goal_handle->IsResultAware() ||
                goal_handle->HasTerminalResult()) {
                StopAndCleanup();
                return;
            }

            if (err) {
                AERROR << "Error in AsyncGetResult response";
                StopAndCleanup();
                goal_handle->Invalidate(UnawareGoalHandleError());
                return;
            }

            if (!response) {
                AWARN << "AsyncGetResult: received null response for goal ID: "
                      << ToString(goal_id);
                ScheduleRetry(std::chrono::milliseconds(50));
                return;
            }

            const GoalStatus response_status =
                static_cast<GoalStatus>(response->status);

            if (IsTerminalGoalStatus(response_status)) {
                WrappedResult wrapped_result;
                wrapped_result.goal_id = goal_id;
                wrapped_result.code = static_cast<ResultCode>(response_status);
                wrapped_result.result =
                    std::make_shared<Result>(response->result);

                // Set terminal result BEFORE StopAndCleanup() removes the goal
                // from runtime->goal_handles so a concurrent AsyncGetResult()
                // never sees (!registered && !HasTerminalResult()).
                try {
                    goal_handle->SetResult(wrapped_result);
                } catch (...) {
                    AERROR << "terminal delivery callback threw";
                }
                StopAndCleanup();
                return;
            }

            if (response_status == GoalStatus::UNKNOWN) {
                AWARN << "AsyncGetResult: goal unknown on server for goal ID: "
                      << ToString(goal_id);
                StopAndCleanup();
                goal_handle->Invalidate(UnawareGoalHandleError(
                    "Goal handle unknown on action server"));
                return;
            }

            // Legacy non-deferred server returned non-terminal status; retry
            // gently via shared timer without holding any thread.
            ScheduleRetry(std::chrono::milliseconds(50));
        }
    };

    auto monitor = std::make_shared<MonitorState>();
    monitor->runtime = runtime;
    monitor->goal_handle = goal_handle;
    monitor->goal_id = goal_id;

    // If the local handle is invalidated, released, or destroyed before
    // terminal delivery, immediately cancel any pending request and clean up.
    std::weak_ptr<MonitorState> weak_monitor = monitor;
    goal_handle->SetMonitorReleaseCallback([weak_monitor]() {
        if (auto m = weak_monitor.lock()) {
            m->StopAndCleanup();
        }
    });

    monitor->SendRequest();
    return goal_handle->AsyncGetResult();
}

template <typename ActionT>
std::shared_future<bool> Client<ActionT>::AsyncCancelGoal(
    std::shared_ptr<GoalHandle> goal_handle) {
    if (!goal_handle) {
        throw UnknownGoalHandleError();
    }
    return AsyncCancelGoalById(goal_handle->GetGoalId());
}

template <typename ActionT>
std::shared_future<bool> Client<ActionT>::AsyncCancelGoalById(
    const GoalUUID& goal_id) {
    return CancelById(runtime_, goal_id);
}

template <typename ActionT>
std::shared_future<bool> Client<ActionT>::CancelById(
    const std::shared_ptr<Runtime>& runtime, const GoalUUID& goal_id) {
    auto promise = std::make_shared<std::promise<bool>>();
    auto future = promise->get_future().share();
    auto request = std::make_shared<internal::CancelGoalRequest>();
    request->goal_id = goal_id;
    if (!runtime->cancel_goal) {
        throw std::runtime_error("cancel_goal transport unavailable");
    }

    struct CancelCallState {
        std::atomic<bool> settled{false};
        std::atomic<internal::ActionExecutor::TimerToken> timer_token{
            internal::ActionExecutor::kInvalidTimerToken};
    };
    auto call_state = std::make_shared<CancelCallState>();

    using CancelRespFuture =
        typename autolink::Client<internal::CancelGoalRequest,
                                  internal::CancelGoalResponse>::SharedFuture;

    auto response_future = runtime->cancel_goal->AsyncSendRequest(
        request, [promise, call_state](CancelRespFuture f) {
            if (call_state->settled.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            const auto token = call_state->timer_token.exchange(
                internal::ActionExecutor::kInvalidTimerToken,
                std::memory_order_acq_rel);
            if (token != internal::ActionExecutor::kInvalidTimerToken) {
                internal::ActionExecutor::Instance().CancelTimer(token);
            }
            try {
                const auto response = f.get();
                promise->set_value(response && response->goals_canceling > 0);
            } catch (...) {
                try {
                    promise->set_exception(std::current_exception());
                } catch (...) {
                }
            }
        });

    if (!response_future.valid()) {
        if (!call_state->settled.exchange(true, std::memory_order_acq_rel)) {
            try {
                promise->set_exception(std::make_exception_ptr(
                    std::runtime_error("invalid cancel future")));
            } catch (...) {
            }
        }
        return future;
    }

    if (!call_state->settled.load(std::memory_order_acquire)) {
        const auto token = internal::ActionExecutor::Instance().ScheduleAfter(
            std::chrono::seconds(10), [runtime, request, promise, call_state]() {
                if (call_state->settled.exchange(true,
                                                 std::memory_order_acq_rel)) {
                    return;
                }
                if (runtime->cancel_goal) {
                    runtime->cancel_goal->RemovePendingRequest(request);
                }
                try {
                    promise->set_exception(std::make_exception_ptr(
                        std::runtime_error(
                            "cancel acknowledgment timeout; remote state "
                            "unknown")));
                } catch (...) {
                }
            });
        call_state->timer_token.store(token, std::memory_order_release);
        if (call_state->settled.load(std::memory_order_acquire)) {
            const auto prev = call_state->timer_token.exchange(
                internal::ActionExecutor::kInvalidTimerToken,
                std::memory_order_acq_rel);
            if (prev != internal::ActionExecutor::kInvalidTimerToken) {
                internal::ActionExecutor::Instance().CancelTimer(prev);
            }
        }
    }

    return future;
}

template <typename ActionT>
std::shared_future<bool> Client<ActionT>::AsyncCancelAllGoals() {
    const auto runtime = runtime_;
    auto promise = std::make_shared<std::promise<bool>>();
    std::shared_future<bool> future(promise->get_future());

    if (!runtime->cancel_goal) {
        promise->set_value(false);
        return future;
    }

    auto request = std::make_shared<internal::CancelGoalRequest>();
    request->goal_id = GoalUUID{};

    struct CancelAllState {
        std::atomic<bool> settled{false};
        std::atomic<internal::ActionExecutor::TimerToken> timer_token{
            internal::ActionExecutor::kInvalidTimerToken};
    };
    auto call_state = std::make_shared<CancelAllState>();

    using CancelRespFuture =
        typename autolink::Client<internal::CancelGoalRequest,
                                  internal::CancelGoalResponse>::SharedFuture;

    auto response_future = runtime->cancel_goal->AsyncSendRequest(
        request, [promise, call_state](CancelRespFuture f) {
            if (call_state->settled.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            const auto token = call_state->timer_token.exchange(
                internal::ActionExecutor::kInvalidTimerToken,
                std::memory_order_acq_rel);
            if (token != internal::ActionExecutor::kInvalidTimerToken) {
                internal::ActionExecutor::Instance().CancelTimer(token);
            }
            try {
                auto response = f.get();
                promise->set_value(static_cast<bool>(response));
            } catch (const std::exception& e) {
                AERROR << "Error in AsyncCancelAllGoals response: " << e.what();
                try {
                    promise->set_value(false);
                } catch (...) {
                }
            }
        });

    if (!response_future.valid()) {
        if (!call_state->settled.exchange(true, std::memory_order_acq_rel)) {
            promise->set_value(false);
        }
        return future;
    }

    if (!call_state->settled.load(std::memory_order_acquire)) {
        const auto token = internal::ActionExecutor::Instance().ScheduleAfter(
            std::chrono::seconds(10), [runtime, request, promise, call_state]() {
                if (call_state->settled.exchange(true,
                                                 std::memory_order_acq_rel)) {
                    return;
                }
                if (runtime->cancel_goal) {
                    runtime->cancel_goal->RemovePendingRequest(request);
                }
                AERROR << "Error in AsyncCancelAllGoals response: cancel-all "
                          "acknowledgment timeout; remote state unknown";
                try {
                    promise->set_value(false);
                } catch (...) {
                }
            });
        call_state->timer_token.store(token, std::memory_order_release);
        if (call_state->settled.load(std::memory_order_acquire)) {
            const auto prev = call_state->timer_token.exchange(
                internal::ActionExecutor::kInvalidTimerToken,
                std::memory_order_acq_rel);
            if (prev != internal::ActionExecutor::kInvalidTimerToken) {
                internal::ActionExecutor::Instance().CancelTimer(prev);
            }
        }
    }

    return future;
}

template <typename ActionT>
bool Client<ActionT>::ActionServerIsReady() const {
    bool ready = send_goal_client_ && send_goal_client_->ServiceIsReady() &&
                 cancel_goal_client_ && cancel_goal_client_->ServiceIsReady() &&
                 get_result_client_ && get_result_client_->ServiceIsReady();
    ADEBUG << "ActionServerIsReady: send_goal="
           << (send_goal_client_ && send_goal_client_->ServiceIsReady())
           << ", cancel_goal="
           << (cancel_goal_client_ && cancel_goal_client_->ServiceIsReady())
           << ", get_result="
           << (get_result_client_ && get_result_client_->ServiceIsReady())
           << ", overall=" << ready;
    return ready;
}

template <typename ActionT>
bool Client<ActionT>::WaitForActionServerNanoseconds(
    std::chrono::nanoseconds time_out) {
    if (ActionServerIsReady()) {
        return true;
    }
    if (!send_goal_client_ || !cancel_goal_client_ || !get_result_client_) {
        return false;
    }

    auto* topology = service_discovery::TopologyManager::Instance();
    struct ReadySignal {
        std::mutex mutex;
        std::condition_variable wake;
    };
    const auto signal = std::make_shared<ReadySignal>();
    auto conn = topology->AddChangeListener(
        [signal](const service_discovery::ChangeMsg& /*msg*/) {
            // Lock mutex before notify_all to prevent lost wakeups between
            // ActionServerIsReady() check and cv.wait_until().
            std::lock_guard<std::mutex> lk(signal->mutex);
            signal->wake.notify_all();
        });
    struct ListenerGuard {
        service_discovery::TopologyManager* topology;
        service_discovery::TopologyManager::ChangeConnection conn;
        ~ListenerGuard() {
            topology->RemoveChangeListener(conn);
        }
    } guard{topology, conn};

    const bool forever = time_out.count() < 0;
    const auto deadline =
        std::chrono::steady_clock::now() +
        (forever ? std::chrono::hours(24 * 365) : time_out);
    std::unique_lock<std::mutex> lock(signal->mutex);
    while (forever || std::chrono::steady_clock::now() < deadline) {
        if (ActionServerIsReady()) {
            return true;
        }
        if (forever) {
            signal->wake.wait_for(lock, std::chrono::milliseconds(50));
        } else {
            signal->wake.wait_until(lock, deadline);
        }
    }
    return ActionServerIsReady();
}

template <typename ActionT>
void Client<ActionT>::HandleFeedback(
    const std::shared_ptr<Runtime>& runtime,
    const std::shared_ptr<internal::FeedbackMessage<ActionT>>& feedback_msg) {
    if (!feedback_msg) {
        AWARN << "HandleFeedback: received null feedback message";
        return;
    }

    const GoalUUID& goal_id = feedback_msg->goal_id;
    std::shared_ptr<GoalHandle> goal_handle;
    {
        std::lock_guard<std::mutex> lock(runtime->mutex);
        const auto found = runtime->goal_handles.find(goal_id);
        if (found == runtime->goal_handles.end()) {
            auto pit = runtime->pending_early_feedbacks.find(goal_id);
            if (pit != runtime->pending_early_feedbacks.end() &&
                pit->second.size() < 64) {
                pit->second.push_back(
                    std::make_shared<Feedback>(feedback_msg->feedback));
            }
            return;
        }
        goal_handle = found->second.lock();
        if (!goal_handle) {
            runtime->goal_handles.erase(found);
            return;
        }
    }

    auto feedback = std::make_shared<Feedback>(feedback_msg->feedback);
    try {
        goal_handle->CallFeedbackCallback(goal_handle, std::move(feedback));
    } catch (...) {
        AERROR << "action feedback callback threw";
    }
}

template <typename ActionT>
void Client<ActionT>::HandleStatus(
    const std::shared_ptr<Runtime>& runtime,
    const std::shared_ptr<internal::StatusMessage>& status_msg) {
    if (!status_msg) {
        return;
    }

    std::vector<std::pair<std::shared_ptr<GoalHandle>, int8_t>> updates;
    {
        std::lock_guard<std::mutex> lock(runtime->mutex);
        updates.reserve(status_msg->status_list.size());
        for (const auto& status_info : status_msg->status_list) {
            const auto found = runtime->goal_handles.find(status_info.goal_id);
            if (found == runtime->goal_handles.end()) {
                continue;
            }
            if (auto handle = found->second.lock()) {
                updates.emplace_back(std::move(handle), status_info.status);
            } else {
                runtime->goal_handles.erase(found);
            }
        }
    }
    for (const auto& update : updates) {
        update.first->SetStatus(update.second);
    }
}

}  // namespace action
}  // namespace autolink
