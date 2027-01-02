// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <unordered_set>

struct AVBufferRef;
struct AVFrame;

namespace openshot::vulkan_memory {
// Checkouts run under the owning pool mutex. FFmpeg can return a buffer
// on any thread, even after its pool has been retired.
class PoolUsage {
    struct Active {
        std::atomic<int64_t> count{0}, bytes{0};
    };
    struct Checkout {
        std::shared_ptr<Active> active;
        AVBufferRef* buffer;
        int64_t bytes;
    };
    std::shared_ptr<Active> active = std::make_shared<Active>();
    std::unordered_set<const void*> buffers;
    int64_t allocated = 0;
public:
    int64_t SpareCount() const { return int64_t(buffers.size()) - active->count.load(); }
    int64_t SpareBytes() const { return std::max<int64_t>(0, allocated - active->bytes.load()); }
    int Get(AVBufferRef* context, AVFrame* frame);
};
}
