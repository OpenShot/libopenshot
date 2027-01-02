// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "GpuMetrics.h"
#include "VulkanFrameImage.h"
#include "VulkanMemory.h"
#include "MemoryBudget.h"
#include "GpuDevices.h"
#include "Logger.h"
#include "GpuDebug.h"
#include <vector>
#include <map>
#include <atomic>
#include "VulkanCompositor.h"
#ifdef __APPLE__
#include "MacVulkanInterop.h"
#endif
#include <mutex>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include "VulkanPool.h"
extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/error.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}
#include "VulkanLoader.h"
#include "VulkanQueue.h"
namespace openshot {
namespace {
void Check(int result, const char* operation) {
    if (result >= 0) return;
    char error[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(result, error, sizeof(error));
    throw std::runtime_error(std::string(operation) + ": " + error);
}
struct FrameDeleter { void operator()(AVFrame* f) const { av_frame_free(&f); } };
using OwnedFrame = std::unique_ptr<AVFrame, FrameDeleter>;
OwnedFrame AllocateFrame() {
    OwnedFrame f(av_frame_alloc());
    if (!f) throw std::bad_alloc();
    return f;
}
// Readback failures are rare and hard to reproduce, so log what FFmpeg was given.
void LogReadbackFailure(const AVFrame* frame, int result) {
    auto fc = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
    auto vfc = static_cast<const AVVulkanFramesContext*>(fc->hwctx);
    auto vk = static_cast<const AVVulkanDeviceContext*>(fc->device_ctx->hwctx);
    // FFmpeg translates failed submissions to AVERROR_EXTERNAL. Confirm the
    // VkResult here so callers stop using the dead device immediately.
    ReportVulkanResult(vkDeviceWaitIdle(vk->act_dev));
    bool hostImport = false;
    for (int i = 0; i < vk->nb_enabled_dev_extensions; ++i)
        hostImport |= std::strcmp(vk->enabled_dev_extensions[i], VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) == 0;
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &host};
    vkGetPhysicalDeviceProperties2(vk->phys_dev, &properties);
    char error[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(result, error, sizeof(error));
    const char* format = av_get_pix_fmt_name(fc->sw_format);
    Logger::Instance()->Log(std::string("Vulkan readback failed: ") + error + " (" + std::to_string(result) +
        "); frame " + std::to_string(frame->width) + "x" + std::to_string(frame->height) + "; pool " +
        std::to_string(fc->width) + "x" + std::to_string(fc->height) + " " + (format ? format : "unknown") +
        "; Vulkan format " + std::to_string(vfc->format[0]) + "; tiling " + std::to_string(vfc->tiling) +
        "; usage 0x" + QString::number(vfc->usage, 16).toStdString() + "; host memory import " +
        (hostImport ? "on, alignment " + std::to_string(host.minImportedHostPointerAlignment) : std::string("off")) +
        "; row pitch alignment " + std::to_string(properties.properties.limits.optimalBufferCopyRowPitchAlignment) +
        "; device " + properties.properties.deviceName, Logger::LevelWarning);
}
void Validate(const AVFrame* frame) {
    if (!frame || frame->format != AV_PIX_FMT_VULKAN || !frame->hw_frames_ctx ||
        !frame->data[0] || frame->width <= 0 || frame->height <= 0)
        throw std::invalid_argument("Expected an FFmpeg Vulkan hardware frame");
}
}
namespace { std::atomic<uint64_t> readback_count{0}, upload_failures{0}; }
uint64_t VulkanFrameReadbackCount() { return readback_count.load(std::memory_order_relaxed); }
uint64_t VulkanUploadFailureCount() { return upload_failures.load(std::memory_order_relaxed); }
void RecordVulkanUploadFailure() {
    upload_failures.fetch_add(1, std::memory_order_relaxed);
    gpu_metrics::Record(gpu_metrics::UploadFailure);
}
namespace vulkan_memory {
static Backoff backoff;
void ReportExhaustion() {
    if (backoff.Start())
        Logger::Instance()->Log("Vulkan heap exhausted. Reclaiming pools and limiting allocations",
                                Logger::LevelWarning);
}
bool UnderPressure() { return backoff.Active(); }

namespace {
std::mutex admission;
std::atomic<uint64_t> pending{0}, denied{0};
}
uint64_t DeniedAllocations() { return denied.load(); }
uint64_t PendingBytes() { return pending.load(); }

Reservation::Reservation(uint64_t required) : bytes(required) {
    if (!bytes) return;
    // Serialize check + charge only, never the allocation or a pool lock.
    std::lock_guard<std::mutex> lock(admission);
    // A concurrent allocation can finish while the driver is queried.
    // Include its reservation even if its charge is released meanwhile.
    const auto outstanding = pending.load();
    const auto heap = QueryHeap(false);
    if (heap.budget && !Fits(heap, outstanding, heap.budget / 6))
        low_headroom.store(true, std::memory_order_relaxed);
    if (!Fits(heap, outstanding, bytes) || (!heap.budget && UnderPressure())) {
        ++denied;
        throw InsufficientSpace();
    }
    pending += bytes;
}
Reservation::~Reservation() {
    if (bytes) pending -= bytes;
}

Heap QueryHeap(bool create_device) {
    struct Device { VkPhysicalDevice physical = VK_NULL_HANDLE; bool reports_budget = false, unified = false; };
    static std::mutex mutex;
    static Device device;
    Heap heap;
#ifndef __APPLE__
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (!device.physical) {
            // Logging must not be what starts up the graphics card.
            if (!create_device && !SharedVulkanDeviceCreated()) return heap;
            AVBufferRef* shared = nullptr;
            if (VulkanDeviceLost() || CreateSharedVulkanDevice(&shared) < 0) return heap;
            auto* context = reinterpret_cast<AVHWDeviceContext*>(shared->data);
            device.physical = static_cast<AVVulkanDeviceContext*>(context->hwctx)->phys_dev;
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(device.physical, &properties);
            device.unified = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ||
                             properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
            av_buffer_unref(&shared);
            uint32_t count = 0;
            vkEnumerateDeviceExtensionProperties(device.physical, nullptr, &count, nullptr);
            std::vector<VkExtensionProperties> extensions(count);
            if (vkEnumerateDeviceExtensionProperties(device.physical, nullptr, &count, extensions.data()) == VK_SUCCESS)
                device.reports_budget = std::any_of(extensions.begin(), extensions.end(), [](const auto& extension) {
                    return std::strcmp(extension.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0;
                });
        }
    }
    heap.unified = device.unified;
    if (!device.reports_budget) return heap;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 memory{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget};
    vkGetPhysicalDeviceMemoryProperties2(device.physical, &memory);
    // Images live in the largest device-local heap. Drivers may add small ones.
    VkDeviceSize largest = 0;
    for (uint32_t i = 0; i < memory.memoryProperties.memoryHeapCount; ++i) {
        const auto& candidate = memory.memoryProperties.memoryHeaps[i];
        if (!(candidate.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) || candidate.size <= largest) continue;
        largest = candidate.size;
        heap.usage = budget.heapUsage[i];
        heap.budget = budget.heapBudget[i];
    }
    // GpuDebug: OPENSHOT_GPU_MEMORY_LIMIT_MB pretends the card is smaller.
    if (const char* limit = std::getenv("OPENSHOT_GPU_MEMORY_LIMIT_MB")) {
        const uint64_t bytes = std::strtoull(limit, nullptr, 10) * 1024 * 1024;
        if (bytes && heap.budget) heap.budget = std::min(heap.budget, bytes);
    }
#elif defined(__arm64__) || defined(__aarch64__)
    heap.unified = true;
#endif
    return heap;
}

}

uint64_t VulkanMemoryUsedMiB() { return vulkan_memory::QueryHeap(false).usage / (1024 * 1024); }
uint64_t VulkanMemoryBudgetMiB() { return vulkan_memory::QueryHeap(false).budget / (1024 * 1024); }

bool VulkanRenderingEnabled() {
    const char* backend = std::getenv("OPENSHOT_RENDER_BACKEND");
    return !(backend && std::strcmp(backend, "cpu") == 0) && !VulkanDeviceLost() &&
           LoadVulkan();
}
struct VulkanFrameImage::Impl {
    OwnedFrame frame;
    mutable std::mutex mutex;
    bool premultiplied = false;
    explicit Impl(const AVFrame* source) : frame(AllocateFrame()) {
        Validate(source);
        Check(av_frame_ref(frame.get(), source), "Retain Vulkan frame");
    }
};
VulkanFrameImage::VulkanFrameImage(const AVFrame* frame, bool premultiplied) : impl(new Impl(frame)) { impl->premultiplied = premultiplied; }
bool VulkanFrameImage::IsPremultiplied() const { return impl->premultiplied; }
VulkanFrameImage::~VulkanFrameImage() = default;
int VulkanFrameImage::GetWidth() const { return impl->frame->width; }
int VulkanFrameImage::GetHeight() const { return impl->frame->height; }
const AVFrame* VulkanFrameImage::GetFrame() const { return impl->frame.get(); }
static int64_t VulkanBytes(const AVFrame* source) {
#ifdef __APPLE__
    if (IsMacVulkanFrame(source)) return MacVulkanFrameBytes(source);
#endif
    const auto* frame = reinterpret_cast<const AVVkFrame*>(source->data[0]);
    int64_t bytes = 0;
    for (int i = 0; i < AV_NUM_DATA_POINTERS; ++i) {
        if (frame->mem[i] == VK_NULL_HANDLE) continue;
        bool counted = false;
        for (int j = 0; j < i; ++j) counted |= frame->mem[j] == frame->mem[i];
        if (counted) continue;
        // Planes may share one allocation. Count its full padded allocation once.
        size_t allocation = frame->size[i];
        for (int j = i + 1; j < AV_NUM_DATA_POINTERS; ++j)
            if (frame->mem[j] == frame->mem[i]) allocation = std::max(allocation, frame->size[j]);
        if (allocation > static_cast<uint64_t>(std::numeric_limits<int64_t>::max() - bytes))
            return std::numeric_limits<int64_t>::max();
        bytes += static_cast<int64_t>(allocation);
    }
    return bytes;
}
int64_t VulkanFrameImage::GetBytes() const { return VulkanBytes(impl->frame.get()); }

int vulkan_memory::PoolUsage::Get(AVBufferRef* context, AVFrame* frame) {
    const int result = av_hwframe_get_buffer(context, frame, 0);
    if (result < 0) return result;

    // Track the underlying buffer lifetime, including av_frame_ref copies
    // held by submissions and encoders after a FrameImage is destroyed.
    auto* buffer = frame->buf[0];
    const auto bytes = VulkanBytes(frame);
    auto checkout = std::make_unique<Checkout>(Checkout{active, buffer, bytes});
    auto release = [](void* opaque, uint8_t*) {
        std::unique_ptr<Checkout> item(static_cast<Checkout*>(opaque));
        av_buffer_unref(&item->buffer);
        item->active->bytes -= item->bytes;
        --item->active->count;
    };
    auto* tracked = av_buffer_create(buffer->data, buffer->size, release, checkout.get(), 0);
    if (!tracked) throw std::bad_alloc();
    checkout.release();
    frame->buf[0] = tracked;
    ++active->count;
    active->bytes += bytes;
    if (buffers.insert(frame->data[0]).second) allocated += bytes;
    return result;
}

QImage VulkanFrameImage::Materialize() const {
    std::lock_guard<std::mutex> lock(impl->mutex);
    static std::atomic<uint64_t> trace_count{0};
    const auto trace_id = GpuDebug() ? ++trace_count : 0;
    const bool trace = trace_id && (trace_id <= 20 || trace_id % 100 == 0);
    const auto checkpoint = [&](const auto& stage) {
        if (trace)
            Logger::Instance()->Log("GPU CPU image " + std::to_string(trace_id) + ": " + stage,
                                    Logger::LevelInfo);
    };
    if (trace) checkpoint("readback begin; size=" + std::to_string(GetWidth()) + "x" + std::to_string(GetHeight()));
    auto cpu = AllocateFrame();
#ifdef __APPLE__
    if (IsMacVulkanFrame(impl->frame.get()))
        Check(ReadMacVulkanFrame(cpu.get(), impl->frame.get()), "Read back Mac Vulkan frame");
    else
#endif
    {
        const int result = vulkan_memory::Readback([&] {
            return av_hwframe_transfer_data(cpu.get(), impl->frame.get(), 0);
        }, [&] {
            if (VulkanDeviceLost()) return false;
            Logger::Instance()->Log("Vulkan readback ran out of memory. Releasing cached surfaces and retrying once",
                                    Logger::LevelWarning);
            cpu = AllocateFrame();
            ReleaseVulkanUploads();
            vulkan_memory::DropOutputPools();
            return !VulkanDeviceLost();
        });
        if (result < 0) LogReadbackFailure(impl->frame.get(), result);
        Check(result, "Read back Vulkan frame");
    }
    if (trace) {
        const char* format = av_get_pix_fmt_name(AVPixelFormat(cpu->format));
        checkpoint("readback complete; size=" + std::to_string(cpu->width) + "x" +
                   std::to_string(cpu->height) + "; format=" + (format ? format : "unknown") +
                   "; strides=" + std::to_string(cpu->linesize[0]) + "," +
                   std::to_string(cpu->linesize[1]) + "," + std::to_string(cpu->linesize[2]));
    }
    const auto readbacks = readback_count.fetch_add(1,std::memory_order_relaxed) + 1;
    gpu_metrics::Record(gpu_metrics::Readback);
    // GpuDebug: say why frames are copied back ("Other" is work outside the
    // timeline, such as thumbnails), for the first 20 and every 100th.
    if (GpuDebug() && (readbacks <= 20 || readbacks % 100 == 0))
        Logger::Instance()->Log("GPU debug readback " + std::to_string(readbacks) + ": reason " +
            gpu_metrics::CurrentReason() + "; " + std::to_string(GetWidth()) + "x" + std::to_string(GetHeight()),
            Logger::LevelInfo);
    Check(av_frame_copy_props(cpu.get(), impl->frame.get()), "Copy Vulkan frame metadata");
    // libswscale can write a vector past the visible pixels on a short row.
    // Let FFmpeg allocate the row stride and padding, including the last row.
    auto result = AllocateFrame();
    result->format = AV_PIX_FMT_RGBA;
    result->width = GetWidth();
    result->height = GetHeight();
    Check(av_frame_get_buffer(result.get(), 0), "Allocate readback conversion pixels");
    checkpoint("color converter begin");
    auto* scaler = sws_getContext(cpu->width, cpu->height, AVPixelFormat(cpu->format),
        result->width, result->height, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!scaler) throw std::runtime_error("Unable to create Vulkan readback color converter");
    std::unique_ptr<SwsContext, decltype(&sws_freeContext)> owned_scaler(scaler, sws_freeContext);
    int space = SWS_CS_DEFAULT;
    switch (cpu->colorspace) {
        case AVCOL_SPC_BT709: space = SWS_CS_ITU709; break;
        case AVCOL_SPC_BT2020_NCL: case AVCOL_SPC_BT2020_CL: space = SWS_CS_BT2020; break;
        case AVCOL_SPC_SMPTE240M: space = SWS_CS_SMPTE240M; break;
        default: break;
    }
    const int* coefficients = sws_getCoefficients(space);
    Check(sws_setColorspaceDetails(scaler, coefficients, cpu->color_range == AVCOL_RANGE_JPEG,
        coefficients, 1, 0, 1 << 16, 1 << 16), "Set readback color conversion");
    checkpoint("pixel conversion begin");
    Check(sws_scale(scaler, cpu->data, cpu->linesize, 0, cpu->height, result->data, result->linesize), "Convert readback pixels");
    checkpoint("pixel conversion complete; QImage conversion begin");
    const QImage pixels(static_cast<const uchar*>(result->data[0]), result->width, result->height,
        result->linesize[0], impl->premultiplied ? QImage::Format_RGBA8888_Premultiplied : QImage::Format_RGBA8888);
    QImage converted = impl->premultiplied ? pixels.copy() : pixels.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    if (converted.isNull()) throw std::bad_alloc();
    checkpoint("QImage conversion complete");
    return converted;
}
struct VulkanFrameProcessor::Impl {};
VulkanFrameProcessor::VulkanFrameProcessor() : impl(new Impl) {}
VulkanFrameProcessor::~VulkanFrameProcessor() = default;
void VulkanFrameProcessor::Reset() {}
std::shared_ptr<const FrameImage> VulkanFrameProcessor::Process(const AVFrame* frame, int width, int height,
    const color::SourceColor& color, bool high_quality) {
#ifdef __APPLE__
    OwnedFrame imported;
    if (frame && frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
        imported.reset(ImportVideoToolboxFrame(frame));
        frame = imported.get();
    }
#endif
    Validate(frame);
    if (width <= 0 || height <= 0) throw std::invalid_argument("Invalid Vulkan output dimensions");
    auto source = std::make_shared<VulkanFrameImage>(frame);
    return DecodeVulkanImage(source, width, height, color, high_quality);
}
namespace {
struct BufferDeleter { void operator()(AVBufferRef* p) const { av_buffer_unref(&p); } };
using OwnedBuffer = std::unique_ptr<AVBufferRef, BufferDeleter>;
// The upload cache mutex serializes use of this staging storage and command buffer.
// Completed uploads leave no retained frame reference in this object.
constexpr uint64_t upload_timeout_ns = 5ull * 1000 * 1000 * 1000;
class UploadStaging {
    OwnedBuffer device_owner;
    AVHWDeviceContext* device_context;
    AVVulkanDeviceContext* vk;
    VkCommandPool commands = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize capacity = 0;
    bool coherent = false;
    bool pending = false;
    bool stuck = false;
    OwnedFrame pending_frame;
    PFN_vkCmdCopyBufferToImage copy_to_image = nullptr;

