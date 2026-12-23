// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
extern "C" {
#include <libavutil/error.h>
}

namespace openshot {
namespace vulkan_memory {
// A zero budget is unavailable, not evidence of exhaustion.
inline bool Exhausted(uint64_t usage, uint64_t budget) {
    return budget && usage >= budget;
}

// Allow outstanding GPU frames to drain before new work starts allocating
// again. No driver queries or clock reads on the normal rendering path.
class Backoff {
    using Clock = std::chrono::steady_clock;
    std::atomic<Clock::rep> until{0};
public:
    bool Start(Clock::time_point now = Clock::now()) {
        const auto deadline = (now + std::chrono::seconds(5)).time_since_epoch().count();
        return until.exchange(deadline) <= now.time_since_epoch().count();
    }
    bool Active(Clock::time_point now) {
        auto deadline = until.load();
        if (deadline && deadline <= now.time_since_epoch().count())
            until.compare_exchange_strong(deadline, 0);
        return until.load() != 0;
    }
    bool Active() { return until.load() && Active(Clock::now()); }
};

void ReportExhaustion();
bool UnderPressure();
void DropOutputPools();

// Only retry allocation failures. The caller must supply a fresh destination
// and retain the same source for the whole operation.
template<class Transfer, class Reclaim>
int Readback(Transfer transfer, Reclaim reclaim) {
    const int result = transfer();
    if (result == AVERROR(ENOMEM) && reclaim())
        return transfer();
    return result;
}
}
}
