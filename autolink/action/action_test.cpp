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

#include "autolink/action/action.hpp"
#include "autolink/action/simple_action_server.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "autolink/autolink.hpp"
#include "autolink/init.hpp"
#include "autolink/proto/unit_test.pb.h"
#include "gtest/gtest.h"

namespace autolink {
namespace action {
namespace {

struct TestAction {
    using Goal = autolink::proto::Chatter;
    using Feedback = autolink::proto::Chatter;
    using Result = autolink::proto::Chatter;
};

using ServerHandle = ServerGoalHandle<TestAction>;
using ClientHandle = ClientGoalHandle<TestAction>;

// Verify ByteSizeLong(), SerializeToArray(), SerializeToString(), and
// ParseFromArray() match ToProto() byte-for-byte.
template <typename EnvelopeT>
void ExpectWireExact(const EnvelopeT& msg) {
    const auto proto_msg = msg.ToProto();
    const std::size_t expected_size = proto_msg.ByteSizeLong();
    EXPECT_EQ(msg.ByteSizeLong(), expected_size);
    EXPECT_EQ(msg.ByteSize(), static_cast<int>(expected_size));

    std::string proto_bytes;
    ASSERT_TRUE(proto_msg.SerializeToString(&proto_bytes));
    EXPECT_EQ(proto_bytes.size(), expected_size);

    std::string str_bytes;
    ASSERT_TRUE(msg.SerializeToString(&str_bytes));
    EXPECT_EQ(str_bytes, proto_bytes);

    std::vector<char> buf(expected_size);
    ASSERT_TRUE(msg.SerializeToArray(buf.empty() ? nullptr : buf.data(),
                                     static_cast<int>(buf.size())));
    EXPECT_EQ(std::string(buf.data(), buf.size()), proto_bytes);

    EnvelopeT decoded;
    ASSERT_TRUE(decoded.ParseFromArray(buf.empty() ? nullptr : buf.data(),
                                       static_cast<int>(buf.size())));
    std::string reencoded;
    ASSERT_TRUE(decoded.SerializeToString(&reencoded));
    EXPECT_EQ(reencoded, proto_bytes);
}

TEST(ActionTypesTest, ConcurrentUuidGenerationAndFormatting) {
    constexpr int kThreads = 8;
    constexpr int kPerThread = 1000;

    std::vector<std::vector<GoalUUID>> per_thread(kThreads);
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            per_thread[t].reserve(kPerThread);
            for (int i = 0; i < kPerThread; ++i) {
                per_thread[t].push_back(GenerateGoalUUID());
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }

    std::unordered_set<GoalUUID, GoalUUIDHash> unique_ids;
    unique_ids.reserve(kThreads * kPerThread);
    for (const auto& vec : per_thread) {
        for (const auto& id : vec) {
            EXPECT_TRUE(IsValidGoalUUID(id));
            EXPECT_FALSE(IsZeroGoalUUID(id));
            // RFC 4122 version 4 and variant 10
            EXPECT_EQ(id[6] & 0xF0, 0x40);
            EXPECT_EQ(id[8] & 0xC0, 0x80);
            EXPECT_TRUE(unique_ids.insert(id).second);
        }
    }

    GoalUUID sample{};
    for (size_t i = 0; i < UUID_SIZE; ++i) {
        sample[i] = static_cast<uint8_t>(i * 17);
    }
    const std::string formatted = ToString(sample);
    EXPECT_EQ(formatted.size(), 36u);
    EXPECT_EQ(formatted, "00112233-4455-6677-8899-aabbccddeeff");
}

TEST(ActionSerializationTest, EnvelopesMatchProtoWireFormat) {
    // SendGoalRequest: empty, small, and large (>16KB multi-byte varint) payloads.
    for (std::size_t payload_len : {std::size_t{0}, std::size_t{32},
                                    std::size_t{300}, std::size_t{20000}}) {
        internal::SendGoalRequest<TestAction> req;
        req.goal_id = GenerateGoalUUID();
        if (payload_len > 0) {
            req.goal.set_seq(42);
            req.goal.set_content(std::string(payload_len, 'x'));
        }
        ExpectWireExact(req);
    }

    // SendGoalResponse: accepted/rejected and zero/positive/negative timestamps.
    for (bool acc : {false, true}) {
        for (int64_t stamp : {int64_t{0}, int64_t{1234567890123456789LL},
                              int64_t{-5000000001LL}}) {
            internal::SendGoalResponse res;
            res.accepted = acc;
            res.stamp = stamp;
            ExpectWireExact(res);
        }
    }

    // CancelGoalRequest
    {
        internal::CancelGoalRequest req;
        req.goal_id = GenerateGoalUUID();
        ExpectWireExact(req);
    }

    // CancelGoalResponse with all ROS 2 error codes and multiple UUIDs.
    for (auto code : {CancelGoalErrorCode::ERROR_NONE,
                      CancelGoalErrorCode::ERROR_REJECTED,
                      CancelGoalErrorCode::ERROR_UNKNOWN_GOAL_ID,
                      CancelGoalErrorCode::ERROR_GOAL_TERMINATED}) {
        internal::CancelGoalResponse res;
        res.return_code = static_cast<int8_t>(code);
        if (code == CancelGoalErrorCode::ERROR_NONE) {
            res.canceling_goal_ids.push_back(GenerateGoalUUID());
            res.canceling_goal_ids.push_back(GenerateGoalUUID());
            res.goals_canceling = 2;
        }
        ExpectWireExact(res);
    }

    // GetResultRequest
    {
        internal::GetResultRequest req;
        req.goal_id = GenerateGoalUUID();
        ExpectWireExact(req);
    }

    // GetResultResponse
    for (auto st : {GoalStatus::UNKNOWN, GoalStatus::SUCCEEDED,
                    GoalStatus::CANCELED, GoalStatus::ABORTED}) {
        internal::GetResultResponse<TestAction> res;
        res.status = static_cast<int8_t>(st);
        res.result.set_seq(99);
        res.result.set_content("done");
        ExpectWireExact(res);
    }

    // FeedbackMessage (including empty payload)
    for (std::size_t payload_len : {std::size_t{0}, std::size_t{256}}) {
        internal::FeedbackMessage<TestAction> fb;
        fb.goal_id = GenerateGoalUUID();
        if (payload_len > 0) {
            fb.feedback.set_seq(7);
            fb.feedback.set_content(std::string(payload_len, 'f'));
        }
        ExpectWireExact(fb);
    }

    // StatusMessage binary zero-alloc round-trip
    for (std::size_t count : {std::size_t{0}, std::size_t{1}, std::size_t{25}}) {
        internal::StatusMessage sm;
        for (std::size_t i = 0; i < count; ++i) {
            internal::GoalStatusInfo info;
            info.goal_id = GenerateGoalUUID();
            info.status = static_cast<int8_t>(i % 7);
            sm.status_list.push_back(info);
        }
        const std::size_t expected_size =
            internal::StatusMessage::WireSizeForCount(count);
        EXPECT_EQ(sm.ByteSizeLong(), expected_size);

        std::vector<char> buf(expected_size);
        ASSERT_TRUE(sm.SerializeToArray(buf.data(), static_cast<int>(buf.size())));
        internal::StatusMessage decoded;
        ASSERT_TRUE(decoded.ParseFromArray(buf.data(), static_cast<int>(buf.size())));
        ASSERT_EQ(decoded.status_list.size(), count);
        for (std::size_t i = 0; i < count; ++i) {
            EXPECT_EQ(decoded.status_list[i].goal_id, sm.status_list[i].goal_id);
            EXPECT_EQ(decoded.status_list[i].status, sm.status_list[i].status);
        }
    }
}

TEST(ActionStateMachineTest, Ros2GoalHandleTransitions) {
    // 1. ACCEPT_AND_EXECUTE starts in EXECUTING; Execute() is idempotent.
    GoalStatus recorded_status = GoalStatus::UNKNOWN;
    auto handle1 = std::make_shared<ServerHandle>(
        GenerateGoalUUID(), std::make_shared<TestAction::Goal>(),
        GoalStatus::EXECUTING,
        [&](const GoalUUID&, GoalStatus st, std::shared_ptr<TestAction::Result>) {
            recorded_status = st;
        },
        nullptr, nullptr);
    EXPECT_EQ(handle1->GetStatus(), GoalStatus::EXECUTING);
    handle1->Execute();  // idempotent
    EXPECT_EQ(handle1->GetStatus(), GoalStatus::EXECUTING);

    // 2. CANCELING allows feedback and SUCCEEDED (ROS 2 spec).
    int feedback_count = 0;
    auto handle2 = std::make_shared<ServerHandle>(
        GenerateGoalUUID(), std::make_shared<TestAction::Goal>(),
        GoalStatus::EXECUTING,
        [&](const GoalUUID&, GoalStatus st, std::shared_ptr<TestAction::Result>) {
            recorded_status = st;
        },
        nullptr,
        [&](std::shared_ptr<TestAction::Feedback>) { ++feedback_count; });
    EXPECT_TRUE(handle2->NotifyCancelRequestAccepted());
    EXPECT_EQ(handle2->GetStatus(), GoalStatus::CANCELING);
    handle2->PublishFeedback(std::make_shared<TestAction::Feedback>());
    EXPECT_EQ(feedback_count, 1);
    handle2->Succeed(std::make_shared<TestAction::Result>());
    EXPECT_EQ(handle2->GetStatus(), GoalStatus::SUCCEEDED);
    EXPECT_EQ(recorded_status, GoalStatus::SUCCEEDED);

    // 3. ACCEPTED -> ABORTED is allowed (ROS 2 spec & SimpleActionServer pending abort).
    recorded_status = GoalStatus::UNKNOWN;
    auto handle3 = std::make_shared<ServerHandle>(
        GenerateGoalUUID(), std::make_shared<TestAction::Goal>(),
        GoalStatus::ACCEPTED,
        [&](const GoalUUID&, GoalStatus st, std::shared_ptr<TestAction::Result>) {
            recorded_status = st;
        },
        nullptr, nullptr);
    handle3->Abort(nullptr);  // null result must be defaulted safely
    EXPECT_EQ(handle3->GetStatus(), GoalStatus::ABORTED);
    EXPECT_EQ(recorded_status, GoalStatus::ABORTED);

    // 4. Destroying non-terminal handle aborts cleanly without deadlocking.
    recorded_status = GoalStatus::UNKNOWN;
    std::shared_ptr<TestAction::Result> destructor_result;
    {
        auto handle4 = std::make_shared<ServerHandle>(
            GenerateGoalUUID(), std::make_shared<TestAction::Goal>(),
            GoalStatus::EXECUTING,
            [&](const GoalUUID&, GoalStatus st,
                std::shared_ptr<TestAction::Result> res) {
                recorded_status = st;
                destructor_result = std::move(res);
            },
            nullptr, nullptr);
    }
    EXPECT_EQ(recorded_status, GoalStatus::ABORTED);
    EXPECT_NE(destructor_result, nullptr);
}

TEST(ActionEndToEndTest, EventDrivenDeferredGetResultLowLatency) {
    auto server_node = CreateNode("action_test_deferred_srv");
    auto client_node = CreateNode("action_test_deferred_cli");
    const std::string action_name = "/test/action/deferred_latency";

    std::atomic<int64_t> succeed_call_ns{0};
    auto server = CreateServer<TestAction>(
        server_node, action_name,
        [](const GoalUUID&, std::shared_ptr<const TestAction::Goal>) {
            return GoalResponse::ACCEPT_AND_EXECUTE;
        },
        [](std::shared_ptr<ServerHandle>) { return CancelResponse::ACCEPT; },
        [&](std::shared_ptr<ServerHandle> goal_handle) {
            std::thread([goal_handle, &succeed_call_ns]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                auto res = std::make_shared<TestAction::Result>();
                res->set_seq(goal_handle->GetGoal()->seq() * 2);
                res->set_content("deferred_ok");
                succeed_call_ns.store(
                    std::chrono::steady_clock::now().time_since_epoch().count(),
                    std::memory_order_release);
                goal_handle->Succeed(res);
            }).detach();
        });

