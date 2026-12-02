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

// ROS 2 (rclcpp / rclcpp_action, default RMW) back-end of the autolink-vs-ROS 2
// communication benchmark. See common/bench_common.hpp for the shared
// scenarios; this file only maps the abstract Driver/Responder onto rclcpp.

#include <map>

#include "autolink_bench_interfaces/action/echo.hpp"
#include "autolink_bench_interfaces/msg/blob.hpp"
#include "autolink_bench_interfaces/srv/echo.hpp"
#include "bench_common.hpp"
#include "rclcpp/rclcpp.hpp"
#include "rclcpp/serialization.hpp"
#include "rclcpp_action/rclcpp_action.hpp"

using namespace bench;
using Blob = autolink_bench_interfaces::msg::Blob;
using EchoSrv = autolink_bench_interfaces::srv::Echo;
using EchoAction = autolink_bench_interfaces::action::Echo;
using ServerHandle = rclcpp_action::ServerGoalHandle<EchoAction>;
using ActionClient = rclcpp_action::Client<EchoAction>;
using ClientHandle = rclcpp_action::ClientGoalHandle<EchoAction>;

namespace {

constexpr int kExecutorThreads = 4;

// Same depth as the autolink back-end uses for its channels.
rclcpp::QoS BenchQos() { return rclcpp::QoS(rclcpp::KeepLast(1000)).reliable(); }

template <typename T>
void Fill(T* m, const Msg& in) {
    m->seq = in.seq;
    m->stamp = in.stamp;
    m->aux = in.aux;
    m->data.assign(in.size, 'x');
}

template <typename T>
Msg ToMsg(const T& m) {
    Msg o;
    o.seq = m.seq;
    o.stamp = m.stamp;
    o.aux = m.aux;
    o.size = m.data.size();
    return o;
}

// ---------------------------------------------------------------------------
// Responder
// ---------------------------------------------------------------------------
class Responder
{
public:
    explicit Responder(bool ipc) {
        rclcpp::NodeOptions opts;
        opts.use_intra_process_comms(ipc);
        node_ = std::make_shared<rclcpp::Node>(names::kResponderNode, opts);
        node_->declare_parameter(names::kParam, static_cast<int64_t>(0));
        group_ = node_->create_callback_group(
            rclcpp::CallbackGroupType::Reentrant);

        pong_pub_ = node_->create_publisher<Blob>(names::kPong, BenchQos());
        rclcpp::SubscriptionOptions sub_opts;
        sub_opts.callback_group = group_;
        ping_sub_ = node_->create_subscription<Blob>(
            names::kPing, BenchQos(),
            [this](std::unique_ptr<Blob> m) { pong_pub_->publish(std::move(m)); },
            sub_opts);
        tp_sub_ = node_->create_subscription<Blob>(
            names::kTp, BenchQos(),
            [this](std::unique_ptr<Blob>) { sink_.OnMessage(); }, sub_opts);

        echo_srv_ = node_->create_service<EchoSrv>(
            names::kEcho,
            [](const std::shared_ptr<EchoSrv::Request> req,
               std::shared_ptr<EchoSrv::Response> resp) {
                resp->seq = req->seq;
                resp->stamp = req->stamp;
                resp->aux = req->aux;
                resp->data = req->data;
            },
            rmw_qos_profile_services_default, group_);
        ctl_srv_ = node_->create_service<EchoSrv>(
            names::kCtl,
            [this](const std::shared_ptr<EchoSrv::Request> req,
                   std::shared_ptr<EchoSrv::Response> resp) {
                Msg out;
                if (HandleCtl(ToMsg(*req), &sink_, &out)) shutdown_.store(true);
                resp->seq = out.seq;
                resp->stamp = out.stamp;
                resp->aux = out.aux;
            },
            rmw_qos_profile_services_default, group_);

        action_srv_ = rclcpp_action::create_server<EchoAction>(
            node_, names::kAction,
            [](const rclcpp_action::GoalUUID&,
               std::shared_ptr<const EchoAction::Goal>) {
                return rclcpp_action::GoalResponse::ACCEPT_AND_EXECUTE;
            },
            [this](std::shared_ptr<ServerHandle> h) {
                Waiter(h->get_goal_id())->Signal();
                return rclcpp_action::CancelResponse::ACCEPT;
            },
            [this](std::shared_ptr<ServerHandle> h) { OnAccepted(h); },
            rcl_action_server_get_default_options(), group_);

        exec_ = std::make_unique<rclcpp::executors::MultiThreadedExecutor>(
            rclcpp::ExecutorOptions(), kExecutorThreads);
        exec_->add_node(node_);
        spin_thread_ = std::thread([this] { exec_->spin(); });
    }

