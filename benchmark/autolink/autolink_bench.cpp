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

// autolink back-end of the autolink-vs-ROS 2 communication benchmark.
// See common/bench_common.hpp for the shared scenarios.

#include <csignal>
#include <map>

#include "autolink/action/action.hpp"
#include "autolink/autolink.hpp"
#include "autolink/init.hpp"
#include "autolink/parameter/parameter_client.hpp"
#include "autolink/parameter/parameter_server.hpp"
#include "autolink/proto/unit_test.pb.h"
#include "autolink/transport/qos/qos_profile_conf.hpp"
#include "bench_common.hpp"

using autolink::proto::Chatter;
using namespace bench;

namespace {

struct BenchAction {
    using Goal = Chatter;
    using Feedback = Chatter;
    using Result = Chatter;
};
using ServerHandle = autolink::action::ServerGoalHandle<BenchAction>;
using ActionServer = autolink::action::Server<BenchAction>;
using ActionClient = autolink::action::Client<BenchAction>;
using ClientHandle = autolink::action::ClientGoalHandle<BenchAction>;
using EchoClient = autolink::Client<Chatter, Chatter>;

std::shared_ptr<Chatter> ToChatter(const Msg& m) {
    auto c = std::make_shared<Chatter>();
    c->set_seq(m.seq);
    c->set_timestamp(m.stamp);
    c->set_lidar_timestamp(m.aux);
    if (m.size > 0) c->mutable_content()->assign(m.size, 'x');
    return c;
}

Msg FromChatter(const Chatter& c) {
    Msg m;
    m.seq = c.seq();
    m.stamp = c.timestamp();
    m.aux = c.lidar_timestamp();
    m.size = c.content().size();
    return m;
}

autolink::proto::RoleAttributes DeepAttr(const std::string& channel,
                                         uint32_t depth) {
    autolink::proto::RoleAttributes ra;
    ra.set_channel_name(channel);
    auto* q = ra.mutable_qos_profile();
    q->CopyFrom(autolink::transport::QosProfileConf::QOS_PROFILE_DEFAULT);
    q->set_depth(depth);
    return ra;
}

autolink::ReaderConfig DeepReader(const std::string& channel, uint32_t depth) {
    autolink::ReaderConfig cfg;
    cfg.channel_name = channel;
    cfg.qos_profile.set_depth(depth);
    cfg.pending_queue_size = depth;
    return cfg;
}

// ---------------------------------------------------------------------------
// Responder
// ---------------------------------------------------------------------------
class Responder
{
public:
    Responder() {
        node_ = autolink::CreateNode(names::kResponderNode);
        pong_writer_ = node_->CreateWriter<Chatter>(DeepAttr(names::kPong, 1000));
        ping_reader_ = node_->CreateReader<Chatter>(
            DeepReader(names::kPing, 1000),
            [this](const std::shared_ptr<Chatter>& m) { pong_writer_->Write(m); });
        tp_reader_ = node_->CreateReader<Chatter>(
            DeepReader(names::kTp, 1000),
            [this](const std::shared_ptr<Chatter>&) { sink_.OnMessage(); });
        echo_srv_ = node_->CreateService<Chatter, Chatter>(
            names::kEcho,
            [](const std::shared_ptr<Chatter>& req,
               std::shared_ptr<Chatter>& resp) { *resp = *req; });
        ctl_srv_ = node_->CreateService<Chatter, Chatter>(
            names::kCtl, [this](const std::shared_ptr<Chatter>& req,
                                std::shared_ptr<Chatter>& resp) {
                Msg out;
                if (HandleCtl(FromChatter(*req), &sink_, &out)) {
                    shutdown_.store(true);
                }
                resp->set_seq(out.seq);
                resp->set_timestamp(out.stamp);
                resp->set_lidar_timestamp(out.aux);
            });
        param_srv_ = std::make_unique<autolink::ParameterServer>(node_);
        param_srv_->SetParameter(
            autolink::Parameter(names::kParam, static_cast<int64_t>(0)));

        action_srv_ = autolink::action::CreateServer<BenchAction>(
            node_, names::kAction,
            [](const autolink::action::GoalUUID&,
               std::shared_ptr<const Chatter>) {
                return autolink::action::GoalResponse::ACCEPT_AND_EXECUTE;
            },
            [this](std::shared_ptr<ServerHandle> h) {
                Waiter(h->GetGoalId())->Signal();
                return autolink::action::CancelResponse::ACCEPT;
            },
            [this](std::shared_ptr<ServerHandle> h) { OnAccepted(h); });
    }