    auto client = CreateClient<TestAction>(client_node, action_name);
    ASSERT_TRUE(client->WaitForActionServer(std::chrono::seconds(5)));

    TestAction::Goal goal;
    goal.set_seq(21);
    auto gh_future = client->AsyncSendGoal(goal);
    ASSERT_EQ(gh_future.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    auto goal_handle = gh_future.get();
    ASSERT_NE(goal_handle, nullptr);

    auto result_future = client->AsyncGetResult(goal_handle);
    ASSERT_EQ(result_future.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    const auto recv_ns =
        std::chrono::steady_clock::now().time_since_epoch().count();
    const auto wrapped = result_future.get();

    EXPECT_EQ(wrapped.code, ResultCode::SUCCEEDED);
    ASSERT_NE(wrapped.result, nullptr);
    EXPECT_EQ(wrapped.result->seq(), 42u);
    EXPECT_EQ(wrapped.result->content(), "deferred_ok");

    const double latency_ms =
        static_cast<double>(recv_ns - succeed_call_ns.load()) / 1e6;
    // Deferred response delivers immediately instead of waiting on 100ms polling.
    EXPECT_LT(latency_ms, 40.0) << "Deferred GetResult latency too high: "
                                << latency_ms << " ms";
}

TEST(ActionEndToEndTest, UnfinishedServerGoalHandleDestructorAbortsClient) {
    auto server_node = CreateNode("action_test_dtor_abort_srv");
    auto client_node = CreateNode("action_test_dtor_abort_cli");
    const std::string action_name = "/test/action/dtor_abort";

    auto server = CreateServer<TestAction>(
        server_node, action_name,
        [](const GoalUUID&, std::shared_ptr<const TestAction::Goal>) {
            return GoalResponse::ACCEPT_AND_EXECUTE;
        },
        [](std::shared_ptr<ServerHandle>) { return CancelResponse::ACCEPT; },
        [](std::shared_ptr<ServerHandle> goal_handle) {
            // Deliberately drop goal_handle without calling Succeed/Abort/Canceled.
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            (void)goal_handle;
        });

    auto client = CreateClient<TestAction>(client_node, action_name);
    ASSERT_TRUE(client->WaitForActionServer(std::chrono::seconds(5)));

    TestAction::Goal goal;
    goal.set_seq(1);
    auto gh_future = client->AsyncSendGoal(goal);
    ASSERT_EQ(gh_future.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    auto goal_handle = gh_future.get();
    ASSERT_NE(goal_handle, nullptr);

    auto result_future = client->AsyncGetResult(goal_handle);
    ASSERT_EQ(result_future.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    const auto wrapped = result_future.get();
    EXPECT_EQ(wrapped.code, ResultCode::ABORTED);
}

TEST(ActionEndToEndTest, CancelErrorCodesAndCancelAll) {
    auto server_node = CreateNode("action_test_cancel_srv");
    auto client_node = CreateNode("action_test_cancel_cli");
    const std::string action_name = "/test/action/cancel_codes";

    std::atomic<bool> accept_cancel{true};
    std::mutex handles_mu;
    std::vector<std::shared_ptr<ServerHandle>> held_handles;

    auto server = CreateServer<TestAction>(
        server_node, action_name,
        [](const GoalUUID&, std::shared_ptr<const TestAction::Goal>) {
            return GoalResponse::ACCEPT_AND_EXECUTE;
        },
        [&](std::shared_ptr<ServerHandle>) {
            return accept_cancel.load() ? CancelResponse::ACCEPT
                                        : CancelResponse::REJECT;
        },
        [&](std::shared_ptr<ServerHandle> goal_handle) {
            if (goal_handle->GetGoal()->seq() == 100) {
                goal_handle->Succeed(std::make_shared<TestAction::Result>());
                return;
            }
            std::lock_guard<std::mutex> lk(handles_mu);
            held_handles.push_back(std::move(goal_handle));
        });

    auto client = CreateClient<TestAction>(client_node, action_name);
    ASSERT_TRUE(client->WaitForActionServer(std::chrono::seconds(5)));

    // 1. Cancel unknown UUID -> false
    auto unknown_cancel = client->AsyncCancelGoalById(GenerateGoalUUID());
    ASSERT_EQ(unknown_cancel.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    EXPECT_FALSE(unknown_cancel.get());

    // 2. Cancel already terminated goal -> false (ERROR_GOAL_TERMINATED)
    TestAction::Goal fast_goal;
    fast_goal.set_seq(100);
    auto fast_gh = client->AsyncSendGoal(fast_goal).get();
    ASSERT_NE(fast_gh, nullptr);
    EXPECT_EQ(client->AsyncGetResult(fast_gh).get().code, ResultCode::SUCCEEDED);
    auto term_cancel = client->AsyncCancelGoal(fast_gh);
    ASSERT_EQ(term_cancel.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    EXPECT_FALSE(term_cancel.get());

    // 3. Reject cancel -> false, then accept cancel -> true and CANCELED.
    TestAction::Goal active_goal;
    active_goal.set_seq(1);
    auto active_gh = client->AsyncSendGoal(active_goal).get();
    ASSERT_NE(active_gh, nullptr);

    accept_cancel.store(false);
    auto rejected_cancel = client->AsyncCancelGoal(active_gh);
    ASSERT_EQ(rejected_cancel.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    EXPECT_FALSE(rejected_cancel.get());

    accept_cancel.store(true);
    auto accepted_cancel = client->AsyncCancelGoal(active_gh);
    ASSERT_EQ(accepted_cancel.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    EXPECT_TRUE(accepted_cancel.get());

    {
        std::lock_guard<std::mutex> lk(handles_mu);
        for (auto& h : held_handles) {
            if (h->IsCanceling()) {
                h->Canceled(std::make_shared<TestAction::Result>());
            }
        }
        held_handles.clear();
    }

    auto res_future = client->AsyncGetResult(active_gh);
    ASSERT_EQ(res_future.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    EXPECT_EQ(res_future.get().code, ResultCode::CANCELED);
}

TEST(ActionEndToEndTest, ServerDestructionWhileGoalHandleSurvivesNoUaf) {
    auto server_node = CreateNode("action_test_uaf_srv");
    auto client_node = CreateNode("action_test_uaf_cli");
    const std::string action_name = "/test/action/uaf_safety";

    std::promise<std::shared_ptr<ServerHandle>> leaked_handle_promise;
    auto leaked_handle_future = leaked_handle_promise.get_future();

    auto server = CreateServer<TestAction>(
        server_node, action_name,
        [](const GoalUUID&, std::shared_ptr<const TestAction::Goal>) {
            return GoalResponse::ACCEPT_AND_EXECUTE;
        },
        [](std::shared_ptr<ServerHandle>) { return CancelResponse::ACCEPT; },
        [&](std::shared_ptr<ServerHandle> goal_handle) {
            leaked_handle_promise.set_value(std::move(goal_handle));
        });

    auto client = CreateClient<TestAction>(client_node, action_name);
    ASSERT_TRUE(client->WaitForActionServer(std::chrono::seconds(5)));

    TestAction::Goal goal;
    goal.set_seq(7);
    auto gh_future = client->AsyncSendGoal(goal);
    ASSERT_EQ(gh_future.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    ASSERT_NE(gh_future.get(), nullptr);

    ASSERT_EQ(leaked_handle_future.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    auto surviving_handle = leaked_handle_future.get();
    ASSERT_NE(surviving_handle, nullptr);

    // Destroy Server while ServerGoalHandle still lives externally.
    server.reset();

    // All handle operations and destruction must safely no-op (no UAF).
    surviving_handle->PublishFeedback(std::make_shared<TestAction::Feedback>());
    surviving_handle->Succeed(std::make_shared<TestAction::Result>());
    EXPECT_TRUE(surviving_handle->IsSucceeded());
    surviving_handle.reset();
}

TEST(ActionEndToEndTest, ServerResultTtlExpirationAndClientRecreation) {
    auto server_node = CreateNode("action_test_ttl_srv");
    auto client_node = CreateNode("action_test_ttl_cli");
    const std::string action_name = "/test/action/ttl_and_recreate";

    ServerOptions opts;
    opts.result_timeout = std::chrono::milliseconds(80);
    opts.max_stored_results = 2;

    auto server = CreateServer<TestAction>(
        server_node, action_name,
        [](const GoalUUID&, std::shared_ptr<const TestAction::Goal>) {
            return GoalResponse::ACCEPT_AND_EXECUTE;
        },
        [](std::shared_ptr<ServerHandle>) { return CancelResponse::ACCEPT; },
        [](std::shared_ptr<ServerHandle> goal_handle) {
            auto fb = std::make_shared<TestAction::Feedback>();
            fb->set_seq(goal_handle->GetGoal()->seq());
            goal_handle->PublishFeedback(fb);
            auto res = std::make_shared<TestAction::Result>();
            res->set_seq(goal_handle->GetGoal()->seq() + 10);
            goal_handle->Succeed(res);
        },
        opts);

    // First Client instance on client_node.
    GoalUUID expired_id{};
    {
        auto client1 = CreateClient<TestAction>(client_node, action_name);
        ASSERT_TRUE(client1->WaitForActionServer(std::chrono::seconds(5)));
        TestAction::Goal g;
        g.set_seq(5);
        auto gh = client1->AsyncSendGoal(g).get();
        ASSERT_NE(gh, nullptr);
        expired_id = gh->GetGoalId();
        auto res = client1->AsyncGetResult(gh).get();
        EXPECT_EQ(res.code, ResultCode::SUCCEEDED);
        EXPECT_EQ(res.result->seq(), 15u);
    }

    // Wait past TTL so server evicts the cached result.
    std::this_thread::sleep_for(std::chrono::milliseconds(120));

    // Direct GetResult RPC for expired goal must now report UNKNOWN.
    auto raw_get_result = client_node->CreateClient<
        internal::GetResultRequest, internal::GetResultResponse<TestAction>>(
        action_name + "/get_result");
    ASSERT_NE(raw_get_result, nullptr);
    ASSERT_TRUE(raw_get_result->WaitForService(std::chrono::seconds(5)));
    auto req = std::make_shared<internal::GetResultRequest>();
    req->goal_id = expired_id;
    auto resp = raw_get_result->SendRequest(req, std::chrono::seconds(5));
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(static_cast<GoalStatus>(resp->status), GoalStatus::UNKNOWN);

    // Recreate Client on the SAME Node — must succeed and receive feedback + result.
    auto client2 = CreateClient<TestAction>(client_node, action_name);
    ASSERT_TRUE(client2->WaitForActionServer(std::chrono::seconds(5)));

    std::atomic<uint64_t> fb_seq{0};
    Client<TestAction>::SendGoalOptions send_opts;
    send_opts.feedback_callback =
        [&](std::shared_ptr<ClientHandle>,
            std::shared_ptr<const TestAction::Feedback> fb) {
            fb_seq.store(fb->seq(), std::memory_order_release);
        };
    TestAction::Goal g2;
    g2.set_seq(33);
    auto gh2 = client2->AsyncSendGoal(g2, send_opts).get();
    ASSERT_NE(gh2, nullptr);
    auto res2 = client2->AsyncGetResult(gh2).get();
    EXPECT_EQ(res2.code, ResultCode::SUCCEEDED);
    EXPECT_EQ(res2.result->seq(), 43u);
}

TEST(ActionEndToEndTest, HighConcurrencyMultiGoalStress) {
    auto server_node = CreateNode("action_test_stress_srv");
    auto client_node = CreateNode("action_test_stress_cli");
    const std::string action_name = "/test/action/stress";

    auto server = CreateServer<TestAction>(
        server_node, action_name,
        [](const GoalUUID&, std::shared_ptr<const TestAction::Goal>) {
            return GoalResponse::ACCEPT_AND_EXECUTE;
        },
        [](std::shared_ptr<ServerHandle>) { return CancelResponse::ACCEPT; },
        [](std::shared_ptr<ServerHandle> goal_handle) {
            auto fb = std::make_shared<TestAction::Feedback>();
            fb->set_seq(goal_handle->GetGoal()->seq());
            goal_handle->PublishFeedback(fb);

            auto res = std::make_shared<TestAction::Result>();
            res->set_seq(goal_handle->GetGoal()->seq() * 3);
            goal_handle->Succeed(res);
        });

    auto client = CreateClient<TestAction>(client_node, action_name);
    ASSERT_TRUE(client->WaitForActionServer(std::chrono::seconds(5)));

    constexpr int kGoals = 30;
    std::vector<std::shared_future<std::shared_ptr<ClientHandle>>> gh_futures;
    gh_futures.reserve(kGoals);
    for (int i = 1; i <= kGoals; ++i) {
        TestAction::Goal g;
        g.set_seq(static_cast<uint64_t>(i));
        gh_futures.push_back(client->AsyncSendGoal(g));
    }

    for (int i = 0; i < kGoals; ++i) {
        ASSERT_EQ(gh_futures[i].wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);
        auto gh = gh_futures[i].get();
        ASSERT_NE(gh, nullptr);
        auto res_future = client->AsyncGetResult(gh);
        ASSERT_EQ(res_future.wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);
        auto wrapped = res_future.get();
        EXPECT_EQ(wrapped.code, ResultCode::SUCCEEDED);
        EXPECT_EQ(wrapped.goal_id, gh->GetGoalId());
        ASSERT_NE(wrapped.result, nullptr);
        EXPECT_EQ(wrapped.result->seq(), static_cast<uint64_t>((i + 1) * 3));
    }
}

TEST(SimpleActionServerTest, PreemptionAndCleanDeactivate) {
    auto server_node = CreateNode("simple_action_test_srv");
    auto client_node = CreateNode("simple_action_test_cli");
    const std::string action_name = "/test/action/simple_preempt";

    std::atomic<int> executed_count{0};
    std::shared_ptr<SimpleActionServer<TestAction>> simple_server;
    simple_server = std::make_shared<SimpleActionServer<TestAction>>(
        server_node, action_name,
        [&]() {
            auto goal = simple_server->GetCurrentGoal();
            if (!goal) {
                return;
            }
            const uint64_t target = goal->seq();
            auto fb = std::make_shared<TestAction::Feedback>();
            fb->set_seq(target);
            simple_server->PublishFeedback(fb);

            if (target == 1) {
                // Wait briefly so goal 2 & 3 can preempt us; return on preempt
                // so SimpleActionServer::Work() switches to the pending goal.
                for (int i = 0; i < 40; ++i) {
                    if (simple_server->IsPreemptRequested()) {
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
            ++executed_count;
            auto res = std::make_shared<TestAction::Result>();
            res->set_seq(target + 100);
            simple_server->SucceededCurrent(res);
        });

    auto client = CreateClient<TestAction>(client_node, action_name);
    ASSERT_TRUE(client->WaitForActionServer(std::chrono::seconds(5)));

    TestAction::Goal g1;
    g1.set_seq(1);
    auto gh1 = client->AsyncSendGoal(g1).get();
    ASSERT_NE(gh1, nullptr);

    // Send two rapid preempting goals so the first pending goal is terminated
    // while still in ACCEPTED state (previously silently failed).
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    TestAction::Goal g2;
    g2.set_seq(2);
    auto gh2 = client->AsyncSendGoal(g2).get();
    ASSERT_NE(gh2, nullptr);

    TestAction::Goal g3;
    g3.set_seq(3);
    auto gh3 = client->AsyncSendGoal(g3).get();
    ASSERT_NE(gh3, nullptr);

    auto r1 = client->AsyncGetResult(gh1).get();
    auto r2 = client->AsyncGetResult(gh2).get();
    auto r3 = client->AsyncGetResult(gh3).get();

    EXPECT_EQ(r1.code, ResultCode::ABORTED);
    // Goal 2 was either replaced while pending (ABORTED) or ran if fast.
    EXPECT_TRUE(r2.code == ResultCode::ABORTED ||
                r2.code == ResultCode::SUCCEEDED);
    EXPECT_EQ(r3.code, ResultCode::SUCCEEDED);
    EXPECT_EQ(r3.result->seq(), 103u);

    simple_server->Deactivate();
    EXPECT_FALSE(simple_server->IsServerActive());
    EXPECT_FALSE(simple_server->IsRunning());
}

}  // namespace
}  // namespace action
}  // namespace autolink

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    autolink::Init(argv[0]);
    const int ret = RUN_ALL_TESTS();
    autolink::Clear();
    return ret;
}
