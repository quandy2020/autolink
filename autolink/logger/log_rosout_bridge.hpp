/******************************************************************************
 * Copyright 2026 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <cstdint>
#include <string>

namespace autolink {
namespace logger {

/**
 * Eagerly create the /autolink/rosout writer on the main thread during
 * autolink::Init() so background AsyncLogger flushes never trigger lazy
 * protobuf descriptor lookups concurrently with dlopen() in mainboard.
 */
void InitRosoutBridge();

/**
 * Release the /autolink/rosout writer and node before Transport::CleanUp().
 */
void ShutdownRosoutBridge();

/**
 * Publish an autolink.proto.Log message on /autolink/rosout for live subscribers.
 * Safe to call from the async log thread; drops on re-entrancy / init failure.
 */
void BroadcastLogToRosout(int severity_level, const std::string& module_name,
                          const std::string& message, int64_t timestamp_sec);

}  // namespace logger
}  // namespace autolink