    ~Responder() {
        exec_->cancel();
        if (spin_thread_.joinable()) spin_thread_.join();
    }

    void WaitForShutdown() {
        while (!shutdown_.load() && rclcpp::ok()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

private:
    struct CancelWaiter {
        std::mutex mu;
        std::condition_variable cv;
        bool flag = false;
        void Signal() {
            std::lock_guard<std::mutex> lk(mu);
            flag = true;
            cv.notify_all();
        }
        bool Wait(int ms) {
            std::unique_lock<std::mutex> lk(mu);
            return cv.wait_for(lk, std::chrono::milliseconds(ms),
                               [this] { return flag; });
        }
    };

    std::shared_ptr<CancelWaiter> Waiter(const rclcpp_action::GoalUUID& id) {
        std::lock_guard<std::mutex> lk(waiters_mu_);
        auto& w = waiters_[id];
        if (!w) w = std::make_shared<CancelWaiter>();
        return w;
    }
    void DropWaiter(const rclcpp_action::GoalUUID& id) {
        std::lock_guard<std::mutex> lk(waiters_mu_);
        waiters_.erase(id);
    }

    static std::shared_ptr<EchoAction::Result> MakeResult(
        const EchoAction::Goal& g) {
        auto r = std::make_shared<EchoAction::Result>();
        r->seq = g.seq;
        r->aux = g.aux;
        r->data = g.data;
        r->stamp = NowNs();
        return r;
    }

    void OnAccepted(std::shared_ptr<ServerHandle> h) {
        const auto goal = h->get_goal();
        switch (goal->seq) {
            case kModeImmediate:
                h->succeed(MakeResult(*goal));
                break;
            case kModeFeedbackBurst:
                std::thread([h, goal]() {
                    for (uint64_t i = 0; i < goal->aux; ++i) {
                        auto fb = std::make_shared<EchoAction::Feedback>();
                        fb->seq = i;
                        fb->stamp = NowNs();
                        h->publish_feedback(fb);
                    }
                    h->succeed(MakeResult(*goal));
                }).detach();
                break;
            case kModeWaitCancel: {
                auto w = Waiter(h->get_goal_id());
                std::thread([this, h, goal, w]() {
                    const bool canceled = w->Wait(10000);
                    auto r = MakeResult(*goal);
                    if (canceled) {
                        h->canceled(r);
                    } else {
                        h->abort(r);
                    }
                    DropWaiter(h->get_goal_id());
                }).detach();
                break;
            }
            case kModeDelayed:
                std::thread([h, goal]() {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(goal->aux));
                    h->succeed(MakeResult(*goal));
                }).detach();
                break;
            default:
                h->abort(MakeResult(*goal));
        }
    }

    std::shared_ptr<rclcpp::Node> node_;
    rclcpp::CallbackGroup::SharedPtr group_;
    rclcpp::Publisher<Blob>::SharedPtr pong_pub_;
    rclcpp::Subscription<Blob>::SharedPtr ping_sub_, tp_sub_;
    rclcpp::Service<EchoSrv>::SharedPtr echo_srv_, ctl_srv_;
    rclcpp_action::Server<EchoAction>::SharedPtr action_srv_;
    SinkCounters sink_;
    std::atomic<bool> shutdown_{false};
    std::mutex waiters_mu_;
    std::map<rclcpp_action::GoalUUID, std::shared_ptr<CancelWaiter>> waiters_;
    std::unique_ptr<rclcpp::executors::MultiThreadedExecutor> exec_;
    std::thread spin_thread_;
};

// ---------------------------------------------------------------------------
// Driver
// ---------------------------------------------------------------------------
class Ros2Driver : public Driver
{
public:
    explicit Ros2Driver(bool ipc) : ipc_(ipc) {
        exec_ = std::make_unique<rclcpp::executors::MultiThreadedExecutor>(
            rclcpp::ExecutorOptions(), kExecutorThreads);
        node_ = MakeNode("bench_driver");
        ping_pub_ = node_->create_publisher<Blob>(names::kPing, BenchQos());
        tp_pub_ = node_->create_publisher<Blob>(names::kTp, BenchQos());
        pong_sub_ = node_->create_subscription<Blob>(
            names::kPong, BenchQos(), [this](std::unique_ptr<Blob> m) {
                const uint64_t rn = NowNs();
                std::lock_guard<std::mutex> lk(pong_mu_);
                if (pong_cb_) pong_cb_(ToMsg(*m), rn);
            });
        ctl_client_ = node_->create_client<EchoSrv>(names::kCtl);
        param_client_ = std::make_shared<rclcpp::AsyncParametersClient>(
            node_, names::kResponderNode);
        exec_->add_node(node_);
        spin_thread_ = std::thread([this] { exec_->spin(); });
    }

