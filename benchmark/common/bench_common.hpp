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

// Middleware-agnostic benchmark harness shared by the autolink and ROS 2
// back-ends. Every scenario below is written exactly once against the abstract
// `Driver` interface, so both middlewares are measured with identical
// methodology, payloads, iteration counts and statistics.
//
// Wire model (identical on both sides, "Blob" = autolink Chatter):
//   Blob { uint64 seq; uint64 stamp; uint64 aux; bytes data; }
//
// Responder endpoints (hosted in the same process or in a second process):
//   topic   /bench/ping  -> echoed on /bench/pong       (latency ping-pong)
//   topic   /bench/tp    -> counted                      (throughput sink)
//   service /bench/echo  -> response == request          (RPC latency)
//   service /bench/ctl   -> reset/read counters/shutdown (orchestration)
//   action  /bench/act   -> goal.seq selects the behaviour (see GoalMode)
//   param   bench_int    -> parameter get/set latency
#pragma once

#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace bench {

using Clock = std::chrono::steady_clock;

inline uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch())
            .count());
}

// ---------------------------------------------------------------------------
// Protocol constants
// ---------------------------------------------------------------------------
namespace names {
constexpr const char* kPing = "/bench/ping";
constexpr const char* kPong = "/bench/pong";
constexpr const char* kTp = "/bench/tp";
constexpr const char* kEcho = "/bench/echo";
constexpr const char* kCtl = "/bench/ctl";
constexpr const char* kAction = "/bench/act";
constexpr const char* kParam = "bench_int";
constexpr const char* kResponderNode = "bench_responder";
}  // namespace names

enum GoalMode : uint64_t {
    kModeImmediate = 0,      // succeed right away, result echoes the goal
    kModeFeedbackBurst = 1,  // publish `aux` feedbacks back-to-back, succeed
    kModeWaitCancel = 2,     // run until a cancel request arrives
    kModeDelayed = 3,        // sleep `aux` ms, succeed (deferred GetResult)
};

enum CtlCmd : uint64_t {
    kCtlReset = 1,     // reset throughput sink counters
    kCtlRead = 2,      // seq=count stamp=first_arrival_ns aux=last_arrival_ns
    kCtlRss = 3,       // seq=rss_kb aux=peak_rss_kb
    kCtlShutdown = 99  // responder exits
};

struct Msg {
    uint64_t seq = 0;
    uint64_t stamp = 0;
    uint64_t aux = 0;
    size_t size = 0;  // payload bytes
};

struct GoalOutcome {
    bool accepted = false;
    bool timed_out = false;
    int code = 0;  // 4 SUCCEEDED, 5 CANCELED, 6 ABORTED
    Msg result;
    uint64_t recv_ns = 0;  // when the result callback fired
};

using FeedbackCb = std::function<void(const Msg&, uint64_t recv_ns)>;
using PongCb = std::function<void(const Msg&, uint64_t recv_ns)>;

struct SerResult {
    double ns_per_op = 0;  // serialize + deserialize of one message
    size_t wire_bytes = 0;
};

// ---------------------------------------------------------------------------
// Middleware abstraction implemented by each back-end
// ---------------------------------------------------------------------------
class Driver
{
public:
    virtual ~Driver() = default;
    // Blocks until topics, services, action and parameters are all reachable.
    virtual bool WaitForServer(int timeout_ms) = 0;
    virtual void SetPongCallback(PongCb cb) = 0;
    virtual bool PublishPing(const Msg& m) = 0;
    virtual bool PublishTp(const Msg& m) = 0;
    // Creates (and warms up with a real round trip) service+action clients
    // [0, n). Clients are never destroyed: levels are run in ascending order so
    // every existing client is active in the level being measured.
    virtual void EnsureClients(int n) = 0;
    virtual bool CallEcho(int client, const Msg& in, Msg* out,
                          int timeout_ms) = 0;
    virtual bool CallCtl(const Msg& in, Msg* out, int timeout_ms) = 0;
    // Blocks until accepted/rejected; returns null when not accepted.
    virtual std::shared_ptr<void> SendGoal(int client, const Msg& goal,
                                           FeedbackCb fb, int timeout_ms) = 0;
    virtual std::future<GoalOutcome> GetResult(
        int client, const std::shared_ptr<void>& token, int timeout_ms) = 0;
    // Blocks until the cancel RPC is acknowledged; true when accepted.
    virtual bool Cancel(int client, const std::shared_ptr<void>& token,
                        int timeout_ms) = 0;
    virtual bool SetParam(int64_t v) = 0;
    virtual bool GetParam(int64_t* v) = 0;
    // Creates a brand-new node + client and returns the milliseconds until
    // the first echo RPC succeeds (discovery + first-call cost).
    virtual double ColdStartMs() = 0;
    virtual SerResult BenchSerialization(size_t size, int iters) = 0;
};

