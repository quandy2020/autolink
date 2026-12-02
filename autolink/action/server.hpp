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

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "autolink/action/internal_executor.hpp"
#include "autolink/action/internal_types.hpp"
#include "autolink/action/server_goal_handle.hpp"
#include "autolink/action/types.hpp"
#include "autolink/common/log.hpp"
#include "autolink/common/macros.hpp"
#include "autolink/node/node.hpp"
#include "autolink/node/writer.hpp"
#include "autolink/service/service.hpp"
#include "autolink/time/time.hpp"
#include "autolink/transport/message/message_info.hpp"

namespace autolink {
namespace action {

/**
 * @class Server
 * @brief Action server implementation aligned with ROS 2 action semantics.
 *
 * Key properties:
 * - Event-driven deferred GetResult responses (zero client polling while active).
 * - Safe shared State lifetime so surviving ServerGoalHandle instances never
 *   dereference a destroyed Server.
 * - ROS 2 goal state machine (ACCEPT_AND_EXECUTE vs ACCEPT_AND_DEFER, full
 *   CancelGoalErrorCode reporting, terminal status broadcast in /status).
 * - Bounded result cache with configurable result_timeout TTL (default 15m).
 * - Pooled accepted-callback dispatch (no per-goal detached OS threads).
 *
 * @tparam ActionT The action type, which should have Goal, Feedback, and
 * Result types defined.
 */
template <typename ActionT>
class Server
{
public:
    using Goal = typename ActionT::Goal;
    using Feedback = typename ActionT::Feedback;
    using Result = typename ActionT::Result;
    using GoalHandle = ServerGoalHandle<ActionT>;

    /// Signature of a callback that accepts or rejects goal requests.
    using GoalCallback = std::function<GoalResponse(
        const GoalUUID&, std::shared_ptr<const Goal>)>;

    /// Signature of a callback that accepts or rejects requests to cancel a
    /// goal.
    using CancelCallback =
        std::function<CancelResponse(std::shared_ptr<GoalHandle>)>;

    /// Signature of a callback that is used to notify when the goal has been
    /// accepted.
    using AcceptedCallback = std::function<void(std::shared_ptr<GoalHandle>)>;

    /**
     * @brief Defines shared_ptr and weak_ptr for Server.
     */
    AUTOLINK_SHARED_PTR_DEFINITIONS(Server)

    /**
     * @brief Construct a new Server object.
     *
     * @param node The node to create the server on.
     * @param action_name The name of the action.
     * @param handle_goal Callback to decide if a goal should be accepted.
     * @param handle_cancel Callback to decide if a goal should be canceled.
     * @param handle_accepted Callback called when a goal is accepted.
     * @param options Optional server configuration (result TTL, cache cap).
     */
    Server(std::shared_ptr<Node> node, const std::string& action_name,
           GoalCallback handle_goal, CancelCallback handle_cancel,
           AcceptedCallback handle_accepted,
           const ServerOptions& options = ServerOptions())
        : node_(std::move(node)),
          action_name_(action_name),
          handle_goal_(std::move(handle_goal)),
          handle_cancel_(std::move(handle_cancel)),
          handle_accepted_(std::move(handle_accepted)),
          state_(std::make_shared<State>(options)) {
        Init();
    }

    virtual ~Server() {
        // Stop accepting new requests first.
        if (send_goal_service_) {
            send_goal_service_->destroy();
        }
        if (cancel_goal_service_) {
            cancel_goal_service_->destroy();
        }
        if (get_result_service_) {
            get_result_service_->destroy();
        }

        // Detach shared state so any surviving ServerGoalHandle safely no-ops.
        if (state_) {
            {
                std::lock_guard<std::mutex> lock(state_->mutex);
                state_->stopping = true;
                state_->pending_result_requests.clear();
            }
            {
                std::lock_guard<std::mutex> io_lock(state_->io_mutex);
                state_->get_result_service.reset();
                state_->feedback_writer.reset();
                state_->status_writer.reset();
            }
        }
    }