    ~Ros2Driver() override {
        exec_->cancel();
        if (spin_thread_.joinable()) spin_thread_.join();
    }

    bool WaitForServer(int timeout_ms) override {
        EnsureClients(1);
        const auto deadline =
            Clock::now() + std::chrono::milliseconds(timeout_ms);
        auto left = [&] {
            return std::max<int64_t>(
                1, std::chrono::duration_cast<std::chrono::milliseconds>(
                       deadline - Clock::now())
                       .count());
        };
        if (!ctl_client_->wait_for_service(std::chrono::milliseconds(left())))
            return false;
        if (!param_client_->wait_for_service(std::chrono::milliseconds(left())))
            return false;
        std::mutex mu;
        std::condition_variable cv;
        bool got = false;
        SetPongCallback([&](const Msg&, uint64_t) {
            std::lock_guard<std::mutex> lk(mu);
            got = true;
            cv.notify_all();
        });
        bool ok = false;
        while (Clock::now() < deadline) {
            Msg m;
            m.size = 16;
            PublishPing(m);
            std::unique_lock<std::mutex> lk(mu);
            if (cv.wait_for(lk, std::chrono::milliseconds(100),
                            [&] { return got; })) {
                ok = true;
                break;
            }
        }
        SetPongCallback(nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        return ok;
    }

    void SetPongCallback(PongCb cb) override {
        std::lock_guard<std::mutex> lk(pong_mu_);
        pong_cb_ = std::move(cb);
    }
    bool PublishPing(const Msg& m) override {
        auto b = std::make_unique<Blob>();
        Fill(b.get(), m);
        ping_pub_->publish(std::move(b));
        return true;
    }
    bool PublishTp(const Msg& m) override {
        auto b = std::make_unique<Blob>();
        Fill(b.get(), m);
        tp_pub_->publish(std::move(b));
        return true;
    }

    void EnsureClients(int n) override {
        std::lock_guard<std::mutex> lk(clients_mu_);
        while (static_cast<int>(clients_.size()) < n) {
            auto c = std::make_unique<ClientCtx>();
            c->node = MakeNode("bench_client_" + std::to_string(clients_.size()));
            c->group = c->node->create_callback_group(
                rclcpp::CallbackGroupType::Reentrant);
            c->echo = c->node->create_client<EchoSrv>(
                names::kEcho, rmw_qos_profile_services_default, c->group);
            c->act = rclcpp_action::create_client<EchoAction>(
                c->node, names::kAction, c->group);
            exec_->add_node(c->node);
            clients_.push_back(std::move(c));
        }
        for (size_t i = 0; i < clients_.size(); ++i) {
            const auto deadline = Clock::now() + std::chrono::seconds(15);
            bool echo_ok = false, act_ok = false;
            while (Clock::now() < deadline && !(echo_ok && act_ok)) {
                Msg m, out;
                m.seq = 1;
                m.size = 16;
                if (!echo_ok) echo_ok = CallEcho(static_cast<int>(i), m, &out, 1000);
                if (echo_ok && !act_ok) {
                    Msg g;
                    g.seq = kModeImmediate;
                    g.size = 16;
                    auto tok = SendGoal(static_cast<int>(i), g, nullptr, 1000);
                    if (tok) {
                        act_ok =
                            !GetResult(static_cast<int>(i), tok, 2000).get().timed_out;
                    }
                }
            }
        }
    }

    bool CallEcho(int client, const Msg& in, Msg* out, int timeout_ms) override {
        return CallSrv(clients_[client]->echo, in, out, timeout_ms);
    }
    bool CallCtl(const Msg& in, Msg* out, int timeout_ms) override {
        return CallSrv(ctl_client_, in, out, timeout_ms);
    }

    std::shared_ptr<void> SendGoal(int client, const Msg& goal, FeedbackCb fb,
                                   int timeout_ms) override {
        ActionClient::SendGoalOptions opts;
        if (fb) {
            opts.feedback_callback =
                [fb](std::shared_ptr<ClientHandle>,
                     const std::shared_ptr<const EchoAction::Feedback> f) {
                    fb(ToMsg(*f), NowNs());
                };
        }
        EchoAction::Goal g;
        Fill(&g, goal);
        try {
            auto fut = clients_[client]->act->async_send_goal(g, opts);
            if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) !=
                std::future_status::ready) {
                return nullptr;
            }
            auto h = fut.get();  // null when rejected
            if (!h && std::getenv("BENCH_DEBUG")) {
                std::fprintf(stderr, "[dbg] goal rejected\n");
            }
            return h;
        } catch (const std::exception& e) {
            if (std::getenv("BENCH_DEBUG")) {
                std::fprintf(stderr, "[dbg] send_goal exception: %s\n", e.what());
            }
            return nullptr;
        }
    }