// ---------------------------------------------------------------------------
// Single-thread deadline watchdog so blocking `future.get()` calls in the
// scenarios can never hang the benchmark when a middleware drops a response.
// ---------------------------------------------------------------------------
class Watchdog
{
public:
    static Watchdog& Instance() {
        static Watchdog w;
        return w;
    }
    // `fn` runs on the watchdog thread once the deadline passes. Keep it
    // cheap and make it tolerate "already completed" (e.g. weak_ptr expired).
    void Add(int timeout_ms, std::function<void()> fn) {
        std::lock_guard<std::mutex> lk(mu_);
        items_.emplace(Clock::now() + std::chrono::milliseconds(timeout_ms),
                       std::move(fn));
        cv_.notify_all();
    }

private:
    Watchdog() : th_([this] { Loop(); }) {}
    ~Watchdog() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
            cv_.notify_all();
        }
        th_.join();
    }
    void Loop() {
        std::unique_lock<std::mutex> lk(mu_);
        while (!stop_) {
            if (items_.empty()) {
                cv_.wait(lk);
                continue;
            }
            auto it = items_.begin();
            if (Clock::now() < it->first) {
                cv_.wait_until(lk, it->first);
                continue;
            }
            auto fn = std::move(it->second);
            items_.erase(it);
            lk.unlock();
            fn();
            lk.lock();
        }
    }
    std::mutex mu_;
    std::condition_variable cv_;
    std::multimap<Clock::time_point, std::function<void()>> items_;
    bool stop_ = false;
    std::thread th_;
};

// Creates a promise whose future resolves with `timeout_value` if nobody
// fulfils it within `timeout_ms`.
template <typename T>
std::shared_ptr<std::promise<T>> MakeGuardedPromise(int timeout_ms,
                                                    T timeout_value) {
    auto p = std::make_shared<std::promise<T>>();
    std::weak_ptr<std::promise<T>> w = p;
    Watchdog::Instance().Add(timeout_ms, [w, timeout_value]() {
        if (auto sp = w.lock()) {
            try {
                sp->set_value(timeout_value);
            } catch (const std::future_error&) {
            }
        }
    });
    return p;
}

// ---------------------------------------------------------------------------
// Statistics / JSON helpers
// ---------------------------------------------------------------------------
struct Stats {
    std::vector<double> v;  // nanoseconds
    void Add(double ns) { v.push_back(ns); }
    size_t n() const { return v.size(); }
    double Pct(double p) const {
        if (v.empty()) return 0;
        std::vector<double> s(v);
        std::sort(s.begin(), s.end());
        size_t idx = static_cast<size_t>(std::ceil(p * s.size()));
        idx = idx == 0 ? 0 : idx - 1;
        return s[std::min(idx, s.size() - 1)];
    }
    double Mean() const {
        if (v.empty()) return 0;
        double t = 0;
        for (double x : v) t += x;
        return t / static_cast<double>(v.size());
    }
    double Min() const {
        return v.empty() ? 0 : *std::min_element(v.begin(), v.end());
    }
    double Max() const {
        return v.empty() ? 0 : *std::max_element(v.begin(), v.end());
    }
};

inline std::string Num(double x) {
    char buf[64];
    if (!std::isfinite(x)) x = 0;
    std::snprintf(buf, sizeof(buf), "%.4f", x);
    return buf;
}

inline std::string StatsJson(const Stats& s) {
    std::ostringstream o;
    o << "{\"n\":" << s.n() << ",\"mean_us\":" << Num(s.Mean() / 1e3)
      << ",\"p50_us\":" << Num(s.Pct(0.50) / 1e3)
      << ",\"p90_us\":" << Num(s.Pct(0.90) / 1e3)
      << ",\"p99_us\":" << Num(s.Pct(0.99) / 1e3)
      << ",\"min_us\":" << Num(s.Min() / 1e3)
      << ",\"max_us\":" << Num(s.Max() / 1e3) << "}";
    return o.str();
}

