// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
// A lost device is permanent for the process, so this test has its own binary.
#include "openshot_catch.h"
#include "FFmpegReader.h"
#include "GpuDevices.h"
#include "VulkanMemory.h"
#include "MemoryBudget.h"
#include "PreviewCache.h"
#include <thread>
#include "GpuMetrics.h"
#include "Json.h"
#include <QByteArray>
#include <future>
#include "VulkanFrameImage.h"
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
}

TEST_CASE("A lost GPU device moves open readers and new work to the CPU", "[vulkan][recovery]") {
    if (!openshot::VulkanRenderingEnabled()) {
        WARN("Skipping Vulkan test: CPU mode, or no Vulkan library");
        return;
    }
    AVBufferRef* device = nullptr;
    if (openshot::CreateSharedVulkanDevice(&device) < 0) {
        WARN("Skipping Vulkan test: no Vulkan device is available");
        return;
    }
    av_buffer_unref(&device);
    CHECK(openshot::VulkanResultName(VK_ERROR_DEVICE_LOST) == "VK_ERROR_DEVICE_LOST");
    openshot::FFmpegReader reader(TEST_MEDIA_PATH "sintel_trailer-720p.mp4");
    reader.Open();
    const bool gpu_decoded = reader.GetFrame(1)->GetDeferredImage() != nullptr;

    // Other errors (such as low GPU memory) are recoverable.
    openshot::ReportVulkanResult(VK_ERROR_OUT_OF_DEVICE_MEMORY);
    CHECK_FALSE(openshot::VulkanDeviceLost());
    CHECK(openshot::VulkanRenderingEnabled());

    openshot::ReportVulkanResult(VK_ERROR_DEVICE_LOST);
    CHECK(openshot::VulkanDeviceLost());
    CHECK_FALSE(openshot::VulkanRenderingEnabled());
    // The open reader reopens with CPU decoding instead of using the lost device.
    auto frame = reader.GetFrame(48);
    REQUIRE(frame);
    CHECK_FALSE(frame->GetDeferredImage());
    CHECK(frame->GetImage()->width() == 1280);
    if (!gpu_decoded) WARN("GPU decode was not active before the loss on this system");
    reader.Close();
}

TEST_CASE("A confirmed full Vulkan heap backs off temporarily", "[vulkan][memory]") {
    using namespace openshot::vulkan_memory;
    CHECK_FALSE(Exhausted(0, 0, 1));
    CHECK_FALSE(Exhausted(1092, 1093, 1));
    CHECK(Exhausted(1093, 1093, 1));
    CHECK(Exhausted(1094, 1093, 1));
    constexpr uint64_t mib = 1024 * 1024;
    constexpr uint64_t rgba = 1920 * 1080 * 4;
    CHECK(Exhausted(1093 * mib - 512, 1093 * mib, rgba));
    CHECK_FALSE(Exhausted(1093 * mib - rgba, 1093 * mib, rgba));
    Backoff pressure;
    using namespace std::chrono;
    const auto start = steady_clock::now();
    CHECK_FALSE(pressure.Active(start));
    CHECK(pressure.Start(start));
    CHECK(pressure.Active(start + seconds(4)));
    CHECK_FALSE(pressure.Start(start + seconds(4)));
    CHECK(pressure.Active(start + seconds(5)));
    CHECK_FALSE(pressure.Active(start + seconds(9)));
}

TEST_CASE("GPU memory keeps headroom below the driver's budget", "[vulkan][memory]") {
    using namespace openshot::vulkan_memory;
    constexpr uint64_t mib = 1024 * 1024;
    // 15% of the budget, but never under 256 MiB or over 1 GiB.
    CHECK(Headroom(1024 * mib) == 256 * mib);
    CHECK(Headroom(3200 * mib) == 480 * mib);
    CHECK(Headroom(16384 * mib) == 1024 * mib);

    // A 3 GiB card: fine while half the headroom (230 MiB) stays free.
    CHECK_FALSE(Critical({2700 * mib, 3072 * mib}));
    CHECK(Critical({2900 * mib, 3072 * mib}));
    // The image about to be allocated counts too.
    CHECK(Critical({2700 * mib, 3072 * mib}, 200 * mib));
    // No budget reported: never treated as full.
    CHECK_FALSE(Critical({2048 * mib, 0}, 600 * mib));
}

TEST_CASE("Readback retries only recoverable allocation failures once", "[vulkan][memory]") {
    using openshot::vulkan_memory::Readback;
    int calls = 0, releases = 0;
    auto cleanup = [&] { ++releases; return true; };
    CHECK(Readback([&] { return ++calls == 1 ? AVERROR(ENOMEM) : 0; }, cleanup) == 0);
    CHECK(calls == 2);
    CHECK(releases == 1);
    calls = 0;
    CHECK(Readback([&] { ++calls; return AVERROR(ENOMEM); }, cleanup) == AVERROR(ENOMEM));
    CHECK(calls == 2);
    CHECK(releases == 2);
    calls = 0;
    CHECK(Readback([&] { ++calls; return AVERROR_EXTERNAL; }, cleanup) == AVERROR_EXTERNAL);
    CHECK(calls == 1);
    CHECK(releases == 2);
    CHECK(Readback([&] { ++calls; return AVERROR(ENOMEM); }, [] { return false; }) == AVERROR(ENOMEM));
    CHECK(calls == 2);
}

