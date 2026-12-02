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

// Cross-process benchmark comparing autolink's legacy Protobuf double-copy SHM
// path against the new iceoryx-style zero-copy Loan/Publish/Take path across
// payload sizes up to 10 MiB (measuring p50 / p99 / p999 one-way latency).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "autolink/autolink.hpp"
#include "autolink/init.hpp"
#include "autolink/message/zero_copy_buffer.hpp"
#include "autolink/proto/unit_test.pb.h"
#include "autolink/transport/qos/qos_profile_conf.hpp"

using autolink::message::ZeroCopyBuffer;
using autolink::proto::Chatter;

namespace {

uint64_t NowNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

struct Stats {
    double p50_us = 0;
    double p99_us = 0;
    double p999_us = 0;
    double min_us = 0;
    double max_us = 0;
};

Stats Summarize(std::vector<double> samples) {
    Stats s;
    if (samples.empty()) return s;
    std::sort(samples.begin(), samples.end());
    auto pct = [&](double p) {
        size_t idx = static_cast<size_t>(p * (samples.size() - 1));
        return samples[idx];
    };
    s.p50_us = pct(0.50);
    s.p99_us = pct(0.99);
    s.p999_us = pct(0.999);
    s.min_us = samples.front();
    s.max_us = samples.back();
    return s;
}

void RunServer() {
    auto node = autolink::CreateNode("zc_bench_server");

    // 1. Legacy Protobuf double-copy echo
    auto pb_pong = node->CreateWriter<Chatter>("/zc_bench/pb_pong");
    auto pb_ping = node->CreateReader<Chatter>(
        "/zc_bench/pb_ping",
        [&](const std::shared_ptr<Chatter>& m) { pb_pong->Write(m); });

    // 2. Zero-copy Loan/Publish/Take echo (zero serialization, zero copy)
    auto zc_pong = node->CreateWriter<ZeroCopyBuffer>("/zc_bench/zc_pong");
    auto zc_ping = node->CreateReader<ZeroCopyBuffer>(
        "/zc_bench/zc_ping",
        [&](const std::shared_ptr<ZeroCopyBuffer>& m) {
            auto loan = zc_pong->Loan(m->size());
            if (!loan) return;
            loan->set_seq(m->seq());
            loan->set_timestamp(m->timestamp());
            loan->set_aux(m->aux());
            // Touch header/sentinel bytes without copying the whole 10 MiB:
            // models zero-copy producer writing directly into loaned SHM chunk.
            if (m->size() > 0) {
                loan->data()[0] = m->data()[0];
                loan->data()[m->size() - 1] = m->data()[m->size() - 1];
            }
            zc_pong->Publish(std::move(loan));
        });

    (void)pb_ping;
    (void)zc_ping;
    while (autolink::OK()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void RunClient() {
    auto node = autolink::CreateNode("zc_bench_client");

    auto pb_ping = node->CreateWriter<Chatter>("/zc_bench/pb_ping");
    auto zc_ping = node->CreateWriter<ZeroCopyBuffer>("/zc_bench/zc_ping");

    std::mutex mu;
    std::condition_variable cv;
    bool got = false;
    uint64_t recv_seq = 0;

    auto pb_pong = node->CreateReader<Chatter>(
        "/zc_bench/pb_pong", [&](const std::shared_ptr<Chatter>& m) {
            std::lock_guard<std::mutex> lk(mu);
            recv_seq = m->seq();
            got = true;
            cv.notify_one();
        });
    auto zc_pong = node->CreateReader<ZeroCopyBuffer>(
        "/zc_bench/zc_pong", [&](const std::shared_ptr<ZeroCopyBuffer>& m) {
            std::lock_guard<std::mutex> lk(mu);
            recv_seq = m->seq();
            got = true;
            cv.notify_one();
        });
    (void)pb_pong;
    (void)zc_pong;

    // Wait for discovery handshake on both channels
    for (int i = 0; i < 50; ++i) {
        auto m = std::make_shared<Chatter>();
        m->set_seq(0);
        m->mutable_content()->assign(16, 'a');
        pb_ping->Write(m);
        std::unique_lock<std::mutex> lk(mu);
        if (cv.wait_for(lk, std::chrono::milliseconds(100), [&] { return got; })) {
            got = false;
            break;
        }
    }
    for (int i = 0; i < 50; ++i) {
        auto loan = zc_ping->Loan(16);
        if (loan) {
            loan->set_seq(0);
            zc_ping->Publish(std::move(loan));
        }
        std::unique_lock<std::mutex> lk(mu);
        if (cv.wait_for(lk, std::chrono::milliseconds(100), [&] { return got; })) {
            got = false;
            break;
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const std::vector<size_t> sizes = {
        64,
        64 * 1024,
        1024 * 1024,
        4 * 1024 * 1024,
        10 * 1024 * 1024,
    };

    std::printf(
        "\n%-10s | %-28s | %-28s | %s\n",
        "Payload", "Protobuf SHM (p50/p99/p999)",
        "ZeroCopy Loan (p50/p99/p999)", "Speedup (p50)");
    std::printf(
        "-----------+------------------------------+------------------------------+--------------\n");

    uint64_t seq = 1;
    for (size_t sz : sizes) {
        const int warmup = (sz >= 4 * 1024 * 1024) ? 10 : 30;
        const int iters = (sz >= 4 * 1024 * 1024) ? 80 : 300;

        // 1. Legacy Protobuf double-copy SHM
        std::vector<double> pb_us;
        pb_us.reserve(iters);
        for (int i = -warmup; i < iters; ++i) {
            const uint64_t cur = seq++;
            auto m = std::make_shared<Chatter>();
            m->set_seq(cur);
            m->mutable_content()->assign(sz, 'x');
            const uint64_t t0 = NowNs();
            pb_ping->Write(m);
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait_for(lk, std::chrono::seconds(5),
                            [&] { return got && recv_seq == cur; });
                got = false;
            }
            const uint64_t t1 = NowNs();
            if (i >= 0) {
                pb_us.push_back(static_cast<double>(t1 - t0) / 2000.0);
            }
        }
        Stats pb_s = Summarize(pb_us);

        // 2. Zero-copy Loan / Publish / Take SHM
        std::vector<double> zc_us;
        zc_us.reserve(iters);
        for (int i = -warmup; i < iters; ++i) {
            const uint64_t cur = seq++;
            const uint64_t t0 = NowNs();
            auto loan = zc_ping->Loan(sz);
            if (!loan) {
                std::fprintf(stderr, "Loan(%zu) failed!\n", sz);
                break;
            }
            loan->set_seq(cur);
            if (sz > 0) {
                loan->data()[0] = static_cast<uint8_t>(cur & 0xFF);
                loan->data()[sz - 1] = static_cast<uint8_t>((cur >> 8) & 0xFF);
            }
            zc_ping->Publish(std::move(loan));
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait_for(lk, std::chrono::seconds(5),
                            [&] { return got && recv_seq == cur; });
                got = false;
            }
            const uint64_t t1 = NowNs();
            if (i >= 0) {
                zc_us.push_back(static_cast<double>(t1 - t0) / 2000.0);
            }
        }
        Stats zc_s = Summarize(zc_us);

        char sz_label[32];
        if (sz >= 1024 * 1024) {
            std::snprintf(sz_label, sizeof(sz_label), "%zu MiB",
                          sz / (1024 * 1024));
        } else if (sz >= 1024) {
            std::snprintf(sz_label, sizeof(sz_label), "%zu KiB", sz / 1024);
        } else {
            std::snprintf(sz_label, sizeof(sz_label), "%zu B", sz);
        }
        std::printf("%-10s | %7.1f / %7.1f / %7.1f us | %7.1f / %7.1f / %7.1f us | %8.1fx\n",
                    sz_label, pb_s.p50_us, pb_s.p99_us, pb_s.p999_us,
                    zc_s.p50_us, zc_s.p99_us, zc_s.p999_us,
                    pb_s.p50_us / std::max(0.01, zc_s.p50_us));
        std::fflush(stdout);
    }
}

}  // namespace

int main(int argc, char** argv) {
    autolink::Init(argv[0]);
    std::string role = "client";
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--role=server") role = "server";
    }
    if (role == "server") {
        RunServer();
    } else {
        RunClient();
    }
    autolink::Clear();
    return 0;
}