    void WaitForShutdown() {
        while (!shutdown_.load() && autolink::OK()) {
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

    std::shared_ptr<CancelWaiter> Waiter(const autolink::action::GoalUUID& id) {
        std::lock_guard<std::mutex> lk(waiters_mu_);
        auto& w = waiters_[id];
        if (!w) w = std::make_shared<CancelWaiter>();
        return w;
    }
    void DropWaiter(const autolink::action::GoalUUID& id) {
        std::lock_guard<std::mutex> lk(waiters_mu_);
        waiters_.erase(id);
    }

    static std::shared_ptr<Chatter> MakeResult(const Chatter& goal) {
        auto r = std::make_shared<Chatter>(goal);
        r->set_timestamp(NowNs());
        return r;
    }

    void OnAccepted(std::shared_ptr<ServerHandle> h) {
        const auto goal = h->GetGoal();
        switch (goal->seq()) {
            case kModeImmediate:
                h->Succeed(MakeResult(*goal));
                break;
            case kModeFeedbackBurst:
                std::thread([h, goal]() {
                    for (uint64_t i = 0; i < goal->lidar_timestamp(); ++i) {
                        auto fb = std::make_shared<Chatter>();
                        fb->set_seq(i);
                        fb->set_timestamp(NowNs());
                        h->PublishFeedback(fb);
                    }
                    h->Succeed(MakeResult(*goal));
                }).detach();
                break;
            case kModeWaitCancel: {
                auto w = Waiter(h->GetGoalId());
                std::thread([this, h, goal, w]() {
                    const bool canceled = w->Wait(10000);
                    auto r = MakeResult(*goal);
                    if (canceled) {
                        h->Canceled(r);
                    } else {
                        h->Abort(r);
                    }
                    DropWaiter(h->GetGoalId());
                }).detach();
                break;
            }
            case kModeDelayed:
                std::thread([h, goal]() {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(goal->lidar_timestamp()));
                    h->Succeed(MakeResult(*goal));
                }).detach();
                break;
            default:
                h->Abort(MakeResult(*goal));
        }
    }

    std::shared_ptr<autolink::Node> node_;
    std::shared_ptr<autolink::Writer<Chatter>> pong_writer_;
    std::shared_ptr<autolink::Reader<Chatter>> ping_reader_, tp_reader_;
    std::shared_ptr<autolink::Service<Chatter, Chatter>> echo_srv_, ctl_srv_;
    std::unique_ptr<autolink::ParameterServer> param_srv_;
    std::shared_ptr<ActionServer> action_srv_;
    SinkCounters sink_;
    std::atomic<bool> shutdown_{false};
    std::mutex waiters_mu_;
    std::map<autolink::action::GoalUUID, std::shared_ptr<CancelWaiter>> waiters_;
};

// ---------------------------------------------------------------------------
// Driver
// ---------------------------------------------------------------------------
class AutolinkDriver : public Driver
{
public:
    AutolinkDriver() {
        node_ = autolink::CreateNode("bench_driver");
        ping_writer_ = node_->CreateWriter<Chatter>(DeepAttr(names::kPing, 1000));
        tp_writer_ = node_->CreateWriter<Chatter>(DeepAttr(names::kTp, 1000));
        pong_reader_ = node_->CreateReader<Chatter>(
            DeepReader(names::kPong, 1000),
            [this](const std::shared_ptr<Chatter>& m) {
                const uint64_t rn = NowNs();
                std::lock_guard<std::mutex> lk(pong_mu_);
                if (pong_cb_) pong_cb_(FromChatter(*m), rn);
            });
        ctl_client_ = node_->CreateClient<Chatter, Chatter>(names::kCtl);
        param_client_ = std::make_unique<autolink::ParameterClient>(
            node_, names::kResponderNode);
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
        if (!ctl_client_->WaitForService(std::chrono::milliseconds(left())))
            return false;
        if (!clients_[0]->echo->WaitForService(std::chrono::milliseconds(left())))
            return false;
        if (!clients_[0]->act->WaitForActionServer(
                std::chrono::milliseconds(left())))
            return false;
        if (!param_client_->WaitForService(std::chrono::milliseconds(left())))
            return false;
        // Topic path handshake: ping until a pong comes back.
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
            m.seq = 0;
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
        // Let any stragglers from the handshake drain.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        return ok;
    }

    void SetPongCallback(PongCb cb) override {
        std::lock_guard<std::mutex> lk(pong_mu_);
        pong_cb_ = std::move(cb);
    }
    bool PublishPing(const Msg& m) override {
        return ping_writer_->Write(ToChatter(m));
    }
    bool PublishTp(const Msg& m) override {
        return tp_writer_->Write(ToChatter(m));
    }

    void EnsureClients(int n) override {
        std::lock_guard<std::mutex> lk(clients_mu_);
        while (static_cast<int>(clients_.size()) < n) {
            auto c = std::make_unique<ClientCtx>();
            c->node = autolink::CreateNode("bench_client_" +
                                           std::to_string(clients_.size()));
            c->echo = c->node->CreateClient<Chatter, Chatter>(names::kEcho);
            c->act = autolink::action::CreateClient<BenchAction>(
                c->node, names::kAction);
            clients_.push_back(std::move(c));
        }
        // Warm every client with real round trips so discovery races never
        // leak into the measurements.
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
        auto resp = clients_[client]->echo->SendRequest(
            ToChatter(in), std::chrono::seconds((timeout_ms + 999) / 1000));
        if (!resp) return false;
        *out = FromChatter(*resp);
        return true;
    }