    bool HasFeedbackSubscriber() {
        auto writer = GetFeedbackWriter(state_);
        return writer && writer->HasReader();
    }

private:
    struct StoredResult {
        std::shared_ptr<Result> result;
        GoalStatus status{GoalStatus::UNKNOWN};
        std::chrono::steady_clock::time_point completed_at{};
    };

    struct State {
        explicit State(const ServerOptions& opts) : options(opts) {}

        ServerOptions options;
        std::mutex mutex;
        bool stopping{false};
        std::unordered_map<GoalUUID, std::weak_ptr<GoalHandle>, GoalUUIDHash>
            goal_handles;
        std::unordered_map<GoalUUID, StoredResult, GoalUUIDHash> results;
        std::deque<std::pair<GoalUUID, std::chrono::steady_clock::time_point>>
            result_order;
        std::unordered_map<GoalUUID, std::vector<transport::MessageInfo>,
                           GoalUUIDHash>
            pending_result_requests;

        std::mutex io_mutex;
        std::shared_ptr<Service<internal::GetResultRequest,
                                internal::GetResultResponse<ActionT>>>
            get_result_service;
        std::shared_ptr<Writer<internal::FeedbackMessage<ActionT>>>
            feedback_writer;
        std::shared_ptr<Writer<internal::StatusMessage>> status_writer;
    };

    void Init();

    // Service callbacks
    void HandleSendGoal(
        const std::shared_ptr<internal::SendGoalRequest<ActionT>>& request,
        std::shared_ptr<internal::SendGoalResponse>& response);

    void HandleCancelGoal(
        const std::shared_ptr<internal::CancelGoalRequest>& request,
        std::shared_ptr<internal::CancelGoalResponse>& response);

    void HandleGetResultDeferred(
        const std::shared_ptr<internal::GetResultRequest>& request,
        const transport::MessageInfo& request_header);

    // Static helpers operating purely on shared State (safe even after ~Server).
    static void CleanupExpiredResultsLocked(
        State& state, std::chrono::steady_clock::time_point now);
    static void OnTerminalState(const std::shared_ptr<State>& state,
                                const GoalUUID& uuid, GoalStatus final_status,
                                std::shared_ptr<Result> result);
    static void OnExecuting(const std::shared_ptr<State>& state,
                            const GoalUUID& uuid);
    static void PublishFeedback(const std::shared_ptr<State>& state,
                                const GoalUUID& uuid,
                                std::shared_ptr<Feedback> feedback);
    static void PublishStatus(const std::shared_ptr<State>& state);

    static std::shared_ptr<
        Service<internal::GetResultRequest,
                internal::GetResultResponse<ActionT>>>
    GetResultService(const std::shared_ptr<State>& state) {
        if (!state) {
            return nullptr;
        }
        std::lock_guard<std::mutex> io_lock(state->io_mutex);
        return state->get_result_service;
    }

    static std::shared_ptr<Writer<internal::FeedbackMessage<ActionT>>>
    GetFeedbackWriter(const std::shared_ptr<State>& state) {
        if (!state) {
            return nullptr;
        }
        std::lock_guard<std::mutex> io_lock(state->io_mutex);
        return state->feedback_writer;
    }

    static std::shared_ptr<Writer<internal::StatusMessage>> GetStatusWriter(
        const std::shared_ptr<State>& state) {
        if (!state) {
            return nullptr;
        }
        std::lock_guard<std::mutex> io_lock(state->io_mutex);
        return state->status_writer;
    }

    std::shared_ptr<Node> node_;
    std::string action_name_;

    GoalCallback handle_goal_;
    CancelCallback handle_cancel_;
    AcceptedCallback handle_accepted_;

    std::shared_ptr<State> state_;

