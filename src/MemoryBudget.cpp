// SPDX-License-Identifier: LGPL-3.0-or-later
#include "MemoryBudget.h"
#include "Json.h"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#ifdef OPENSHOT_ENABLE_GPU_FRAME
#include "VulkanMemory.h"
#include "GpuDevices.h"
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

namespace openshot {
namespace memory {
namespace {
constexpr uint64_t MiB = 1024 * 1024;
using Clock = std::chrono::steady_clock;
struct Account {
    Bytes held;
    unsigned weight;
    Bytes demand;
    Clock::time_point next;
};
struct Manager {
    std::mutex mutex;
    std::map<const void*, Account> caches;
    Available ram{}, graphics{};
    Bytes caps, limits, used;
    uint64_t pools = 0, uploads = 0, outputs = 0;
    bool unified = false;
#ifdef OPENSHOT_ENABLE_GPU_FRAME
    bool deviceSeen = false;
    uint64_t denials = 0;
    Clock::time_point lastPressure{};
#endif
    Clock::time_point next{};

    void Refresh() {
        const auto now = Clock::now();
#ifdef OPENSHOT_ENABLE_GPU_FRAME
        // Refresh after a refused allocation, but avoid polling the OS
        // for every frame when the heap remains tight.
        const auto refused = vulkan_memory::DeniedAllocations();
        if (refused != denials && now - lastPressure >= std::chrono::milliseconds(100)) {
            lastPressure = now;
            denials = refused;
            next = {};
        }
        // CPU frames may arrive before the first Vulkan allocation.
        if (!deviceSeen && SharedVulkanDeviceCreated()) {
            deviceSeen = true;
            next = {};
        }
#endif
        if (now < next) return;
        next = now + std::chrono::seconds(2);
        ram = SystemRam();
#ifdef OPENSHOT_ENABLE_GPU_FRAME
        const auto heap = vulkan_memory::QueryHeap(false);
        if (heap.budget && !vulkan_memory::Fits(heap, 0, heap.budget / 10))
            next = now + std::chrono::milliseconds(100);
        unified = heap.unified;
        graphics = {heap.budget, heap.budget - std::min(heap.usage, heap.budget)};
#endif
        limits.ram = Budget(ram, used.ram + (unified ? used.gpu + pools : 0), caps.ram);
        limits.gpu = graphics.total ? Budget(graphics, used.gpu + pools, caps.gpu)
                                    : std::min(256 * MiB, caps.gpu ? caps.gpu : 256 * MiB);
        if (unified) limits.gpu = std::min(limits.gpu, limits.ram);
    }
    void Remove(const void* id) {
        auto it = caches.find(id);
        if (it == caches.end()) return;
        used.ram -= it->second.held.ram;
        used.gpu -= it->second.held.gpu;
        caches.erase(it);
    }
};
// Static caches can outlive other library globals during shutdown.
Manager& Global() {
    static auto* m = new Manager;
    return *m;
}
uint64_t Spare(uint64_t total, uint64_t used) {
    return total - std::min(total, used);
}
}

#ifdef __linux__
// A parent slice can impose a tighter limit than the worker's own cgroup.
// Also check the mount root for containers with a private cgroup namespace.
static void Constrain(Available& ram, std::string root, std::string path, bool v2) {
    if (path.find("..") != std::string::npos) path.clear();
    for (;;) {
        uint64_t limit = 0, current = 0;
        const auto dir = root + path;
        if ((std::ifstream(dir + (v2 ? "/memory.max" : "/memory.limit_in_bytes")) >> limit)
            && (std::ifstream(dir + (v2 ? "/memory.current" : "/memory.usage_in_bytes")) >> current)) {
            ram.total = std::min(ram.total, limit);
            ram.free = std::min(ram.free, Spare(limit, current));
        }
        const auto slash = path.rfind('/');
        if (slash == std::string::npos) break;
        path.resize(slash);
    }
}
#endif

Available SystemRam() {
    Available ram{1024 * MiB, 512 * MiB};
#ifdef __linux__
    std::ifstream info("/proc/meminfo");
    std::string line;
    while (std::getline(info, line)) {
        std::istringstream row(line);
        std::string name;
        uint64_t kb;
        if (!(row >> name >> kb)) continue;
        if (name == "MemTotal:") ram.total = kb * 1024;
        if (name == "MemAvailable:") { ram.free = kb * 1024; break; }
    }
    std::ifstream groups("/proc/self/cgroup");
    while (std::getline(groups, line)) {
        auto first = line.find(':'), last = line.find(':', first + 1);
        if (last == std::string::npos) continue;
        auto names = "," + line.substr(first + 1, last - first - 1) + ",";
        if (names == ",,") Constrain(ram, "/sys/fs/cgroup", line.substr(last + 1), true);
        if (names.find(",memory,") != std::string::npos)
            Constrain(ram, "/sys/fs/cgroup/memory", line.substr(last + 1), false);
    }
#elif defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status)) ram = {status.ullTotalPhys, status.ullAvailPhys};
#elif defined(__APPLE__)
    size_t size = sizeof(ram.total);
    sysctlbyname("hw.memsize", &ram.total, &size, nullptr, 0);
    vm_statistics64_data_t stats{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    auto host = mach_host_self();
    if (host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&stats), &count) == KERN_SUCCESS)
        ram.free = (uint64_t(stats.free_count) + stats.inactive_count) * vm_page_size;
    mach_port_deallocate(mach_task_self(), host);
#endif
    return ram;
}

// Add back estimated cache occupancy so filling a cache doesn't cut its own
// allowance in half. Never assume all retained bytes are reclaimable (aliases,
// allocator arenas, FFmpeg pools). At the reserve, stop retaining new frames.
uint64_t Budget(Available system, uint64_t retained, uint64_t cap) {
    const auto reserve = std::min(system.total / 4, std::clamp(system.total / 8, 64 * MiB, 1024 * MiB));
    const auto free = Spare(system.free, reserve);
    return std::min({cap ? cap : system.total, system.total / 3, free,
                     free / 2 + std::min(retained, system.total) / 2});
}

size_t Reserve(const void* owner, unsigned weight, const std::vector<Bytes>& frames,
               uint64_t local, bool exporting) {
    auto& m = Global();
    std::lock_guard<std::mutex> lock(m.mutex);
    m.Refresh();
    m.Remove(owner);
    unsigned cpu = weight, gpu = weight;
    const auto now = Clock::now();
    for (const auto& item : m.caches) {
        const auto& a = item.second;
        if (!a.held.ram && !a.held.gpu && a.next <= now) continue;
        if (a.demand.ram || m.unified) cpu += a.weight;
        if (a.demand.gpu) gpu += a.weight;
    }
    const auto ram = std::min(m.limits.ram / cpu * weight,
        Spare(m.limits.ram, m.used.ram + (m.unified ? m.used.gpu + m.pools : 0)));
    const auto vram = std::min(m.limits.gpu / gpu * weight,
        Spare(m.limits.gpu, m.used.gpu + m.pools));
    Bytes held;
    size_t count = 0;
    for (const auto& frame : frames) {
        Bytes next{held.ram + frame.ram, held.gpu + frame.gpu};
        if (next.ram + (m.unified ? next.gpu : 0) > ram || next.gpu > vram) break;
        // Preserve the historical local floor only within the shared allowance.
        if (local && next.ram + next.gpu > local && count >= (next.gpu ? 1u : 20u)) break;
        if (exporting && count >= 4) break;
        held = next;
        ++count;
    }
    if (!frames.empty()) {
        // Keep unsuccessful requests visible until the next activity sample.
        // Otherwise the first cache to fill the budget could starve all others.
        m.caches.emplace(owner, Account{held, weight, count ? held : frames.front(), m.next});
        m.used.ram += held.ram;
        m.used.gpu += held.gpu;
    }
    return count;
}

void Forget(const void* owner) {
    auto& m = Global();
    std::lock_guard<std::mutex> lock(m.mutex);
    m.Remove(owner);
}
bool Due(const void* owner) {
    auto& m = Global();
    std::lock_guard<std::mutex> lock(m.mutex);
    auto it = m.caches.find(owner);
    return it != m.caches.end() && Clock::now() >= std::min(m.next, it->second.next);
}

uint64_t ReservePool(Pool pool, uint64_t requested) {
    auto& m = Global();
    std::lock_guard<std::mutex> lock(m.mutex);
    m.Refresh();
    auto& own = pool == Pool::Output ? m.outputs : m.uploads;
    const auto other = m.pools - own;
    auto bytes = std::min(m.limits.gpu / 4, Spare(m.limits.gpu, m.used.gpu + other));
    if (m.unified) bytes = std::min(bytes, Spare(m.limits.ram, m.used.ram + m.used.gpu + other));
    own = std::min(bytes, requested);
    m.pools = other + own;
    return own;
}
}