    std::future<GoalOutcome> GetResult(int client,
                                       const std::shared_ptr<void>& token,
                                       int timeout_ms) override {
        GoalOutcome timeout;
        timeout.timed_out = true;
        timeout.recv_ns = NowNs();
        auto prom = MakeGuardedPromise<GoalOutcome>(timeout_ms, timeout);
        auto fut = prom->get_future();
        auto h = std::static_pointer_cast<ClientHandle>(token);
        try {
            clients_[client]->act->async_get_result(
                h, [prom](const ClientHandle::WrappedResult& r) {
                    GoalOutcome o;
                    o.accepted = true;
                    o.code = static_cast<int>(r.code);
                    if (o.code != 4 && std::getenv("BENCH_DEBUG")) {
                        std::fprintf(stderr, "[dbg] result code %d\n", o.code);
                    }
                    if (r.result) o.result = ToMsg(*r.result);
                    o.recv_ns = NowNs();
                    try {
                        prom->set_value(o);
                    } catch (const std::future_error&) {
                    }
                });
        } catch (...) {
            try {
                prom->set_value(timeout);
            } catch (const std::future_error&) {
            }
        }
        return fut;
    }

    bool Cancel(int client, const std::shared_ptr<void>& token,
                int timeout_ms) override {
        try {
            auto f = clients_[client]->act->async_cancel_goal(
                std::static_pointer_cast<ClientHandle>(token));
            if (f.wait_for(std::chrono::milliseconds(timeout_ms)) !=
                std::future_status::ready) {
                return false;
            }
            return f.get()->return_code ==
                   action_msgs::srv::CancelGoal::Response::ERROR_NONE;
        } catch (...) {
            return false;
        }
    }

