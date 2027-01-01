// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include <string>
#ifndef SWIG
#include <cstdint>
#include <vector>
#endif

namespace openshot {
/// Process-wide cache ceilings in bytes. Zero selects automatic sizing.
/// These limits exclude frames in use, decoder buffers and driver allocations.
void SetMemoryLimits(unsigned long long ram = 0, unsigned long long gpu = 0);
/// JSON with effective limits, estimated retention and system readings in bytes.
std::string MemorySnapshot();

#ifndef SWIG
namespace memory {
struct Bytes { uint64_t ram = 0, gpu = 0; };
struct Available { uint64_t total, free; };
Available SystemRam();
uint64_t Budget(Available system, uint64_t retained, uint64_t cap);
/// Newest first. Reserve the returned prefix before keeping references.
size_t Reserve(const void* owner, unsigned weight, const std::vector<Bytes>& frames,
               uint64_t local, bool exporting);
void Forget(const void* owner);
bool Due(const void* owner);
enum class Pool { Output, Upload };
uint64_t ReservePool(Pool pool, uint64_t requested);
}
#endif
}