inline std::string SizeLabel(size_t s) {
    if (s >= (1u << 20)) return std::to_string(s >> 20) + "MB";
    if (s >= 1024) return std::to_string(s >> 10) + "KB";
    return std::to_string(s) + "B";
}

inline uint64_t RssKb() {
    std::ifstream f("/proc/self/statm");
    uint64_t pages = 0, rss = 0;
    f >> pages >> rss;
    return rss * static_cast<uint64_t>(sysconf(_SC_PAGESIZE)) / 1024;
}

inline uint64_t PeakRssKb() {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return static_cast<uint64_t>(ru.ru_maxrss);
}

// ---------------------------------------------------------------------------
// Throughput sink bookkeeping used by both responders
// ---------------------------------------------------------------------------
struct SinkCounters {
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> first_ns{0};
    std::atomic<uint64_t> last_ns{0};
    void Reset() {
        count.store(0);
        first_ns.store(0);
        last_ns.store(0);
    }
    void OnMessage() {
        const uint64_t now = NowNs();
        uint64_t expected = 0;
        first_ns.compare_exchange_strong(expected, now);
        last_ns.store(now, std::memory_order_relaxed);
        count.fetch_add(1, std::memory_order_acq_rel);
    }
};

// Shared handling of the control service for both responders. Returns true
// when the responder must shut down.
inline bool HandleCtl(const Msg& req, SinkCounters* sink, Msg* resp) {
    *resp = Msg();
    resp->seq = req.seq;
    switch (req.seq) {
        case kCtlReset:
            sink->Reset();
            break;
        case kCtlRead:
            resp->seq = sink->count.load(std::memory_order_acquire);
            resp->stamp = sink->first_ns.load();
            resp->aux = sink->last_ns.load();
            break;
        case kCtlRss:
            resp->seq = RssKb();
            resp->aux = PeakRssKb();
            break;
        case kCtlShutdown:
            return true;
        default:
            break;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
struct Config {
    bool quick = false;
    std::string only;  // comma separated scenario filter; empty = all
    int ready_timeout_ms = 30000;

    double scale() const { return quick ? 0.2 : 1.0; }
    int N(int full) const { return std::max(20, static_cast<int>(full * scale())); }
    double Seconds(double full) const { return quick ? full * 0.4 : full; }
    bool Enabled(const std::string& name) const {
        if (only.empty()) return true;
        std::stringstream ss(only);
        std::string tok;
        while (std::getline(ss, tok, ',')) {
            if (tok == name) return true;
        }
        return false;
    }
};

// ---------------------------------------------------------------------------
// Scenario runner
// ---------------------------------------------------------------------------
class Runner
{
public:
    Runner(Driver* d, const Config& c) : d_(d), cfg_(c) {}

    std::string RunAll(const std::string& backend, const std::string& mode,
                       const std::string& label) {
        std::ostringstream out;
        out << "{\"backend\":\"" << backend << "\",\"label\":\"" << label
            << "\",\"mode\":\"" << mode << "\",\"quick\":"
            << (cfg_.quick ? "true" : "false");
        Section(&out, "pubsub_latency", &Runner::PubSubLatency);
        Section(&out, "pubsub_throughput", &Runner::PubSubThroughput);
        Section(&out, "service_latency", &Runner::ServiceLatency);
        Section(&out, "service_throughput", &Runner::ServiceThroughput);
        Section(&out, "action_latency", &Runner::ActionLatency);
        Section(&out, "action_deferred", &Runner::ActionDeferred);
        Section(&out, "action_feedback", &Runner::ActionFeedback);
        Section(&out, "action_cancel", &Runner::ActionCancel);
        Section(&out, "action_throughput", &Runner::ActionThroughput);
        Section(&out, "param_latency", &Runner::ParamLatency);
        Section(&out, "coldstart", &Runner::ColdStart);
        Section(&out, "serialization", &Runner::Serialization);
        Msg req, resp;
        req.seq = kCtlRss;
        uint64_t responder_rss = 0, responder_peak = 0;
        if (d_->CallCtl(req, &resp, 3000)) {
            responder_rss = resp.seq;
            responder_peak = resp.aux;
        }
        out << ",\"rss_kb\":{\"driver\":" << RssKb()
            << ",\"driver_peak\":" << PeakRssKb()
            << ",\"responder\":" << responder_rss
            << ",\"responder_peak\":" << responder_peak << "}";
        out << "}\n";
        return out.str();
    }

private:
    using Fn = std::string (Runner::*)();

    void Section(std::ostringstream* out, const std::string& name, Fn fn) {
        if (!cfg_.Enabled(name)) return;
        std::fprintf(stderr, "[bench] %-20s ...", name.c_str());
        std::fflush(stderr);
        const auto t0 = Clock::now();
        std::string body;
        try {
            body = (this->*fn)();
        } catch (const std::exception& e) {
            body = std::string("{\"error\":\"") + e.what() + "\"}";
        }
        const double sec =
            std::chrono::duration<double>(Clock::now() - t0).count();
        std::fprintf(stderr, " done (%.1fs)\n", sec);
        *out << ",\"" << name << "\":" << body;
    }

    static std::string Join(const std::vector<std::string>& items) {
        std::string s = "[";
        for (size_t i = 0; i < items.size(); ++i) {
            if (i) s += ",";
            s += items[i];
        }
        return s + "]";
    }

    // --- pub/sub latency (ping-pong, one-way = RTT / 2) --------------------
    std::string PubSubLatency() {
        struct Case { size_t size; int n; };
        const Case cases[] = {{16, 3000}, {1024, 3000}, {65536, 1500},
                              {1048576, 400}};
        std::mutex mu;
        std::condition_variable cv;
        uint64_t last_seq = ~0ULL;
        uint64_t recv_ns = 0;
        d_->SetPongCallback([&](const Msg& m, uint64_t rn) {
            std::lock_guard<std::mutex> lk(mu);
            last_seq = m.seq;
            recv_ns = rn;
            cv.notify_all();
        });
        std::vector<std::string> items;
        uint64_t seq = 1;
        for (const auto& c : cases) {
            Stats st;
            int lost = 0;
            const int n = cfg_.N(c.n);
            const int warm = 50;
            for (int i = 0; i < n + warm; ++i) {
                Msg m;
                m.seq = seq++;
                m.size = c.size;
                m.stamp = NowNs();
                if (!d_->PublishPing(m)) { ++lost; continue; }
                std::unique_lock<std::mutex> lk(mu);
                if (!cv.wait_for(lk, std::chrono::seconds(2),
                                 [&] { return last_seq == m.seq; })) {
                    ++lost;
                    continue;
                }
                if (i >= warm) st.Add((recv_ns - m.stamp) / 2.0);
            }
            items.push_back("{\"size\":" + std::to_string(c.size) +
                            ",\"lost\":" + std::to_string(lost) +
                            ",\"oneway\":" + StatsJson(st) + "}");
        }
        d_->SetPongCallback(nullptr);
        return Join(items);
    }

    // --- pub/sub throughput -------------------------------------------------
    std::string PubSubThroughput() {
        struct Case { size_t size; int n; };
        const Case cases[] = {{1024, 20000}, {65536, 4000}, {1048576, 400}};
        std::vector<std::string> items;
        for (const auto& c : cases) {
            const int n = cfg_.N(c.n);
            Msg req, resp;
            req.seq = kCtlReset;
            d_->CallCtl(req, &resp, 5000);
            const uint64_t t_start = NowNs();
            uint64_t sent_fail = 0;
            for (int i = 0; i < n; ++i) {
                Msg m;
                m.seq = static_cast<uint64_t>(i + 1);
                m.size = c.size;
                m.stamp = NowNs();
                if (!d_->PublishTp(m)) ++sent_fail;
            }
            const uint64_t t_sent = NowNs();
            // Wait until the receiver stops making progress.
            uint64_t count = 0, last_ns = 0, prev = ~0ULL;
            int stall = 0;
            const auto deadline = Clock::now() + std::chrono::seconds(20);
            while (Clock::now() < deadline) {
                req.seq = kCtlRead;
                if (d_->CallCtl(req, &resp, 5000)) {
                    count = resp.seq;
                    last_ns = resp.aux;
                }
                if (count >= static_cast<uint64_t>(n)) break;
                stall = (count == prev) ? stall + 1 : 0;
                prev = count;
                if (stall >= 15) break;  // ~300 ms without progress
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            const double dur_s =
                last_ns > t_start ? (last_ns - t_start) / 1e9 : 0.0;
            const double msgs_per_s = dur_s > 0 ? count / dur_s : 0;
            const double mb_per_s = msgs_per_s * c.size / (1024.0 * 1024.0);
            const double send_s = (t_sent - t_start) / 1e9;
            items.push_back(
                "{\"size\":" + std::to_string(c.size) +
                ",\"sent\":" + std::to_string(n) +
                ",\"received\":" + std::to_string(count) +
                ",\"delivery_pct\":" + Num(100.0 * count / n) +
                ",\"msgs_per_s\":" + Num(msgs_per_s) +
                ",\"mb_per_s\":" + Num(mb_per_s) +
                ",\"send_msgs_per_s\":" + Num(send_s > 0 ? n / send_s : 0) +
                ",\"send_failures\":" + std::to_string(sent_fail) + "}");
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        return Join(items);
    }

    // --- service latency ----------------------------------------------------
    std::string ServiceLatency() {
        struct Case { size_t size; int n; };
        const Case cases[] = {{16, 2000}, {1024, 2000}, {65536, 1000},
                              {1048576, 300}};
        d_->EnsureClients(1);
        std::vector<std::string> items;
        uint64_t seq = 1;
        for (const auto& c : cases) {
            Stats st;
            int failed = 0;
            const int n = cfg_.N(c.n);
            for (int i = 0; i < n + 50; ++i) {
                Msg in, out;
                in.seq = seq++;
                in.size = c.size;
                const uint64_t t0 = NowNs();
                if (!d_->CallEcho(0, in, &out, 3000) || out.seq != in.seq) {
                    ++failed;
                    continue;
                }
                if (i >= 50) st.Add(static_cast<double>(NowNs() - t0));
            }
            items.push_back("{\"size\":" + std::to_string(c.size) +
                            ",\"failed\":" + std::to_string(failed) +
                            ",\"rtt\":" + StatsJson(st) + "}");
        }
        return Join(items);
    }

    // --- service throughput (N concurrent clients, 64 B) -------------------
    std::string ServiceThroughput() {
        const int levels[] = {1, 4, 16};
        std::vector<std::string> items;
        for (int clients : levels) {
            d_->EnsureClients(clients);
            const double secs = cfg_.Seconds(2.0);
            std::atomic<bool> stop{false};
            std::vector<Stats> per(clients);
            std::vector<std::thread> th;
            std::atomic<uint64_t> fails{0};
            for (int t = 0; t < clients; ++t) {
                th.emplace_back([&, t]() {
                    uint64_t s = 1;
                    while (!stop.load(std::memory_order_relaxed)) {
                        Msg in, out;
                        in.seq = s++;
                        in.size = 64;
                        const uint64_t t0 = NowNs();
                        if (d_->CallEcho(t, in, &out, 1000)) {
                            per[t].Add(static_cast<double>(NowNs() - t0));
                        } else {
                            ++fails;
                        }
                    }
                });
            }
            const uint64_t t0 = NowNs();
            std::this_thread::sleep_for(
                std::chrono::duration<double>(secs));
            stop.store(true);
            // Rate over the nominal window: a worker stuck in a (rare) timed
            // out call must not stretch the denominator.
            const double el = (NowNs() - t0) / 1e9;
            for (auto& x : th) x.join();
            Stats all;
            for (auto& s : per) all.v.insert(all.v.end(), s.v.begin(), s.v.end());
            items.push_back("{\"clients\":" + std::to_string(clients) +
                            ",\"req_per_s\":" + Num(all.n() / el) +
                            ",\"failed\":" + std::to_string(fails.load()) +
                            ",\"rtt\":" + StatsJson(all) + "}");
        }
        return Join(items);
    }

    // --- action: serial goal -> result --------------------------------------
    std::string ActionLatency() {
        d_->EnsureClients(1);
        const int n = cfg_.N(1000);
        Stats accept, total;
        int failed = 0;
        for (int i = 0; i < n + 30; ++i) {
            Msg g;
            g.seq = kModeImmediate;
            g.size = 64;
            const uint64_t t0 = NowNs();
            auto token = d_->SendGoal(0, g, nullptr, 5000);
            const uint64_t t1 = NowNs();
            if (!token) { ++failed; continue; }
            auto out = d_->GetResult(0, token, 5000).get();
            if (out.timed_out || out.code != 4) { ++failed; continue; }
            if (i >= 30) {
                accept.Add(static_cast<double>(t1 - t0));
                total.Add(static_cast<double>(out.recv_ns - t0));
            }
        }
        return "{\"failed\":" + std::to_string(failed) +
               ",\"accept\":" + StatsJson(accept) +
               ",\"total\":" + StatsJson(total) + "}";
    }

    // --- action: deferred completion latency --------------------------------
    // The server completes the goal `aux` ms after accepting it and stamps the
    // completion time inside the result; we measure completion -> callback.
    std::string ActionDeferred() {
        d_->EnsureClients(1);
        const int n = cfg_.N(150);
        Stats lat;
        int failed = 0;
        for (int i = 0; i < n; ++i) {
            Msg g;
            g.seq = kModeDelayed;
            g.aux = 20;
            g.size = 64;
            auto token = d_->SendGoal(0, g, nullptr, 5000);
            if (!token) { ++failed; continue; }
            auto out = d_->GetResult(0, token, 5000).get();
            if (out.timed_out || out.code != 4) { ++failed; continue; }
            lat.Add(static_cast<double>(out.recv_ns) -
                    static_cast<double>(out.result.stamp));
        }
        return "{\"failed\":" + std::to_string(failed) +
               ",\"delay_ms\":20,\"completion_to_result\":" + StatsJson(lat) +
               "}";
    }

    // --- action: feedback burst ---------------------------------------------
    std::string ActionFeedback() {
        d_->EnsureClients(1);
        const int k = cfg_.N(1000);
        std::mutex mu;
        Stats lat;
        std::atomic<int> received{0};
        Msg g;
        g.seq = kModeFeedbackBurst;
        g.aux = static_cast<uint64_t>(k);
        g.size = 64;
        auto token = d_->SendGoal(
            0, g,
            [&](const Msg& fb, uint64_t rn) {
                std::lock_guard<std::mutex> lk(mu);
                lat.Add(static_cast<double>(rn) - static_cast<double>(fb.stamp));
                received.fetch_add(1);
            },
            5000);
        if (!token) return "{\"error\":\"goal rejected\"}";
        auto out = d_->GetResult(0, token, 10000).get();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::lock_guard<std::mutex> lk(mu);
        return "{\"sent\":" + std::to_string(k) +
               ",\"received\":" + std::to_string(received.load()) +
               ",\"delivery_pct\":" + Num(100.0 * received.load() / k) +
               ",\"result_code\":" + std::to_string(out.code) +
               ",\"latency\":" + StatsJson(lat) + "}";
    }

    // --- action: cancel latency ---------------------------------------------
    std::string ActionCancel() {
        d_->EnsureClients(1);
        const int n = cfg_.N(100);
        Stats ack, done;
        int failed = 0;
        for (int i = 0; i < n; ++i) {
            Msg g;
            g.seq = kModeWaitCancel;
            g.size = 64;
            auto token = d_->SendGoal(0, g, nullptr, 5000);
            if (!token) { ++failed; continue; }
            auto res_fut = d_->GetResult(0, token, 10000);
            const uint64_t t0 = NowNs();
            if (!d_->Cancel(0, token, 5000)) {
                ++failed;
                continue;
            }
            const uint64_t t_ack = NowNs();
            auto out = res_fut.get();
            if (out.timed_out || out.code != 5) { ++failed; continue; }
            ack.Add(static_cast<double>(t_ack - t0));
            done.Add(static_cast<double>(out.recv_ns - t0));
        }
        return "{\"failed\":" + std::to_string(failed) +
               ",\"cancel_ack\":" + StatsJson(ack) +
               ",\"cancel_to_canceled\":" + StatsJson(done) + "}";
    }

    // --- action: multi-client goal throughput -------------------------------
    std::string ActionThroughput() {
        const int levels[] = {1, 2, 4, 8};
        std::vector<std::string> items;
        for (int clients : levels) {
            d_->EnsureClients(clients);
            const double secs = cfg_.Seconds(2.0);
            std::atomic<bool> stop{false};
            std::vector<Stats> per(clients);
            std::atomic<uint64_t> fails{0};
            std::vector<std::thread> th;
            for (int t = 0; t < clients; ++t) {
                th.emplace_back([&, t]() {
                    while (!stop.load(std::memory_order_relaxed)) {
                        Msg g;
                        g.seq = kModeImmediate;
                        g.size = 64;
                        const uint64_t t0 = NowNs();
                        auto token = d_->SendGoal(t, g, nullptr, 1000);
                        if (!token) { ++fails; continue; }
                        auto out = d_->GetResult(t, token, 1000).get();
                        if (out.timed_out || out.code != 4) { ++fails; continue; }
                        per[t].Add(static_cast<double>(out.recv_ns - t0));
                    }
                });
            }
            const uint64_t t0 = NowNs();
            std::this_thread::sleep_for(std::chrono::duration<double>(secs));
            stop.store(true);
            // Rate over the nominal window: a worker stuck in a (rare) timed
            // out call must not stretch the denominator.
            const double el = (NowNs() - t0) / 1e9;
            for (auto& x : th) x.join();
            Stats all;
            for (auto& s : per) all.v.insert(all.v.end(), s.v.begin(), s.v.end());
            items.push_back("{\"clients\":" + std::to_string(clients) +
                            ",\"goals_per_s\":" + Num(all.n() / el) +
                            ",\"failed\":" + std::to_string(fails.load()) +
                            ",\"total\":" + StatsJson(all) + "}");
        }
        return Join(items);
    }

    // --- parameters ---------------------------------------------------------
    std::string ParamLatency() {
        const int n = cfg_.N(500);
        Stats set_st, get_st;
        int failed = 0;
        for (int i = 0; i < n + 20; ++i) {
            uint64_t t0 = NowNs();
            if (!d_->SetParam(i)) { ++failed; continue; }
            const double s = static_cast<double>(NowNs() - t0);
            int64_t v = -1;
            t0 = NowNs();
            if (!d_->GetParam(&v) || v != i) { ++failed; continue; }
            const double g = static_cast<double>(NowNs() - t0);
            if (i >= 20) { set_st.Add(s); get_st.Add(g); }
        }
        return "{\"failed\":" + std::to_string(failed) +
               ",\"set\":" + StatsJson(set_st) +
               ",\"get\":" + StatsJson(get_st) + "}";
    }

    // --- cold start: new node + client -> first successful RPC -------------
    std::string ColdStart() {
        const int reps = cfg_.quick ? 3 : 10;
        std::vector<double> ms;
        for (int i = 0; i < reps; ++i) {
            const double v = d_->ColdStartMs();
            if (v > 0) ms.push_back(v);
        }
        std::sort(ms.begin(), ms.end());
        std::string arr = "[";
        for (size_t i = 0; i < ms.size(); ++i) {
            if (i) arr += ",";
            arr += Num(ms[i]);
        }
        arr += "]";
        const double med = ms.empty() ? 0 : ms[ms.size() / 2];
        return "{\"median_ms\":" + Num(med) + ",\"samples_ms\":" + arr + "}";
    }

    // --- serialization micro-benchmark --------------------------------------
    std::string Serialization() {
        struct Case { size_t size; int iters; };
        const Case cases[] = {{64, 200000}, {1024, 100000}, {65536, 5000},
                              {1048576, 400}};
        std::vector<std::string> items;
        for (const auto& c : cases) {
            auto r = d_->BenchSerialization(c.size, cfg_.N(c.iters));
            items.push_back("{\"size\":" + std::to_string(c.size) +
                            ",\"ns_per_op\":" + Num(r.ns_per_op) +
                            ",\"wire_bytes\":" + std::to_string(r.wire_bytes) +
                            "}");
        }
        return Join(items);
    }

    Driver* d_;
    Config cfg_;
};

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------
struct Args {
    std::string role = "both";  // both | server | client
    std::string mode = "inproc";
    std::string label;
    std::string out;
    bool ipc = false;  // ROS 2 only: rclcpp intra-process comms
    Config cfg;
};

inline Args ParseArgs(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        const std::string s = argv[i];
        auto val = [&](const char* key) -> const char* {
            const size_t n = std::strlen(key);
            return s.compare(0, n, key) == 0 ? s.c_str() + n : nullptr;
        };
        if (const char* v = val("--role=")) a.role = v;
        else if (const char* v2 = val("--mode=")) a.mode = v2;
        else if (const char* v3 = val("--label=")) a.label = v3;
        else if (const char* v4 = val("--out=")) a.out = v4;
        else if (const char* v5 = val("--only=")) a.cfg.only = v5;
        else if (s == "--quick") a.cfg.quick = true;
        else if (s == "--ipc") a.ipc = true;
    }
    return a;
}

// Writes JSON to --out (or stdout).
inline void EmitResult(const Args& a, const std::string& json) {
    if (a.out.empty()) {
        std::fputs(json.c_str(), stdout);
        return;
    }
    std::ofstream f(a.out);
    f << json;
}

}  // namespace bench