    // Services
    std::shared_ptr<
        Service<internal::SendGoalRequest<ActionT>, internal::SendGoalResponse>>
        send_goal_service_;
    std::shared_ptr<
        Service<internal::CancelGoalRequest, internal::CancelGoalResponse>>
        cancel_goal_service_;
    std::shared_ptr<Service<internal::GetResultRequest,
                            internal::GetResultResponse<ActionT>>>
        get_result_service_;
};

template <typename ActionT>
void Server<ActionT>::Init() {
    // Create feedback and status writers before advertising services so early
    // accepted goals can publish immediately.
    auto feedback_writer =
        node_->CreateWriter<internal::FeedbackMessage<ActionT>>(
            action_name_ + "/feedback");
    if (!feedback_writer) {
        AERROR << "Server::Init: Failed to create feedback writer";
    }

    auto status_writer =
        node_->CreateWriter<internal::StatusMessage>(action_name_ + "/status");
    if (!status_writer) {
        AERROR << "Server::Init: Failed to create status writer";
    }

    {
        std::lock_guard<std::mutex> io_lock(state_->io_mutex);
        state_->feedback_writer = std::move(feedback_writer);
        state_->status_writer = std::move(status_writer);
    }

    // Create SendGoal service
    send_goal_service_ = node_->CreateService<
        internal::SendGoalRequest<ActionT>, internal::SendGoalResponse>(
        action_name_ + "/send_goal",
        [this](const std::shared_ptr<internal::SendGoalRequest<ActionT>>& req,
               std::shared_ptr<internal::SendGoalResponse>& res) {
            this->HandleSendGoal(req, res);
        });

    if (!send_goal_service_) {
        AERROR << "Server::Init: failed to create send_goal service";
        return;
    }

    // Create CancelGoal service
    cancel_goal_service_ = node_->CreateService<internal::CancelGoalRequest,
                                                internal::CancelGoalResponse>(
        action_name_ + "/cancel_goal",
        [this](const std::shared_ptr<internal::CancelGoalRequest>& req,
               std::shared_ptr<internal::CancelGoalResponse>& res) {
            this->HandleCancelGoal(req, res);
        });

    if (!cancel_goal_service_) {
        AERROR << "Server::Init: failed to create cancel_goal service";
        return;
    }

    // Create deferred GetResult service (ROS 2 event-driven pattern)
    get_result_service_ = node_->CreateDeferredService<
        internal::GetResultRequest, internal::GetResultResponse<ActionT>>(
        action_name_ + "/get_result",
        [this](const std::shared_ptr<internal::GetResultRequest>& req,
               const transport::MessageInfo& info) {
            this->HandleGetResultDeferred(req, info);
        });

    if (!get_result_service_) {
        AERROR << "Server::Init: failed to create get_result service";
        return;
    }

    {
        std::lock_guard<std::mutex> io_lock(state_->io_mutex);
        state_->get_result_service = get_result_service_;
    }
}

template <typename ActionT>
void Server<ActionT>::CleanupExpiredResultsLocked(
    State& state, std::chrono::steady_clock::time_point now) {
    const auto ttl = state.options.result_timeout;
    const bool enforce_ttl = ttl > std::chrono::nanoseconds::zero();
    const std::size_t max_entries = state.options.max_stored_results;

    while (!state.result_order.empty()) {
        const auto& front = state.result_order.front();
        const bool expired = enforce_ttl && ((now - front.second) >= ttl);
        const bool over_cap =
            max_entries > 0 && state.results.size() > max_entries;
        if (!expired && !over_cap) {
            break;
        }
        auto it = state.results.find(front.first);
        if (it != state.results.end() && it->second.completed_at == front.second) {
            state.results.erase(it);
        }
        state.result_order.pop_front();
    }
}

template <typename ActionT>
void Server<ActionT>::HandleSendGoal(
    const std::shared_ptr<internal::SendGoalRequest<ActionT>>& request,
    std::shared_ptr<internal::SendGoalResponse>& response) {
    if (!request || !response) {
        AERROR << "Server::HandleSendGoal: Invalid request or response";
        return;
    }

    const GoalUUID goal_id = request->goal_id;
    const auto now = std::chrono::steady_clock::now();

    // Deduplicate: transport may deliver the same SendGoal request more than
    // once. Do not re-accept or re-run handle_accepted_ for a known goal UUID.
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        CleanupExpiredResultsLocked(*state_, now);
        if (state_->results.find(goal_id) != state_->results.end()) {
            response->accepted = true;
            response->stamp = Time::Now().ToNanosecond();
            return;
        }
        auto it = state_->goal_handles.find(goal_id);
        if (it != state_->goal_handles.end()) {
            if (it->second.lock()) {
                response->accepted = true;
                response->stamp = Time::Now().ToNanosecond();
                return;
            }
            state_->goal_handles.erase(it);
        }
    }

