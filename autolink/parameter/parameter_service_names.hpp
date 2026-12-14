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

#include <cstddef>
#include <cstdint>
#include <string>

namespace autolink {

constexpr auto SERVICE_NAME_DELIMITER = "/";
constexpr auto GET_PARAMETER_SERVICE_NAME = "get_parameter";
constexpr auto SET_PARAMETER_SERVICE_NAME = "set_parameter";
constexpr auto UNSET_PARAMETER_SERVICE_NAME = "unset_parameter";
constexpr auto LIST_PARAMETERS_SERVICE_NAME = "list_parameters";
constexpr char PARAMETER_EVENT_CHANNEL_SUFFIX[] = "/__parameter_events";
constexpr uint32_t PARAMETER_EVENT_QUEUE_DEPTH = 32;
constexpr size_t MAX_PARAMETER_EVENT_BYTES = 256 * 1024;

inline std::string ParameterEventChannel(const std::string& node_name) {
    return node_name + PARAMETER_EVENT_CHANNEL_SUFFIX;
}

static inline std::string FixParameterServiceName(const std::string& node_name,
                                                  const char* service_name) {
    return node_name + std::string(SERVICE_NAME_DELIMITER) +
           std::string(service_name);
}

}  // namespace autolink