    bool SetParam(int64_t v) override {
        auto fut = param_client_->set_parameters(
            {rclcpp::Parameter(names::kParam, v)});
        if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready)
            return false;
        auto res = fut.get();
        return !res.empty() && res[0].successful;
    }
    bool GetParam(int64_t* v) override {
        auto fut = param_client_->get_parameters({names::kParam});
        if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready)
            return false;
        auto res = fut.get();
        if (res.empty()) return false;
        *v = res[0].as_int();
        return true;
    }

    double ColdStartMs() override {
        static int serial = 0;
        const auto t0 = Clock::now();
        auto node = MakeNode("bench_cold_" + std::to_string(serial++));
        auto cli = node->create_client<EchoSrv>(names::kEcho);
        // Dedicated executor spun by this thread: adding nodes to the shared,
        // already-spinning multi-threaded executor races in rmw_wait on Humble.
        rclcpp::executors::SingleThreadedExecutor exec;
        exec.add_node(node);
        double result = -1;
        const auto deadline = t0 + std::chrono::seconds(10);
        while (Clock::now() < deadline) {
            if (!cli->wait_for_service(std::chrono::milliseconds(50))) continue;
            auto req = std::make_shared<EchoSrv::Request>();
            Fill(req.get(), {1, 0, 0, 16});
            auto fut = cli->async_send_request(req);
            if (exec.spin_until_future_complete(
                    fut, std::chrono::milliseconds(1000)) ==
                rclcpp::FutureReturnCode::SUCCESS) {
                result = std::chrono::duration<double, std::milli>(
                             Clock::now() - t0)
                             .count();
                break;
            }
            cli->remove_pending_request(fut);
        }
        exec.remove_node(node);
        return result;
    }

    SerResult BenchSerialization(size_t size, int iters) override {
        Blob msg;
        Fill(&msg, {1, 2, 3, size});
        rclcpp::Serialization<Blob> ser;
        rclcpp::SerializedMessage sm;
        ser.serialize_message(&msg, &sm);
        const size_t wire = sm.size();
        Blob out;
        size_t sink = 0;
        const uint64_t t0 = NowNs();
        for (int i = 0; i < iters; ++i) {
            rclcpp::SerializedMessage s;
            ser.serialize_message(&msg, &s);
            ser.deserialize_message(&s, &out);
            sink += out.data.size();
        }
        const uint64_t t1 = NowNs();
        if (sink == 1) std::fputs("", stderr);
        return {static_cast<double>(t1 - t0) / iters, wire};
    }

private:
    struct ClientCtx {
        std::shared_ptr<rclcpp::Node> node;
        rclcpp::CallbackGroup::SharedPtr group;
        rclcpp::Client<EchoSrv>::SharedPtr echo;
        ActionClient::SharedPtr act;
    };

    std::shared_ptr<rclcpp::Node> MakeNode(const std::string& name) {
        rclcpp::NodeOptions opts;
        opts.use_intra_process_comms(ipc_);
        return std::make_shared<rclcpp::Node>(name, opts);
    }

    bool CallSrv(const rclcpp::Client<EchoSrv>::SharedPtr& cli, const Msg& in,
                 Msg* out, int timeout_ms) {
        auto req = std::make_shared<EchoSrv::Request>();
        Fill(req.get(), in);
        auto fut = cli->async_send_request(req);
        if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) !=
            std::future_status::ready) {
            cli->remove_pending_request(fut);
            return false;
        }
        auto resp = fut.get();
        *out = ToMsg(*resp);
        return true;
    }

    bool ipc_;
    std::unique_ptr<rclcpp::executors::MultiThreadedExecutor> exec_;
    std::thread spin_thread_;
    std::shared_ptr<rclcpp::Node> node_;
    rclcpp::Publisher<Blob>::SharedPtr ping_pub_, tp_pub_;
    rclcpp::Subscription<Blob>::SharedPtr pong_sub_;
    rclcpp::Client<EchoSrv>::SharedPtr ctl_client_;
    std::shared_ptr<rclcpp::AsyncParametersClient> param_client_;
    std::mutex pong_mu_;
    PongCb pong_cb_;
    std::mutex clients_mu_;
    std::vector<std::unique_ptr<ClientCtx>> clients_;
};

}  // namespace

int main(int argc, char** argv) {
    Args args = ParseArgs(argc, argv);
    rclcpp::init(argc, argv);
    int rc = 0;
    if (args.role == "server") {
        Responder responder(args.ipc);
        std::fprintf(stderr, "[bench] ros2 responder ready\n");
        responder.WaitForShutdown();
    } else {
        std::unique_ptr<Responder> responder;
        if (args.role == "both") responder = std::make_unique<Responder>(args.ipc);
        Ros2Driver driver(args.ipc);
        if (!driver.WaitForServer(args.cfg.ready_timeout_ms)) {
            std::fprintf(stderr, "[bench] server not reachable\n");
            rc = 2;
        } else {
            Runner runner(&driver, args.cfg);
            const std::string label =
                args.label.empty() ? (args.ipc ? "ros2_ipc" : "ros2") : args.label;
            EmitResult(args, runner.RunAll("ros2", args.mode, label));
-            if (args.role == "client") {
                Msg req, resp;
                req.seq = kCtlShutdown;
                driver.CallCtl(req, &resp, 2000);
            }
        }
    }
    std::fflush(nullptr);
    _exit(rc);  // skip DDS teardown races
}