    bool CallCtl(const Msg& in, Msg* out, int timeout_ms) override {
        auto resp = ctl_client_->SendRequest(
            ToChatter(in), std::chrono::seconds((timeout_ms + 999) / 1000));
        if (!resp) return false;
        *out = FromChatter(*resp);
        return true;
    }

    std::shared_ptr<void> SendGoal(int client, const Msg& goal, FeedbackCb fb,
                                   int timeout_ms) override {
        ActionClient::SendGoalOptions opts;
        if (fb) {
            opts.feedback_callback =
                [fb](std::shared_ptr<ClientHandle>,
                     std::shared_ptr<const Chatter> f) {
                    fb(FromChatter(*f), NowNs());
                };
        }
        try {
            auto fut = clients_[client]->act->AsyncSendGoal(*ToChatter(goal), opts);
            if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) !=
                std::future_status::ready) {
                return nullptr;
            }
            return fut.get();
        } catch (...) {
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
            clients_[client]->act->AsyncGetResult(
                h, [prom](const ClientHandle::WrappedResult& r) {
                    GoalOutcome o;
                    o.accepted = true;
                    o.code = static_cast<int>(r.code);
                    if (r.result) o.result = FromChatter(*r.result);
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
            auto f = clients_[client]->act->AsyncCancelGoal(
                std::static_pointer_cast<ClientHandle>(token));
            if (f.wait_for(std::chrono::milliseconds(timeout_ms)) !=
                std::future_status::ready) {
                return false;
            }
            return f.get();
        } catch (...) {
            return false;
        }
    }

    bool SetParam(int64_t v) override {
        return param_client_->SetParameter(
            autolink::Parameter(names::kParam, v));
    }
    bool GetParam(int64_t* v) override {
        autolink::Parameter p;
        if (!param_client_->GetParameter(names::kParam, &p)) return false;
        *v = p.AsInt64();
        return true;
    }

    double ColdStartMs() override {
        static int serial = 0;
        const auto t0 = Clock::now();
        auto node = autolink::CreateNode("bench_cold_" + std::to_string(serial++));
        auto cli = node->CreateClient<Chatter, Chatter>(names::kEcho);
        const auto deadline = t0 + std::chrono::seconds(10);
        while (Clock::now() < deadline) {
            if (!cli->WaitForService(std::chrono::milliseconds(50))) continue;
            Msg m;
            m.seq = 1;
            m.size = 16;
            auto resp = cli->SendRequest(ToChatter(m), std::chrono::seconds(1));
            if (resp) {
                return std::chrono::duration<double, std::milli>(Clock::now() - t0)
                    .count();
            }
        }
        return -1;
    }

    SerResult BenchSerialization(size_t size, int iters) override {
        auto msg = ToChatter({1, 2, 3, size});
        std::string wire;
        msg->SerializeToString(&wire);
        std::string buf;
        Chatter out;
        size_t sink = 0;
        const uint64_t t0 = NowNs();
        for (int i = 0; i < iters; ++i) {
            buf.clear();
            msg->SerializeToString(&buf);
            out.ParseFromString(buf);
            sink += out.content().size();
        }
        const uint64_t t1 = NowNs();
        if (sink == 1) std::fputs("", stderr);
        return {static_cast<double>(t1 - t0) / iters, wire.size()};
    }

private:
    struct ClientCtx {
        std::shared_ptr<autolink::Node> node;
        std::shared_ptr<EchoClient> echo;
        std::shared_ptr<ActionClient> act;
    };

    std::shared_ptr<autolink::Node> node_;
    std::shared_ptr<autolink::Writer<Chatter>> ping_writer_, tp_writer_;
    std::shared_ptr<autolink::Reader<Chatter>> pong_reader_;
    std::shared_ptr<EchoClient> ctl_client_;
    std::unique_ptr<autolink::ParameterClient> param_client_;
    std::mutex pong_mu_;
    PongCb pong_cb_;
    std::mutex clients_mu_;
    std::vector<std::unique_ptr<ClientCtx>> clients_;
};

}  // namespace

int main(int argc, char** argv) {
    Args args = ParseArgs(argc, argv);
    if (!autolink::Init(argv[0])) {
        std::fprintf(stderr, "autolink::Init failed\n");
        return 1;
    }
    int rc = 0;
    if (args.role == "server") {
        Responder responder;
        std::fprintf(stderr, "[bench] autolink responder ready\n");
        responder.WaitForShutdown();
    } else {
        std::unique_ptr<Responder> responder;
        if (args.role == "both") responder = std::make_unique<Responder>();
        AutolinkDriver driver;
        if (!driver.WaitForServer(args.cfg.ready_timeout_ms)) {
            std::fprintf(stderr, "[bench] server not reachable\n");
            rc = 2;
        } else {
            Runner runner(&driver, args.cfg);
            EmitResult(args, runner.RunAll("autolink", args.mode,
                                           args.label.empty() ? "autolink"
                                                              : args.label));
            if (args.role == "client") {
                Msg req, resp;
                req.seq = kCtlShutdown;
                driver.CallCtl(req, &resp, 2000);
            }
        }
    }
    autolink::Clear();
    std::fflush(nullptr);
    _exit(rc);  // skip static teardown races in the scheduler threads
}
