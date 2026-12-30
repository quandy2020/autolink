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

#include "autolink/init.hpp"

#include <libgen.h>
#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>

#include "autolink/binary.hpp"
#include "autolink/common/file.hpp"
#include "autolink/common/global_data.hpp"
#include "autolink/data/data_dispatcher.hpp"
#include "autolink/logger/async_logger.hpp"
#include "autolink/logger/log_rosout_bridge.hpp"
#include "autolink/node/node.hpp"
#include "autolink/proto/clock.pb.h"
#include "autolink/scheduler/scheduler.hpp"
#include "autolink/service_discovery/topology_manager.hpp"
#include "autolink/sysmo/sysmo.hpp"
#include "autolink/task/task.hpp"
#include "autolink/time/clock.hpp"
#include "autolink/timer/timing_wheel.hpp"
#include "autolink/transport/transport.hpp"

namespace autolink {

using autolink::scheduler::Scheduler;
using autolink::service_discovery::TopologyManager;

namespace {

const std::string& kClockChannel = "/clock";
const std::string& kClockNode = "clock";

bool g_atexit_registered = false;
std::mutex g_mutex;
std::unique_ptr<Node> clock_node;

logger::AsyncLogger* async_logger = nullptr;

void InitLogger(const char* binary_name) {
    const char* slash = strrchr(binary_name, '/');
    if (slash) {
        ::autolink::binary::SetName(slash + 1);
    } else {
        ::autolink::binary::SetName(binary_name);
    }

    if (async_logger != nullptr) {
        return;
    }
    if (FLAGS_log_dir.empty()) {
        const char* home = std::getenv("HOME");
        if (home == nullptr || home[0] == '\0') {
            const auto* user = getpwuid(getuid());
            home = user != nullptr ? user->pw_dir : nullptr;
        }
        if (home == nullptr || home[0] == '\0') {
            throw std::runtime_error("Cannot resolve home directory for Autonomy logs");
        }
        FLAGS_log_dir = (std::filesystem::path(home) / ".autonomy/log").string();
    }
    std::filesystem::create_directories(FLAGS_log_dir);

    // Init glog once; callers must use InitLogging / Init — never InitGoogleLogging.
    if (!google::IsGoogleLoggingInitialized()) {
        google::InitGoogleLogging(binary_name);
        google::SetLogDestination(google::ERROR, "");
        google::SetLogDestination(google::WARNING, "");
        google::SetLogDestination(google::FATAL, "");
    }
    // Launch consoles follow stderr. INFO otherwise sits in ~/.autonomy/log
    // until logbufsecs (30s) or 1 MiB, which looks like "no output".
    FLAGS_logbufsecs = 0;
    FLAGS_colorlogtostderr = true;
    if (!FLAGS_logtostderr) {
        FLAGS_alsologtostderr = true;
    }

    // Init async logger for all severities so WARN/ERROR/FATAL also fan out.
    async_logger = new ::autolink::logger::AsyncLogger(
        google::base::GetLogger(google::INFO));
    for (int severity = google::GLOG_INFO; severity <= google::GLOG_FATAL;
         ++severity) {
        google::base::SetLogger(static_cast<google::LogSeverity>(severity),
                                async_logger);
    }
    async_logger->Start();
}

void StopLogger() {
    delete async_logger;
    async_logger = nullptr;
}

}  // namespace

void InitLogging(const char* binary_name) {
    std::lock_guard<std::mutex> lg(g_mutex);
    InitLogger(binary_name);
}

void OnShutdown(int sig) {
    (void)sig;
    if (GetState() != STATE_SHUTDOWN) {
        SetState(STATE_SHUTTING_DOWN);
    }
}

void ExitHandle() {
    Clear();
}

bool Init(const char* binary_name, const std::string& dag_info) {
    std::lock_guard<std::mutex> lg(g_mutex);
    if (GetState() != STATE_UNINITIALIZED) {
        return false;
    }

    InitLogger(binary_name);
    auto thread = const_cast<std::thread*>(async_logger->LogThread());
    scheduler::Instance()->SetInnerThreadAttr("async_log", thread);
    SysMo::Instance();
    // Respect an embedding host's existing handler. CPython installs one for
    // KeyboardInterrupt before importing this binding; replacing it would make
    // Ctrl+C only flip Autolink state that the Python loop never polls.
    auto previous_handler = std::signal(SIGINT, OnShutdown);
    if (previous_handler != SIG_DFL && previous_handler != SIG_ERR) {
        std::signal(SIGINT, previous_handler);
    }
    // Register exit handlers
    if (!g_atexit_registered) {
        if (std::atexit(ExitHandle) != 0) {
            AERROR << "Register exit handle failed";
            return false;
        }
        AINFO << "Register exit handle succ.";
        g_atexit_registered = true;
    }
    SetState(STATE_INITIALIZED);
    // Warm up the /autolink/rosout writer on the main thread before any
    // component DSO is dlopen'd (avoids protobuf DescriptorIndex race).
    logger::InitRosoutBridge();

    auto global_data = GlobalData::Instance();
    if (global_data->IsMockTimeMode()) {
        auto node_name = kClockNode + std::to_string(getpid());
        clock_node = std::unique_ptr<Node>(new Node(node_name));
        auto cb = [](const std::shared_ptr<const autolink::proto::Clock>& msg) {
            if (msg->clock() != 0) {
                Clock::Instance()->SetNow(Time(msg->clock()));
            }
        };
        clock_node->CreateReader<autolink::proto::Clock>(kClockChannel, cb);
    }

    (void)dag_info;

    return true;
}

void Clear() {
    std::lock_guard<std::mutex> lg(g_mutex);
    if (GetState() == STATE_SHUTDOWN || GetState() == STATE_UNINITIALIZED) {
        return;
    }
    logger::ShutdownRosoutBridge();
    SysMo::CleanUp();
    TaskManager::CleanUp();
    TimingWheel::CleanUp();
    scheduler::CleanUp();
    service_discovery::TopologyManager::CleanUp();
    transport::Transport::CleanUp();
    StopLogger();
    SetState(STATE_SHUTDOWN);
}

}  // namespace autolink
