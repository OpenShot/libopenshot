// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
extern "C" {
#include <libavutil/error.h>
}

namespace openshot {
namespace vulkan_memory {
// A zero budget is unavailable, not evidence of exhaustion.
// Driver counters are in bytes, while reports round to whole MiB. A
// failed image can exceed the remaining headroom before usage hits 100%.
inline bool Exhausted(uint64_t usage, uint64_t budget, uint64_t required) {
    return budget && (usage >= budget || budget - usage < required);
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

// The graphics card's main memory heap as the driver reports it for this
// process. A zero budget means the driver does not say.
struct Heap { uint64_t usage = 0, budget = 0; bool unified = false; };
Heap QueryHeap(bool create_device = true);

// Memory to leave unused. The OpenGL preview, the driver itself and anything
// else loaded into the process (a native file dialog, for one) allocate from
// the same heap, and some OpenGL drivers close the program when it is full.
inline uint64_t Headroom(uint64_t budget) {
    constexpr uint64_t mib = 1024 * 1024;
    return std::min<uint64_t>(std::max<uint64_t>(budget / 100 * 15, 256 * mib), 1024 * mib);
}
// True when `required` more bytes would leave less than half the headroom.
inline bool Critical(Heap heap, uint64_t required = 0) {
    return Exhausted(heap.usage + Headroom(heap.budget) / 2, heap.budget, required);
}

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
