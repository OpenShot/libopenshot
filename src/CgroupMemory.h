// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <istream>
#include <string>

namespace openshot::memory {
// Usage includes reclaimable file pages. v1 reports descendants under
// total_inactive_file. Missing stats leave the more conservative raw usage.
inline uint64_t CgroupWorkingSet(uint64_t current, std::istream& stats, bool v2) {
    std::string key;
    uint64_t value;
    while (stats >> key >> value) {
        if (key == (v2 ? "inactive_file" : "total_inactive_file"))
            return current - std::min(current, value);
    }
    return current;
}
}