    auto goal = std::make_shared<const Goal>(request->goal);

    GoalResponse goal_response = GoalResponse::REJECT;
    if (handle_goal_) {
        goal_response = handle_goal_(goal_id, goal);
    }

    const bool accepted = (goal_response == GoalResponse::ACCEPT_AND_EXECUTE ||
                           goal_response == GoalResponse::ACCEPT_AND_DEFER);
    response->accepted = accepted;
    response->stamp = Time::Now().ToNanosecond();

    if (!accepted) {
        return;
    }

    // ROS 2 semantics: ACCEPT_AND_EXECUTE begins in EXECUTING; ACCEPT_AND_DEFER
    // begins in ACCEPTED until handle->Execute() is called.
    const GoalStatus initial_status =
        (goal_response == GoalResponse::ACCEPT_AND_EXECUTE)
            ? GoalStatus::EXECUTING
            : GoalStatus::ACCEPTED;

    std::weak_ptr<State> weak_state = state_;
    auto on_terminal = [weak_state](const GoalUUID& id, GoalStatus final_status,
                                    std::shared_ptr<Result> result) {
        if (auto s = weak_state.lock()) {
            Server<ActionT>::OnTerminalState(s, id, final_status,
                                             std::move(result));
        }
    };
    auto on_exec = [weak_state](const GoalUUID& id) {
        if (auto s = weak_state.lock()) {
            Server<ActionT>::OnExecuting(s, id);
        }
    };
    auto pub_feedback = [weak_state, goal_id](std::shared_ptr<Feedback> fb) {
        if (auto s = weak_state.lock()) {
            Server<ActionT>::PublishFeedback(s, goal_id, std::move(fb));
        }
    };

    auto goal_handle = std::make_shared<GoalHandle>(
        goal_id, std::move(goal), initial_status, std::move(on_terminal),
        std::move(on_exec), std::move(pub_feedback));

    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->goal_handles[goal_id] = goal_handle;
    }

    // Dispatch accepted callback onto the shared action executor so
    // HandleRequest can send the SendGoalResponse immediately without
    // spawning a per-goal detached OS thread.
    if (handle_accepted_) {
        auto accepted_cb = handle_accepted_;
        internal::ActionExecutor::Instance().Post(
            [accepted_cb = std::move(accepted_cb),
             goal_handle = std::move(goal_handle)]() {
                accepted_cb(goal_handle);
            });
    }

    PublishStatus(state_);
}

