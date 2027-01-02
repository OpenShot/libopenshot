// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include <cstdint>

namespace openshot::memory {
// Only prioritize the timeline being prefetched, never its readers or
// another render on a different thread. No cache pointer escapes the scope.
struct PreviewWindow {
    const void* cache;
    int64_t playhead;
    int direction;
    const PreviewWindow* previous;
    inline static thread_local const PreviewWindow* current = nullptr;
    PreviewWindow(const void* owner, int64_t position, int dir)
        : cache(owner), playhead(position), direction(dir), previous(current) { current = this; }
    ~PreviewWindow() { current = previous; }
    PreviewWindow(const PreviewWindow&) = delete;
    PreviewWindow& operator=(const PreviewWindow&) = delete;
};
int64_t PreviewCapacity(const void* cache, int64_t local);
}
