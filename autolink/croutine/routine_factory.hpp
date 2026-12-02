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

#include <memory>
#include <utility>

#include "autolink/common/global_data.hpp"
#include "autolink/common/log.hpp"
#include "autolink/croutine/croutine.hpp"
#include "autolink/data/data_visitor.hpp"
#include "autolink/event/perf_event_cache.hpp"

namespace autolink {
namespace croutine {

// One wakeup may deliver a burst. Handle a batch before yielding so each
// message does not pay a full coroutine switch. A full batch yields READY
// so other routines still run; an empty queue parks in DATA_WAIT.
constexpr int kRoutineDrainBatch = 64;

template <typename Fetch>
void DrainFetched(Fetch&& fetch) {
    for (;;) {
        CRoutine::GetCurrentRoutine()->set_state(RoutineState::DATA_WAIT);
        int drained = 0;
        while (drained < kRoutineDrainBatch && fetch()) {
            ++drained;
        }
        if (drained == kRoutineDrainBatch) {
            CRoutine::Yield(RoutineState::READY);
        } else {
            CRoutine::Yield();
        }
    }
}

class RoutineFactory
{
public:
    using VoidFunc = std::function<void()>;
    using CreateRoutineFunc = std::function<VoidFunc()>;
    // We can use routine_func directly.
    CreateRoutineFunc create_routine;
    inline std::shared_ptr<data::DataVisitorBase> GetDataVisitor() const {
        return data_visitor_;
    }
    inline void SetDataVisitor(
        const std::shared_ptr<data::DataVisitorBase>& dv) {
        data_visitor_ = dv;
    }

private:
    std::shared_ptr<data::DataVisitorBase> data_visitor_ = nullptr;
};

template <typename M0, typename F>
RoutineFactory CreateRoutineFactory(
    F&& f, const std::shared_ptr<data::DataVisitor<M0>>& dv) {
    RoutineFactory factory;
    factory.SetDataVisitor(dv);
    factory.create_routine = [=]() {
        return [=]() {
            std::shared_ptr<M0> msg;
            DrainFetched([&]() {
                if (!dv->TryFetch(msg)) {
                    return false;
                }
                f(msg);
                return true;
            });
        };
    };
    return factory;
}

template <typename M0, typename M1, typename F>
RoutineFactory CreateRoutineFactory(
    F&& f, const std::shared_ptr<data::DataVisitor<M0, M1>>& dv) {
    RoutineFactory factory;
    factory.SetDataVisitor(dv);
    factory.create_routine = [=]() {
        return [=]() {
            std::shared_ptr<M0> msg0;
            std::shared_ptr<M1> msg1;
            DrainFetched([&]() {
                if (!dv->TryFetch(msg0, msg1)) {
                    return false;
                }
                f(msg0, msg1);
                return true;
            });
        };
    };
    return factory;
}

template <typename M0, typename M1, typename M2, typename F>
RoutineFactory CreateRoutineFactory(
    F&& f, const std::shared_ptr<data::DataVisitor<M0, M1, M2>>& dv) {
    RoutineFactory factory;
    factory.SetDataVisitor(dv);
    factory.create_routine = [=]() {
        return [=]() {
            std::shared_ptr<M0> msg0;
            std::shared_ptr<M1> msg1;
            std::shared_ptr<M2> msg2;
            DrainFetched([&]() {
                if (!dv->TryFetch(msg0, msg1, msg2)) {
                    return false;
                }
                f(msg0, msg1, msg2);
                return true;
            });
        };
    };
    return factory;
}

template <typename M0, typename M1, typename M2, typename M3, typename F>
RoutineFactory CreateRoutineFactory(
    F&& f, const std::shared_ptr<data::DataVisitor<M0, M1, M2, M3>>& dv) {
    RoutineFactory factory;
    factory.SetDataVisitor(dv);
    factory.create_routine = [=]() {
        return [=]() {
            std::shared_ptr<M0> msg0;
            std::shared_ptr<M1> msg1;
            std::shared_ptr<M2> msg2;
            std::shared_ptr<M3> msg3;
            DrainFetched([&]() {
                if (!dv->TryFetch(msg0, msg1, msg2, msg3)) {
                    return false;
                }
                f(msg0, msg1, msg2, msg3);
                return true;
            });
        };
    };
    return factory;
}

template <typename Function>
RoutineFactory CreateRoutineFactory(Function&& f) {
    RoutineFactory factory;
    factory.create_routine = [f = std::forward<Function&&>(f)]() { return f; };
    return factory;
}

}  // namespace croutine
}  // namespace autolink