template <typename ActionT>
void Server<ActionT>::HandleCancelGoal(
    const std::shared_ptr<internal::CancelGoalRequest>& request,
    std::shared_ptr<internal::CancelGoalResponse>& response) {
    if (!request || !response) {
        AERROR << "Invalid request or response in HandleCancelGoal";
        return;
    }

    const GoalUUID goal_id = request->goal_id;
    const auto now = std::chrono::steady_clock::now();

    if (IsZeroGoalUUID(goal_id)) {
        // Snapshot active handles outside the lock before invoking user
        // handle_cancel_ callbacks (prevents lock-inversion deadlocks).
        std::vector<std::shared_ptr<GoalHandle>> active_handles;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            CleanupExpiredResultsLocked(*state_, now);
            active_handles.reserve(state_->goal_handles.size());
            for (auto it = state_->goal_handles.begin();
                 it != state_->goal_handles.end();) {
                if (auto handle = it->second.lock()) {
                    active_handles.push_back(std::move(handle));
                    ++it;
                } else {
                    it = state_->goal_handles.erase(it);
                }
            }
        }

        int32_t attempted = 0;
        int32_t goals_canceling = 0;
        for (const auto& handle : active_handles) {
            if (!handle->IsActive()) {
                continue;
            }
            ++attempted;
            const CancelResponse decision =
                handle_cancel_ ? handle_cancel_(handle)
                               : CancelResponse::REJECT;
            if (decision == CancelResponse::ACCEPT &&
                (handle->NotifyCancelRequestAccepted() ||
                 handle->IsCanceling())) {
                ++goals_canceling;
                response->canceling_goal_ids.push_back(handle->GetGoalId());
            }
        }

        response->goals_canceling = goals_canceling;
        response->return_code = static_cast<int8_t>(
            (attempted > 0 && goals_canceling == 0)
                ? CancelGoalErrorCode::ERROR_REJECTED
                : CancelGoalErrorCode::ERROR_NONE);
        if (goals_canceling > 0) {
            PublishStatus(state_);
        }
        return;
    }

    // Specific goal cancellation — return ROS 2 error codes accurately.
    std::shared_ptr<GoalHandle> target_handle;
    bool already_terminated = false;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        CleanupExpiredResultsLocked(*state_, now);
        auto hit = state_->goal_handles.find(goal_id);
        if (hit != state_->goal_handles.end()) {
            target_handle = hit->second.lock();
            if (!target_handle) {
                state_->goal_handles.erase(hit);
            }
        }
        if (!target_handle &&
            state_->results.find(goal_id) != state_->results.end()) {
            already_terminated = true;
        }
    }

    if (!target_handle) {
        response->goals_canceling = 0;
        response->return_code = static_cast<int8_t>(
            already_terminated ? CancelGoalErrorCode::ERROR_GOAL_TERMINATED
                               : CancelGoalErrorCode::ERROR_UNKNOWN_GOAL_ID);
        return;
    }

    if (!target_handle->IsActive()) {
        response->goals_canceling = 0;
        response->return_code =
            static_cast<int8_t>(CancelGoalErrorCode::ERROR_GOAL_TERMINATED);
        return;
    }

    const CancelResponse decision =
        handle_cancel_ ? handle_cancel_(target_handle)
                       : CancelResponse::REJECT;
    if (decision != CancelResponse::ACCEPT) {
        response->goals_canceling = 0;
        response->return_code =
            static_cast<int8_t>(CancelGoalErrorCode::ERROR_REJECTED);
        return;
    }

    if (target_handle->NotifyCancelRequestAccepted() ||
        target_handle->IsCanceling()) {
        response->goals_canceling = 1;
        response->canceling_goal_ids.push_back(target_handle->GetGoalId());
        response->return_code =
            static_cast<int8_t>(CancelGoalErrorCode::ERROR_NONE);
        PublishStatus(state_);
    } else {
        response->goals_canceling = 0;
        response->return_code =
            static_cast<int8_t>(CancelGoalErrorCode::ERROR_GOAL_TERMINATED);
    }
}

template <typename ActionT>
void Server<ActionT>::HandleGetResultDeferred(
    const std::shared_ptr<internal::GetResultRequest>& request,
    const transport::MessageInfo& request_header) {
    if (!request) {
        AERROR << "Invalid request in HandleGetResultDeferred";
        return;
    }

    const GoalUUID goal_id = request->goal_id;
    const auto now = std::chrono::steady_clock::now();
    std::shared_ptr<internal::GetResultResponse<ActionT>> immediate_response;

    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->stopping) {
            return;
        }
        CleanupExpiredResultsLocked(*state_, now);

        // 1. Already completed — reply immediately.
        auto rit = state_->results.find(goal_id);
        if (rit != state_->results.end()) {
            immediate_response =
                std::make_shared<internal::GetResultResponse<ActionT>>();
            immediate_response->status =
                static_cast<int8_t>(rit->second.status);
            if (rit->second.result) {
                immediate_response->result = *rit->second.result;
            }
        } else {
            // 2. Active goal — defer response until OnTerminalState fires.
            auto hit = state_->goal_handles.find(goal_id);
            if (hit != state_->goal_handles.end() && hit->second.lock()) {
                state_->pending_result_requests[goal_id].push_back(
                    request_header);
                return;
            }
            if (hit != state_->goal_handles.end()) {
                state_->goal_handles.erase(hit);
            }
            // 3. Unknown goal — reply immediately with UNKNOWN.
            immediate_response =
                std::make_shared<internal::GetResultResponse<ActionT>>();
            immediate_response->status =
                static_cast<int8_t>(GoalStatus::UNKNOWN);
        }
    }

    if (immediate_response) {
        if (auto svc = GetResultService(state_)) {
            svc->SendDeferredResponse(request_header, immediate_response);
        }
    }
}

