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

#include <string>
#include <vector>

namespace autolink {
namespace tools {

struct PerfChart {
    std::string title;
    std::vector<double> values;
};

struct PerfChartSection {
    std::string name;
    std::vector<PerfChart> charts;
};

// One dashboard image: three columns of line charts, overwritten in place.
bool WritePerformancePng(const std::string& path,
                         const std::vector<PerfChartSection>& sections);

}  // namespace tools
}  // namespace autolink