void SetMemoryLimits(unsigned long long ram, unsigned long long gpu) {
    auto& m = memory::Global();
    std::lock_guard<std::mutex> lock(m.mutex);
    m.caps = {ram, gpu};
    m.next = {};
    for (auto& item : m.caches) item.second.next = {};
}

std::string MemorySnapshot() {
    auto& m = memory::Global();
    std::lock_guard<std::mutex> lock(m.mutex);
    m.Refresh();
    Json::Value root;
    root["ram_total"] = Json::UInt64(m.ram.total);
    root["ram_available"] = Json::UInt64(m.ram.free);
#ifdef OPENSHOT_ENABLE_GPU_FRAME
    root["gpu_pending"] = Json::UInt64(vulkan_memory::PendingBytes());
    root["gpu_refusals"] = Json::UInt64(vulkan_memory::DeniedAllocations());
#endif
    root["gpu_budget"] = Json::UInt64(m.graphics.total);
    root["gpu_available"] = Json::UInt64(m.graphics.free);
    root["ram_cap"] = Json::UInt64(m.caps.ram);
    root["gpu_cap"] = Json::UInt64(m.caps.gpu);
    root["ram_limit"] = Json::UInt64(m.limits.ram);
    root["gpu_limit"] = Json::UInt64(m.limits.gpu);
    root["ram_cached"] = Json::UInt64(m.used.ram);
    root["gpu_cached"] = Json::UInt64(m.used.gpu);
    root["gpu_upload_pools"] = Json::UInt64(m.uploads);
    root["gpu_output_pools"] = Json::UInt64(m.outputs);
    root["gpu_pools"] = Json::UInt64(m.pools);
    root["unified"] = m.unified;
    root["under_pressure"] = m.used.ram + (m.unified ? m.used.gpu + m.pools : 0) >= m.limits.ram
        || m.used.gpu + m.pools >= m.limits.gpu;
    root["caches"] = Json::UInt64(m.caches.size());
    return root.toStyledString();
}
}