template <typename ActionT>
void Server<ActionT>::OnTerminalState(const std::shared_ptr<State>& state,
                                      const GoalUUID& uuid,
                                      GoalStatus final_status,
                                      std::shared_ptr<Result> result) {
    if (!state) {
        return;
    }
    if (!result) {
        result = std::make_shared<Result>();
    }

    const auto now = std::chrono::steady_clock::now();
    std::vector<transport::MessageInfo> waiters;
    bool stopping = false;

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        stopping = state->stopping;
        state->goal_handles.erase(uuid);

        StoredResult stored;
        stored.result = result;
        stored.status = final_status;
        stored.completed_at = now;
        state->results[uuid] = std::move(stored);
        state->result_order.emplace_back(uuid, now);
        CleanupExpiredResultsLocked(*state, now);

        auto pit = state->pending_result_requests.find(uuid);
        if (pit != state->pending_result_requests.end()) {
            waiters = std::move(pit->second);
            state->pending_result_requests.erase(pit);
        }
    }

    if (stopping) {
        return;
    }

    // Wake all deferred GetResult callers immediately (zero polling latency).
    if (!waiters.empty()) {
        if (auto svc = GetResultService(state)) {
            auto response =
                std::make_shared<internal::GetResultResponse<ActionT>>();
            response->status = static_cast<int8_t>(final_status);
            response->result = *result;
            for (const auto& header : waiters) {
                svc->SendDeferredResponse(header, response);
            }
        }
    }

    PublishStatus(state);
}

template <typename ActionT>
void Server<ActionT>::OnExecuting(const std::shared_ptr<State>& state,
                                  const GoalUUID& /*uuid*/) {
    PublishStatus(state);
}

template <typename ActionT>
void Server<ActionT>::PublishFeedback(const std::shared_ptr<State>& state,
                                      const GoalUUID& uuid,
                                      std::shared_ptr<Feedback> feedback) {
    auto writer = GetFeedbackWriter(state);
    if (!writer || !feedback) {
        return;
    }

    auto feedback_msg = std::make_shared<internal::FeedbackMessage<ActionT>>();
    feedback_msg->goal_id = uuid;
    feedback_msg->feedback = *feedback;

    if (!writer->Write(feedback_msg)) {
        AWARN << "PublishFeedback: failed to write feedback message for goal "
                 "ID: "
              << ToString(uuid);
    }
}

template <typename ActionT>
void Server<ActionT>::PublishStatus(const std::shared_ptr<State>& state) {
    auto writer = GetStatusWriter(state);
    if (!writer) {
        return;
    }

    auto status_msg = std::make_shared<internal::StatusMessage>();
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->stopping) {
            return;
        }
        CleanupExpiredResultsLocked(*state, now);

        status_msg->status_list.reserve(
            state->goal_handles.size() +
            std::min(state->results.size(),
                     state->options.max_status_terminal_entries));

        // 1. All active goals.
        for (auto it = state->goal_handles.begin();
             it != state->goal_handles.end();) {
            if (auto handle = it->second.lock()) {
                internal::GoalStatusInfo info;
                info.goal_id = it->first;
                info.status = static_cast<int8_t>(handle->GetStatus());
                status_msg->status_list.push_back(info);
                ++it;
            } else {
                it = state->goal_handles.erase(it);
            }
        }

        // 2. Recent terminal goals (aligns with ROS 2 GoalStatusArray).
        const std::size_t max_term = state->options.max_status_terminal_entries;
        std::size_t added_term = 0;
        for (auto rit = state->result_order.rbegin();
             rit != state->result_order.rend() && added_term < max_term;
             ++rit) {
            auto found = state->results.find(rit->first);
            if (found != state->results.end() &&
                found->second.completed_at == rit->second) {
                internal::GoalStatusInfo info;
                info.goal_id = rit->first;
                info.status = static_cast<int8_t>(found->second.status);
                status_msg->status_list.push_back(info);
                ++added_term;
            }
        }
    }

    writer->Write(status_msg);
}

}  // namespace action
}  // namespace autolink
