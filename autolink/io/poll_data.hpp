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

#pragma once

#if defined(__APPLE__)
#include <cstdint>
#ifndef EPOLLIN
constexpr uint32_t EPOLLIN = 0x001u;
constexpr uint32_t EPOLLOUT = 0x004u;
constexpr uint32_t EPOLLERR = 0x008u;
constexpr uint32_t EPOLLHUP = 0x010u;
constexpr uint32_t EPOLLONESHOT = 1u << 30;
constexpr uint32_t EPOLLET = 1u << 31;
constexpr int EPOLL_CTL_ADD = 1;
constexpr int EPOLL_CTL_DEL = 2;
constexpr int EPOLL_CTL_MOD = 3;
union epoll_data {
    void* ptr;
    int fd;
    uint32_t u32;
    uint64_t u64;
};
struct epoll_event {
    uint32_t events;
    epoll_data data;
};
#endif
#else
#include <sys/epoll.h>
#endif

#include <cstdint>
#include <functional>

namespace autolink {
namespace io {

struct PollResponse {
    explicit PollResponse(uint32_t e = 0) : events(e) {}

    uint32_t events;
};

struct PollRequest {
    int fd = -1;
    uint32_t events = 0;
    int timeout_ms = -1;
    std::function<void(const PollResponse&)> callback = nullptr;
};

struct PollCtrlParam {
    int operation;
    int fd;
    epoll_event event;
};

}  // namespace io
}  // namespace autolink
