/******************************************************************************
 * Copyright 2026 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/logger/log_rosout_bridge.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>

#include "autolink/autolink.hpp"
#include "autolink/common/global_data.hpp"
#include "autolink/proto/log.pb.h"
#include "autolink/proto/role_attributes.pb.h"
#include "autolink/state.hpp"

namespace autolink {
namespace logger {
namespace {

constexpr char kRosoutChannel[] = "/autolink/rosout";

std::mutex g_mutex;
std::shared_ptr<Node> g_node;
std::shared_ptr<Writer<proto::Log>> g_writer;
std::atomic<bool> g_busy{false};
std::atomic<bool> g_ready{false};

uint32_t LogLevel(int severity_level) {
  // AsyncLogger maps F/E/W/I -> 3/2/1/0
  switch (severity_level) {
    case 0:
      return 2;  // INFO
    case 1:
      return 3;  // WARN
    case 2:
      return 4;  // ERROR
    case 3:
      return 5;  // FATAL
    default:
      return 2;
  }
}

bool EnsureWriterLocked() {
  if (g_writer != nullptr) {
    return true;
  }
  if (GetState() != STATE_INITIALIZED) {
    return false;
  }
  // Force protobuf descriptor initialization before any dlopen() happens.
  (void)proto::Log::descriptor();
  const std::string process =
      common::GlobalData::Instance() != nullptr
          ? common::GlobalData::Instance()->ProcessGroup()
          : std::string("autolink");
  const std::string node_name = std::string("/") + process + "/rosout_bridge";
  g_node = CreateNode(node_name);
  if (g_node == nullptr) {
    return false;
  }
  proto::RoleAttributes attr;
  attr.set_channel_name(kRosoutChannel);
  attr.mutable_qos_profile()->set_depth(50);
  g_writer = g_node->CreateWriter<proto::Log>(attr);
  return g_writer != nullptr;
}

}  // namespace

void InitRosoutBridge() {
  if (g_busy.exchange(true)) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (EnsureWriterLocked()) {
      g_ready.store(true, std::memory_order_release);
    }
  }
  g_busy.store(false);
}

void ShutdownRosoutBridge() {
  g_ready.store(false, std::memory_order_release);
  std::lock_guard<std::mutex> lock(g_mutex);
  g_writer.reset();
  g_node.reset();
}

void BroadcastLogToRosout(int severity_level, const std::string& module_name,
                          const std::string& message, int64_t timestamp_sec) {
  if (message.empty() || !g_ready.load(std::memory_order_acquire)) {
    return;
  }
  if (g_busy.exchange(true)) {
    return;
  }

  std::shared_ptr<Writer<proto::Log>> writer;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    writer = g_writer;
  }
  if (writer == nullptr) {
    g_busy.store(false);
    return;
  }

  auto log = std::make_shared<proto::Log>();
  auto* timestamp = log->mutable_timestamp();
  if (timestamp_sec > 0) {
    timestamp->set_sec(timestamp_sec);
  } else {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto sec = std::chrono::floor<std::chrono::seconds>(now);
    timestamp->set_sec(sec.count());
    timestamp->set_nsec(static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - sec).count()));
  }
  log->set_level(LogLevel(severity_level));
  log->set_message(message);
  log->set_name(module_name.empty() ? "autolink" : module_name);
  writer->Write(log);
  g_busy.store(false);
}

}  // namespace logger
}  // namespace autolink