TEST_CASE("GPU reservations leave space for other workers and the display", "[vulkan][memory]") {
    using namespace openshot::vulkan_memory;
    constexpr uint64_t mib = 1024 * 1024;
    // A cache must yield before the next working image stops fitting.
    CHECK(RetentionReserve(768*mib) == 192*mib);
    CHECK(Fits({576*mib, 768*mib}, 0, 64*mib));
    CHECK_FALSE(Fits({576*mib, 768*mib}, 0, 64*mib + 1));
    CHECK(RetentionReserve(128*mib) < 128*mib);
    // Two 128 MiB operations fit individually but not concurrently on the
    // smaller card. A driver with no budget must still be usable.
    CHECK(Fits({1700*mib, 2048*mib}, 0, 128*mib));
    CHECK_FALSE(Fits({1700*mib, 2048*mib}, 128*mib, 128*mib));
    CHECK(Fits({1700*mib, 16384*mib}, 128*mib, 128*mib));
    CHECK(Fits({500*mib, 0}, 128*mib, 128*mib));
    CHECK_FALSE(Fits({512*mib, 256*mib}, 0, 1));
    CHECK_FALSE(Fits({0, 512*mib}, UINT64_MAX, 1));
}

TEST_CASE("Temporary heap pressure preserves Vulkan decode position and recovers", "[vulkan][memory]") {
    using namespace openshot;
    using namespace openshot::vulkan_memory;
    if (!VulkanRenderingEnabled() || !QueryHeap().budget) {
        WARN("Skipping Vulkan test: requires a Vulkan device reporting its heap budget");
        return;
    }
    FFmpegReader reader(TEST_MEDIA_PATH "sintel_trailer-720p.mp4");
    reader.Open();
    if (!reader.GetFrame(1)->GetDeferredImage()) {
        WARN("Skipping Vulkan test: requires hardware video decode");
        return;
    }
    struct Restore {
        QByteArray value = qgetenv("OPENSHOT_GPU_MEMORY_LIMIT_MB");
        ~Restore() {
            if (value.isNull()) qunsetenv("OPENSHOT_GPU_MEMORY_LIMIT_MB");
            else qputenv("OPENSHOT_GPU_MEMORY_LIMIT_MB", value);
        }
    };
    const auto refused = DeniedAllocations();
    ResetGpuMetrics();
    {
        Restore restore;
        // Force the allocation-denial path. A warm pool may now satisfy
        // frame 36 without growing the heap, even with a 1 MiB limit.
        DropOutputPools();
        REQUIRE(qputenv("OPENSHOT_GPU_MEMORY_LIMIT_MB", "1"));
        REQUIRE(QueryHeap().budget == 1024 * 1024);
        CHECK_THROWS_AS(Reservation(2*1024*1024), InsufficientSpace);
        CHECK(PendingBytes() == 0);
        gpu_metrics::Scope scope(false);
        for (int n = 2; n <= 36; ++n) {
            auto frame = reader.GetFrame(n);
            REQUIRE(frame);
            REQUIRE(frame->number == n);
            REQUIRE(frame->GetAudioSamplesCount() > 0);
            if (n == 36) {
                CHECK_FALSE(frame->GetDeferredImage());
                CHECK(frame->GetImage()->width() == 1280);
            }
        }
        CHECK(VulkanRenderingEnabled());
        CHECK(reader.HardwareDecodeSuccessful());
    }
    CHECK(DeniedAllocations() > refused + 1);
    const auto stats = stringToJson(GpuMetricsSnapshot());
    CHECK(stats["decode_cpu"].asInt() == 0);
    CHECK(stats["decode_gpu"].asInt() > 0);
    CHECK(stats["decode_gpu"].asInt() < 60);
    CHECK(stats["readbacks"].asInt() > 0);
    for (int n = 37; n <= 60; ++n) {
        auto frame = reader.GetFrame(n);
        REQUIRE(frame);
        REQUIRE(frame->number == n);
        if (n == 60) CHECK(frame->GetDeferredImage());
    }
    reader.Close();
    CHECK(PendingBytes() == 0);
}

TEST_CASE("Concurrent Vulkan reservations include other threads until release", "[vulkan][memory]") {
    using namespace openshot::vulkan_memory;
    if (!Fits(QueryHeap(false), PendingBytes(), 8192)) {
        WARN("Skipping Vulkan test: no room for two small reservations");
        return;
    }
    const auto baseline = PendingBytes();
    {
        Reservation first(4096);
        auto worker = std::async(std::launch::async, [] {
            Reservation second(4096);
            return PendingBytes();
        });
        CHECK(worker.get() == baseline + 8192);
        CHECK(PendingBytes() == baseline + 4096);
    }
    CHECK(PendingBytes() == baseline);
}

TEST_CASE("A fresh heap sample does not restart failed preview prefetch", "[vulkan][memory]") {
    using namespace openshot;
    using namespace openshot::vulkan_memory;
    if (!VulkanRenderingEnabled() || !QueryHeap().budget) {
        WARN("Skipping Vulkan test: requires a Vulkan heap budget");
        return;
    }
    struct Owner {
        ~Owner() { memory::Forget(this); }
    } cache;
    // Advertise an oversized frame without allocating its pixels.
    constexpr uint64_t oversize = uint64_t(1) << 60;
    const memory::FrameCost small{1, 0, {}};
    REQUIRE(memory::Reserve(&cache, 1, {small, small, {oversize, 0, {}}}, 0, false) == 2);
    REQUIRE(memory::PreviewCapacity(&cache, 70) == 2);
    REQUIRE_THROWS_AS(Reservation{oversize}, InsufficientSpace);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    MemorySnapshot();
    REQUIRE(memory::Reserve(&cache, 1, {small, small}, 0, false) == 2);
    CHECK(memory::PreviewCapacity(&cache, 70) == 2);
}