    static void CheckResult(VkResult result, const char* operation) {
        ReportVulkanResult(result);
        if (result != VK_SUCCESS)
            throw std::runtime_error(std::string(operation) + ": " + VulkanResultName(result));
    }
    void ReleaseBuffer() {
        if (mapped) vkUnmapMemory(vk->act_dev, memory);
        if (buffer) vkDestroyBuffer(vk->act_dev, buffer, nullptr);
        if (memory) vkFreeMemory(vk->act_dev, memory, nullptr);
        mapped = nullptr;
        buffer = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
        capacity = 0;
    }
    void Release() {
        if (pending && (stuck || vkWaitForFences(vk->act_dev, 1, &fence, VK_TRUE, upload_timeout_ns) != VK_SUCCESS)) {
            // The GPU may still use these objects. Keep them until exit
            // instead of destroying them under a submission that never ended.
            (void) pending_frame.release();
            (void) device_owner.release();
            return;
        }
        pending_frame.reset();
        ReleaseBuffer();
        if (fence) vkDestroyFence(vk->act_dev, fence, nullptr);
        if (commands) vkDestroyCommandPool(vk->act_dev, commands, nullptr);
    }
    void Wait() {
        if (!pending) return;
        const VkResult waited = vkWaitForFences(vk->act_dev, 1, &fence, VK_TRUE, upload_timeout_ns);
        if (waited == VK_TIMEOUT) {
            // Every upload shares this lock, so an endless wait would stop all
            // playback without an error. Treat it like a lost device: the
            // session continues on the CPU.
            stuck = true;
            Logger::Instance()->Log("GPU image upload timed out", Logger::LevelWarning);
            ReportVulkanResult(VK_ERROR_DEVICE_LOST);
            throw std::runtime_error("Wait for image upload: timed out");
        }
        CheckResult(waited, "Wait for image upload");
        pending = false;
        pending_frame.reset();
        CheckResult(vkResetFences(vk->act_dev, 1, &fence), "Reset upload fence");
    }
    void Reserve(VkDeviceSize size) {
        if (capacity >= size) return;
        ReleaseBuffer();
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = size;
        info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        CheckResult(vkCreateBuffer(vk->act_dev, &info, nullptr, &buffer), "Create upload staging buffer");
        VkMemoryRequirements requirements;
        vkGetBufferMemoryRequirements(vk->act_dev, buffer, &requirements);
        VkPhysicalDeviceMemoryProperties properties;
        vkGetPhysicalDeviceMemoryProperties(vk->phys_dev, &properties);
        uint32_t type = UINT32_MAX;
        for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
            const auto flags = properties.memoryTypes[i].propertyFlags;
            if (!(requirements.memoryTypeBits & (1u << i)) || !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
            type = i;
            if (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) break;
        }
        if (type == UINT32_MAX) throw std::runtime_error("No host-visible upload staging memory");
        coherent = properties.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = type;
        vulkan_memory::Reservation reserve(
            properties.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? requirements.size : 0);
        CheckResult(vkAllocateMemory(vk->act_dev, &allocation, nullptr, &memory), "Allocate upload staging memory");
        CheckResult(vkBindBufferMemory(vk->act_dev, buffer, memory, 0), "Bind upload staging memory");
        CheckResult(vkMapMemory(vk->act_dev, memory, 0, VK_WHOLE_SIZE, 0, &mapped), "Map upload staging memory");
        capacity = size;
    }
public:
    explicit UploadStaging(AVBufferRef* owner) : device_owner(av_buffer_ref(owner)) {
        if (!device_owner) throw std::bad_alloc();
        device_context = reinterpret_cast<AVHWDeviceContext*>(device_owner->data);
        vk = static_cast<AVVulkanDeviceContext*>(device_context->hwctx);
        try {
            const int selected = VulkanComputeQueueFamily(vk);
            if (selected < 0) throw std::runtime_error("No Vulkan upload queue");
            family = selected;
            vkGetDeviceQueue(vk->act_dev, family, 0, &queue);
            copy_to_image = reinterpret_cast<PFN_vkCmdCopyBufferToImage>(vkGetDeviceProcAddr(vk->act_dev, "vkCmdCopyBufferToImage"));
            if (!copy_to_image) throw std::runtime_error("Vulkan buffer-to-image copy unavailable");
            VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pool.queueFamilyIndex = family;
            pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            CheckResult(vkCreateCommandPool(vk->act_dev, &pool, nullptr, &commands), "Create upload command pool");
            VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            allocate.commandPool = commands;
            allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocate.commandBufferCount = 1;
            CheckResult(vkAllocateCommandBuffers(vk->act_dev, &allocate, &command), "Allocate upload commands");
            VkFenceCreateInfo create{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            CheckResult(vkCreateFence(vk->act_dev, &create, nullptr, &fence), "Create upload fence");
        } catch (...) {
            Release();
            throw;
        }
    }
    ~UploadStaging() { Release(); }
    void Upload(const QImage& pixels, AVFrame* frame) {
        Wait();
        const VkDeviceSize row_bytes = VkDeviceSize(pixels.width()) * 4;
        Reserve(row_bytes * pixels.height());
        for (int y = 0; y < pixels.height(); ++y)
            std::memcpy(static_cast<uint8_t*>(mapped) + y * row_bytes, pixels.constScanLine(y), row_bytes);
        if (!coherent) {
            VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
            range.memory = memory;
            range.size = VK_WHOLE_SIZE;
            CheckResult(vkFlushMappedMemoryRanges(vk->act_dev, 1, &range), "Flush upload staging memory");
        }
        auto* context = reinterpret_cast<AVHWFramesContext*>(frame->hw_frames_ctx->data);
        auto* frames = static_cast<AVVulkanFramesContext*>(context->hwctx);
        auto* image = reinterpret_cast<AVVkFrame*>(frame->data[0]);
        frames->lock_frame(context, image);
        try {
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            CheckResult(vkBeginCommandBuffer(command, &begin), "Begin upload commands");
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            barrier.srcAccessMask = image->access[0];
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.oldLayout = image->layout[0];
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrier.srcQueueFamilyIndex = image->queue_family[0];
            barrier.dstQueueFamilyIndex = image->queue_family[0] == VK_QUEUE_FAMILY_IGNORED ? VK_QUEUE_FAMILY_IGNORED : family;
            barrier.image = image->img[0];
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &barrier);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {uint32_t(pixels.width()), uint32_t(pixels.height()), 1};
            copy_to_image(command, buffer, image->img[0], barrier.newLayout, 1, &region);
            CheckResult(vkEndCommandBuffer(command), "End upload commands");
            const uint64_t wait = image->sem_value[0];
            const uint64_t signal = wait + 1;
            VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
            timeline.waitSemaphoreValueCount = timeline.signalSemaphoreValueCount = 1;
            timeline.pWaitSemaphoreValues = &wait;
            timeline.pSignalSemaphoreValues = &signal;
            const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, &timeline};
            submit.waitSemaphoreCount = submit.signalSemaphoreCount = 1;
            submit.pWaitSemaphores = submit.pSignalSemaphores = &image->sem[0];
            submit.pWaitDstStageMask = &stage;
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &command;
            pending_frame = AllocateFrame();
            Check(av_frame_ref(pending_frame.get(), frame), "Retain pending upload frame");
            vk->lock_queue(device_context, family, 0);
            const auto result = vkQueueSubmit(queue, 1, &submit, fence);
            vk->unlock_queue(device_context, family, 0);
            CheckResult(result, "Submit image upload");
            pending = true;
            image->sem_value[0] = signal;
            image->layout[0] = barrier.newLayout;
            image->access[0] = VK_ACCESS_TRANSFER_WRITE_BIT;
            image->queue_family[0] = barrier.dstQueueFamilyIndex;
        } catch (...) {
            frames->unlock_frame(context, image);
            throw;
        }
        frames->unlock_frame(context, image);
        Wait();
    }
};
struct UploadCache {
    struct Entry { std::shared_ptr<const FrameImage> surface; int64_t bytes; uint64_t age; const void* pool; };
    struct Pool {
        OwnedBuffer frames;
        uint64_t age;
        vulkan_memory::PoolUsage usage;
    };
    std::mutex mutex;
    std::unique_ptr<UploadStaging> staging;
    std::map<qint64, Entry> entries;
    // One frame pool per image size. A pool per upload leaked its device
    // memory on NVIDIA (about 1.5 MiB per 600x600 upload) and was slow.
    std::map<std::pair<int, int>, Pool> pools;
    int64_t bytes = 0;
    uint64_t clock = 0;
};
// Never destroyed: freeing cached Vulkan frames from a static destructor at
// process exit crashes the Windows NVIDIA driver, which may already be unloading.
UploadCache& Uploads() { static auto* cache = new UploadCache; return *cache; }
constexpr int64_t upload_budget = 64 * 1024 * 1024;
// A pool keeps every buffer it ever created, so after a burst of retained
// images it holds spare buffers for good. Retire it once it holds more spare
// buffers than steady playback needs. Uploading or reusing a buffer never
// retires a pool by itself: creating pools is slow and leaks on some drivers.
constexpr int64_t spare_buffer_limit = 32;
constexpr int64_t spare_bytes_limit = upload_budget / 4;
bool HoldsTooManySpares(const UploadCache::Pool& pool) {
    const int64_t spare_buffers = pool.usage.SpareCount();
    const int64_t spare_bytes = pool.usage.SpareBytes();
    return spare_buffers > spare_buffer_limit || (spare_buffers > 2 && spare_bytes > spare_bytes_limit);
}
void RetireUploadPool(UploadCache& cache, decltype(UploadCache::pools)::iterator pool) {
    const auto* context = pool->second.frames->data;
    for (auto entry = cache.entries.begin(); entry != cache.entries.end();) {
        if (entry->second.pool != context) {
            ++entry;
            continue;
        }
        cache.bytes -= entry->second.bytes;
        entry = cache.entries.erase(entry);
    }
    cache.pools.erase(pool);
}
void RetireOldestUploadPool(UploadCache& cache) {
    RetireUploadPool(cache, std::min_element(cache.pools.begin(), cache.pools.end(),
        [](const auto& a, const auto& b) { return a.second.age < b.second.age; }));
}
// Only spare buffers and the upload cache's own image references are
// disposable. Charging the entire pool would retire it repeatedly while
// playback still holds its frames, without reclaiming those frames.
uint64_t RetainedUploads(const UploadCache& cache) {
    uint64_t bytes = cache.bytes;
    for (const auto& item : cache.pools) {
        bytes += item.second.usage.SpareBytes();
    }
    return bytes;
}
void TrimUploads(UploadCache& cache) {
    auto retained = RetainedUploads(cache);
    const auto allowance = memory::ReservePool(memory::Pool::Upload, retained);
    while (retained > allowance && !cache.pools.empty()) {
        RetireOldestUploadPool(cache);
        retained = RetainedUploads(cache);
    }
    if (retained != allowance) memory::ReservePool(memory::Pool::Upload, retained);
}
AVBufferRef* UploadPool(UploadCache& cache, int width, int height) {
    auto found = cache.pools.find({width, height});
    if (found != cache.pools.end()) {
        // Returned FFmpeg buffers remain pooled. Bound the pool's lifetime so
        // a burst of retained frames cannot leave a permanent high-water mark.
        if (!HoldsTooManySpares(found->second)) {
            found->second.age = ++cache.clock;
            return found->second.frames.get();
        }
        RetireUploadPool(cache, found);
    }
    AVBufferRef* device_ptr = nullptr;
    Check(CreateSharedVulkanDevice(&device_ptr), "Create image upload device");
    OwnedBuffer device(device_ptr);
    OwnedBuffer pool(av_hwframe_ctx_alloc(device.get()));
    if (!pool) throw std::bad_alloc();
    auto* context = reinterpret_cast<AVHWFramesContext*>(pool->data);
    context->format = AV_PIX_FMT_VULKAN;
    context->sw_format = AV_PIX_FMT_RGBA;
    context->width = width; context->height = height;
    auto* vk = reinterpret_cast<AVVulkanFramesContext*>(context->hwctx);
    vk->usage = static_cast<VkImageUsageFlagBits>(VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    Check(av_hwframe_ctx_init(pool.get()), "Initialize image upload pool");
    // Images still in use keep their own pool reference after it is dropped here.
    if (cache.pools.size() >= 8)
        RetireOldestUploadPool(cache);
    auto* frames = pool.get();
    cache.pools.emplace(std::make_pair(width, height), UploadCache::Pool{std::move(pool), ++cache.clock});
    return frames;
}
// Allocates a pooled GPU image and returns it with its use recorded, so the
// pool knows which of its buffers are spare.
std::shared_ptr<const VulkanFrameImage> AllocateUploadImage(UploadCache& cache, int width, int height, AVFrame* frame) {
    auto* context = UploadPool(cache, width, height);
    auto& pool = cache.pools.at({width, height});
    {
        vulkan_memory::Reservation reserve(pool.usage.SpareCount() > 0 ? 0 : uint64_t(width) * height * 4);
        Check(pool.usage.Get(context, frame), "Allocate uploaded image");
    }
    auto tracked = std::make_shared<VulkanFrameImage>(frame, true);
    TrimUploads(cache);
    return tracked;
}

}
std::shared_ptr<const FrameImage> AllocateVulkanImage(int width,int height) {
    if(width<=0 || height<=0) throw std::invalid_argument("Invalid Vulkan image dimensions");
    auto& cache=Uploads();const std::lock_guard<std::mutex> lock(cache.mutex);
    auto gpu=AllocateFrame();
    return AllocateUploadImage(cache,width,height,gpu.get());
}
std::shared_ptr<const FrameImage> UploadVulkanImage(const QImage& image) {
    if (image.isNull()) throw std::invalid_argument("Cannot upload an empty image");
    auto& cache = Uploads();
    const std::lock_guard<std::mutex> lock(cache.mutex);
    TrimUploads(cache);
    const auto key = image.cacheKey();
    auto found = cache.entries.find(key);
    if (found != cache.entries.end()) {
        found->second.age = ++cache.clock;
        // A pool whose images are still being drawn is not the oldest one.
        const auto pool = cache.pools.find({image.width(), image.height()});
        if (pool != cache.pools.end() && pool->second.frames->data == found->second.pool)
            pool->second.age = ++cache.clock;
        return found->second.surface;
    }
    QImage rgba = image.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    if (rgba.isNull()) throw std::bad_alloc();
    auto gpu = AllocateFrame();
    std::shared_ptr<const FrameImage> surface = AllocateUploadImage(cache, image.width(), image.height(), gpu.get());
    auto* frames = reinterpret_cast<AVHWFramesContext*>(gpu->hw_frames_ctx->data);
    if (!cache.staging) cache.staging = std::make_unique<UploadStaging>(frames->device_ref);
    try {
        cache.staging->Upload(rgba, gpu.get());
    } catch (...) {
        // Retire partially allocated resources and any submitted work before retrying.
        cache.staging.reset();
        throw;
    }
    gpu_metrics::Record(gpu_metrics::Upload);
#ifdef __APPLE__
    // Cache an IOSurface-backed image, so CPU fallback uses the synchronized
    // Metal bridge instead of FFmpeg's generic MoltenVK staging-buffer readback.
    surface = RenderVulkanImage(surface, nullptr, image.width(), image.height(),
                               QTransform(), 1.0, Qt::transparent);
#endif
    const int64_t size = surface->GetBytes();
    constexpr int64_t budget = upload_budget;
    if (size <= budget && cache.pools.count({image.width(), image.height()})) {
        while (!cache.entries.empty() && (cache.bytes + size > budget || cache.entries.size() >= 16)) {
            auto oldest = std::min_element(cache.entries.begin(), cache.entries.end(),
                [](const auto& a, const auto& b) { return a.second.age < b.second.age; });
            cache.bytes -= oldest->second.bytes;
            cache.entries.erase(oldest);
        }
        cache.entries.emplace(key, UploadCache::Entry{surface, size, ++cache.clock, gpu->hw_frames_ctx->data});
        cache.bytes += size;
        TrimUploads(cache);
    }
    return surface;
}
void ReleaseVulkanUploads() {
    auto& cache = Uploads();
    const std::lock_guard<std::mutex> lock(cache.mutex);
    cache.staging.reset();
    cache.entries.clear(); cache.bytes = 0;
    cache.pools.clear();
    memory::ReservePool(memory::Pool::Upload, 0);
}

}
