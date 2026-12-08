// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "VulkanDecodeTrace.h"
#include "GpuDebug.h"
#include "Logger.h"
#include <QThread>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <sstream>
#ifdef __linux__
#include <sys/syscall.h>
#include <unistd.h>
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext_vulkan.h>
}

namespace openshot {
namespace {
// One shared FFmpeg device is published before decoder workers start. Only
// that device is hooked; calls for other devices retain their original loader.
struct Functions {
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr instanceProc = nullptr;
    PFN_vkGetDeviceProcAddr deviceProc = nullptr;
#define TRACE_FUNCTIONS(X) \
    X(vkCreateVideoSessionKHR) X(vkDestroyVideoSessionKHR) \
    X(vkCreateVideoSessionParametersKHR) X(vkUpdateVideoSessionParametersKHR) \
    X(vkDestroyVideoSessionParametersKHR) X(vkCmdBeginVideoCodingKHR) \
    X(vkCmdControlVideoCodingKHR) X(vkCmdDecodeVideoKHR) X(vkCmdEndVideoCodingKHR) \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkQueueSubmit2)
#define DECLARE(name) PFN_##name name = nullptr;
    TRACE_FUNCTIONS(DECLARE)
#undef DECLARE
} functions;
std::mutex installMutex;
std::atomic<uint64_t> sequence{0};
quintptr NativeThreadId() {
#ifdef __linux__
    return static_cast<quintptr>(syscall(SYS_gettid));
#else
    // On Windows Qt returns GetCurrentThreadId(), matching minidump thread IDs.
    return reinterpret_cast<quintptr>(QThread::currentThreadId());
#endif
}

template<class Describe>
uint64_t Begin(const char* operation, Describe describe) noexcept {
    if (!VulkanDecodeTraceEnabled()) return 0;
    const auto id = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    try {
        std::ostringstream out;
        out << "Vulkan decode trace " << id << " OS-thread=0x" << std::hex
            << NativeThreadId() << std::dec
            << ' ' << operation << " begin";
        describe(out);
        Logger::Instance()->Log(out.str(), Logger::LevelInfo);
    } catch (...) { /* Logging allocation errors must not stop a driver call. */ }
    return id;
}
template<class Describe>
void End(uint64_t id, const char* operation, VkResult result, Describe describe) noexcept {
    if (!id) return;
    try {
        std::ostringstream out;
        out << "Vulkan decode trace " << id << ' ' << operation << " complete; result=" << result;
        describe(out);
        Logger::Instance()->Log(out.str(), Logger::LevelInfo);
    } catch (...) {}
}
void End(uint64_t id, const char* operation, VkResult result = VK_SUCCESS) noexcept {
    End(id, operation, result, [](auto&) {});
}
void Picture(std::ostream& out, const VkVideoPictureResourceInfoKHR* picture) {
    if (!picture) { out << "null"; return; }
    out << "{view=" << picture->imageViewBinding << ",layer=" << picture->baseArrayLayer
        << ",offset=" << picture->codedOffset.x << ',' << picture->codedOffset.y
        << ",extent=" << picture->codedExtent.width << 'x' << picture->codedExtent.height << '}';
}
void References(std::ostream& out, uint32_t count, const VkVideoReferenceSlotInfoKHR* references) {
    out << " refs=" << count << '[';
    if (!references && count) out << "null";
    else for (uint32_t i = 0; i < count && i < 33; ++i) {
        if (i) out << ';';
        out << references[i].slotIndex << ':';
        Picture(out, references[i].pPictureResource);
        auto* next = static_cast<const VkBaseInStructure*>(references[i].pNext);
        for (int j = 0; next && j < 32; ++j, next = next->pNext) {
            if (next->sType != VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR) continue;
            auto* dpb = reinterpret_cast<const VkVideoDecodeH264DpbSlotInfoKHR*>(next);
            if (dpb->pStdReferenceInfo) {
                const auto& ref = *dpb->pStdReferenceInfo;
                out << "{frame-num=" << ref.FrameNum << ",poc=" << ref.PicOrderCnt[0] << ',' << ref.PicOrderCnt[1]
                    << ",long-term=" << ref.flags.used_for_long_term_reference << ",missing=" << ref.flags.is_non_existing << '}';
            }
        }
    }
    if (count > 33) out << ";truncated";
    out << ']';
}
void Parameters(std::ostream& out, const void* chain) {
    auto* next = static_cast<const VkBaseInStructure*>(chain);
    for (int i = 0; next && i < 32; ++i, next = next->pNext) {
        const VkVideoDecodeH264SessionParametersAddInfoKHR* add = nullptr;
        if (next->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR)
            add = reinterpret_cast<const VkVideoDecodeH264SessionParametersCreateInfoKHR*>(next)->pParametersAddInfo;
        else if (next->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR)
            add = reinterpret_cast<const VkVideoDecodeH264SessionParametersAddInfoKHR*>(next);
        if (!add) continue;
        out << " SPS=" << add->stdSPSCount << '[';
        if (add->pStdSPSs) for (uint32_t j = 0; j < add->stdSPSCount && j < 32; ++j) {
            const auto& sps = add->pStdSPSs[j];
            out << unsigned(sps.seq_parameter_set_id) << ":profile=" << sps.profile_idc
                << ",level=" << sps.level_idc << ",chroma=" << sps.chroma_format_idc
                << ",depth=" << unsigned(sps.bit_depth_luma_minus8 + 8) << ',' << unsigned(sps.bit_depth_chroma_minus8 + 8)
                << ",max-refs=" << unsigned(sps.max_num_ref_frames) << ';';
        }
        out << "] PPS=" << add->stdPPSCount << '[';
        if (add->pStdPPSs) for (uint32_t j = 0; j < add->stdPPSCount && j < 256; ++j)
            out << unsigned(add->pStdPPSs[j].pic_parameter_set_id) << ':' << unsigned(add->pStdPPSs[j].seq_parameter_set_id) << ',';
        out << ']';
    }
}

VKAPI_ATTR VkResult VKAPI_CALL CreateSession(VkDevice device, const VkVideoSessionCreateInfoKHR* info,
    const VkAllocationCallbacks* allocator, VkVideoSessionKHR* session) {
    const auto id = Begin("vkCreateVideoSessionKHR", [&](auto& out) {
        if (info) out << " queue-family=" << info->queueFamilyIndex << " extent="
            << info->maxCodedExtent.width << 'x' << info->maxCodedExtent.height
            << " dpb-slots=" << info->maxDpbSlots << " active-refs=" << info->maxActiveReferencePictures;
    });
    const auto result = functions.vkCreateVideoSessionKHR(device, info, allocator, session);
    End(id, "vkCreateVideoSessionKHR", result, [&](auto& out) {
        if (result == VK_SUCCESS && session) out << " session=" << *session;
    });
    return result;
}
VKAPI_ATTR void VKAPI_CALL DestroySession(VkDevice device, VkVideoSessionKHR session, const VkAllocationCallbacks* allocator) {
    const auto id = Begin("vkDestroyVideoSessionKHR", [&](auto& out) { out << " session=" << session; });
    functions.vkDestroyVideoSessionKHR(device, session, allocator);
    End(id, "vkDestroyVideoSessionKHR");
}
VKAPI_ATTR VkResult VKAPI_CALL CreateParameters(VkDevice device, const VkVideoSessionParametersCreateInfoKHR* info,
    const VkAllocationCallbacks* allocator, VkVideoSessionParametersKHR* parameters) {
    const auto id = Begin("vkCreateVideoSessionParametersKHR", [&](auto& out) {
        if (info) {
            out << " session=" << info->videoSession << " template=" << info->videoSessionParametersTemplate;
            Parameters(out, info->pNext);
        }
    });
    const auto result = functions.vkCreateVideoSessionParametersKHR(device, info, allocator, parameters);
    End(id, "vkCreateVideoSessionParametersKHR", result, [&](auto& out) {
        if (result == VK_SUCCESS && parameters) out << " parameters=" << *parameters;
    });
    return result;
}
VKAPI_ATTR VkResult VKAPI_CALL UpdateParameters(VkDevice device, VkVideoSessionParametersKHR parameters,
    const VkVideoSessionParametersUpdateInfoKHR* info) {
    const auto id = Begin("vkUpdateVideoSessionParametersKHR", [&](auto& out) {
        out << " parameters=" << parameters;
        if (info) {
            out << " update-sequence=" << info->updateSequenceCount;
            Parameters(out, info->pNext);
        }
    });
    const auto result = functions.vkUpdateVideoSessionParametersKHR(device, parameters, info);
    End(id, "vkUpdateVideoSessionParametersKHR", result);
    return result;
}
VKAPI_ATTR void VKAPI_CALL DestroyParameters(VkDevice device, VkVideoSessionParametersKHR parameters,
    const VkAllocationCallbacks* allocator) {
    const auto id = Begin("vkDestroyVideoSessionParametersKHR", [&](auto& out) { out << " parameters=" << parameters; });
    functions.vkDestroyVideoSessionParametersKHR(device, parameters, allocator);
    End(id, "vkDestroyVideoSessionParametersKHR");
}
VKAPI_ATTR void VKAPI_CALL BeginCoding(VkCommandBuffer command, const VkVideoBeginCodingInfoKHR* info) {
    const auto id = Begin("vkCmdBeginVideoCodingKHR", [&](auto& out) {
        out << " command=" << command;
        if (info) {
            out << " session=" << info->videoSession << " parameters=" << info->videoSessionParameters;
            References(out, info->referenceSlotCount, info->pReferenceSlots);
        }
    });
    functions.vkCmdBeginVideoCodingKHR(command, info);
    End(id, "vkCmdBeginVideoCodingKHR");
}
VKAPI_ATTR void VKAPI_CALL ControlCoding(VkCommandBuffer command, const VkVideoCodingControlInfoKHR* info) {
    const auto id = Begin("vkCmdControlVideoCodingKHR", [&](auto& out) {
        out << " command=" << command;
        if (info) out << " flags=" << info->flags;
    });
    functions.vkCmdControlVideoCodingKHR(command, info);
    End(id, "vkCmdControlVideoCodingKHR");
}
// INTEL DRIVER WORKAROUND (Windows, seen in 32.0.101.6790 and .9033):
// Intel's driver does not copy the handles out of VkVideoDecodeInfoKHR.
// It keeps the addresses of the bitstream buffer and image view fields inside
// the caller's structures and reads them again on later decodes: a keyframe
// reuses the output picture record saved by the session's first decode. FFmpeg
// allocates those structures per picture and frees them, so the driver ends up
// reading recycled memory and crashes inside vkCmdDecodeVideoKHR when it finds
// null there. Vulkan only requires the structures to outlive the call.
//
// Hand every driver the same permanent copy instead. Whatever address a driver
// keeps then always holds the handles of the decode it is recording. Unused
// picture entries repeat the output picture, so none is ever stale. The copy is
// shared by all decoders, so recording is serialized; it is never freed.
struct StableDecode {
    static constexpr uint32_t capacity = 64;  // Well above any codec's DPB size
    std::mutex mutex;
    VkVideoDecodeInfoKHR info;
    VkVideoReferenceSlotInfoKHR setup;
    VkVideoPictureResourceInfoKHR setupPicture;
    std::array<VkVideoReferenceSlotInfoKHR, capacity> references;
    std::array<VkVideoPictureResourceInfoKHR, capacity> pictures;
#ifdef VK_KHR_video_decode_av1
    VkVideoDecodeAV1PictureInfoKHR av1;
    StdVideoDecodeAV1PictureInfo av1Picture;
    StdVideoAV1FilmGrain noFilmGrain{};
#endif
};
StableDecode& stableDecode = *new StableDecode;

// Returns false when the request cannot be represented; the caller's own
// structures are then used unchanged.
bool CopyDecode(const VkVideoDecodeInfoKHR& source, StableDecode& stable) {
    if (source.referenceSlotCount > StableDecode::capacity ||
        (source.referenceSlotCount && !source.pReferenceSlots))
        return false;
    stable.info = source;
#ifdef VK_KHR_video_decode_av1
    // INTEL DRIVER WORKAROUND (Windows, seen in 32.0.101.6790 and .9033):
    // the driver reads the AV1 film grain parameters without checking the
    // pointer, and crashes on the null FFmpeg passes for frames that apply no
    // film grain. Point it at empty parameters instead. Other drivers ignore
    // them when apply_grain is 0.
    const auto* av1 = static_cast<const VkVideoDecodeAV1PictureInfoKHR*>(source.pNext);
    if (av1 && av1->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR &&
        av1->pStdPictureInfo && !av1->pStdPictureInfo->pFilmGrain) {
        stable.av1Picture = *av1->pStdPictureInfo;
        stable.av1Picture.pFilmGrain = &stable.noFilmGrain;
        stable.av1 = *av1;
        stable.av1.pStdPictureInfo = &stable.av1Picture;
        stable.info.pNext = &stable.av1;
    }
#endif
    stable.setupPicture = source.dstPictureResource;
    if (source.pSetupReferenceSlot) {
        stable.setup = *source.pSetupReferenceSlot;
        if (stable.setup.pPictureResource) {
            stable.setupPicture = *stable.setup.pPictureResource;
            stable.setup.pPictureResource = &stable.setupPicture;
        }
        stable.info.pSetupReferenceSlot = &stable.setup;
    }
    for (uint32_t i = 0; i < StableDecode::capacity; ++i) {
        stable.pictures[i] = source.dstPictureResource;
        if (i >= source.referenceSlotCount) continue;
        stable.references[i] = source.pReferenceSlots[i];
        if (stable.references[i].pPictureResource) {
            stable.pictures[i] = *stable.references[i].pPictureResource;
            stable.references[i].pPictureResource = &stable.pictures[i];
        }
    }
    stable.info.pReferenceSlots = source.referenceSlotCount ? stable.references.data() : nullptr;
    return true;
}
void DriverDecode(VkCommandBuffer command, const VkVideoDecodeInfoKHR* info) {
    if (!info) { functions.vkCmdDecodeVideoKHR(command, info); return; }
    const std::lock_guard<std::mutex> lock(stableDecode.mutex);
    functions.vkCmdDecodeVideoKHR(command, CopyDecode(*info, stableDecode) ? &stableDecode.info : info);
}
VKAPI_ATTR void VKAPI_CALL Decode(VkCommandBuffer command, const VkVideoDecodeInfoKHR* info) {
    const auto id = Begin("vkCmdDecodeVideoKHR", [&](auto& out) {
        out << " command=" << command;
        if (!info) { out << " info=null"; return; }
        out << " bitstream=" << info->srcBuffer << " offset=" << info->srcBufferOffset
            << " range=" << info->srcBufferRange << " output=";
        Picture(out, &info->dstPictureResource);
        out << " setup=";
        if (info->pSetupReferenceSlot) {
            out << info->pSetupReferenceSlot->slotIndex << ':';
            Picture(out, info->pSetupReferenceSlot->pPictureResource);
        } else out << "null";
        References(out, info->referenceSlotCount, info->pReferenceSlots);
        auto* next = static_cast<const VkBaseInStructure*>(info->pNext);
        for (int i = 0; next && i < 32; ++i, next = next->pNext) {
            if (next->sType != VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR) continue;
            auto* h264 = reinterpret_cast<const VkVideoDecodeH264PictureInfoKHR*>(next);
            out << " H264 slices=" << h264->sliceCount;
            if (h264->pStdPictureInfo) {
                const auto& picture = *h264->pStdPictureInfo;
                out << " frame-num=" << picture.frame_num << " sps=" << unsigned(picture.seq_parameter_set_id)
                    << " pps=" << unsigned(picture.pic_parameter_set_id) << " idr=" << picture.flags.IdrPicFlag
                    << " reference=" << picture.flags.is_reference << " field=" << picture.flags.field_pic_flag
                    << " poc=" << picture.PicOrderCnt[0] << ',' << picture.PicOrderCnt[1];
            }
            if (h264->sliceCount && h264->pSliceOffsets && h264->sliceCount <= 4096)
                out << " slice-offsets=" << h264->pSliceOffsets[0] << ',' << h264->pSliceOffsets[h264->sliceCount - 1];
        }
    });
    DriverDecode(command, info);
    End(id, "vkCmdDecodeVideoKHR");
}
VKAPI_ATTR void VKAPI_CALL EndCoding(VkCommandBuffer command, const VkVideoEndCodingInfoKHR* info) {
    const auto id = Begin("vkCmdEndVideoCodingKHR", [&](auto& out) { out << " command=" << command; });
    functions.vkCmdEndVideoCodingKHR(command, info);
    End(id, "vkCmdEndVideoCodingKHR");
}
VKAPI_ATTR VkResult VKAPI_CALL CreateView(VkDevice device, const VkImageViewCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkImageView* view) {
    const auto id = Begin("vkCreateImageView", [&](auto& out) {
        if (info) out << " image=" << info->image << " format=" << info->format << " type=" << info->viewType
            << " layer=" << info->subresourceRange.baseArrayLayer << " layers=" << info->subresourceRange.layerCount;
    });
    const auto result = functions.vkCreateImageView(device, info, allocator, view);
    End(id, "vkCreateImageView", result, [&](auto& out) {
        if (result == VK_SUCCESS && view) out << " view=" << *view;
    });
    return result;
}
VKAPI_ATTR void VKAPI_CALL DestroyView(VkDevice device, VkImageView view, const VkAllocationCallbacks* allocator) {
    const auto id = Begin("vkDestroyImageView", [&](auto& out) { out << " view=" << view; });
    functions.vkDestroyImageView(device, view, allocator);
    End(id, "vkDestroyImageView");
}
VKAPI_ATTR VkResult VKAPI_CALL Submit(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence) {
    const auto id = Begin("vkQueueSubmit2", [&](auto& out) {
        out << " queue=" << queue << " submissions=" << count << " fence=" << fence;
        if (submits) for (uint32_t i = 0; i < count && i < 32; ++i) {
            out << " commands=[";
            if (submits[i].pCommandBufferInfos)
                for (uint32_t j = 0; j < submits[i].commandBufferInfoCount && j < 32; ++j)
                    out << submits[i].pCommandBufferInfos[j].commandBuffer << ',';
            out << ']';
        }
    });
    const auto result = functions.vkQueueSubmit2(queue, count, submits, fence);
    End(id, "vkQueueSubmit2", result);
    return result;
}

PFN_vkVoidFunction Wrap(const char* name, PFN_vkVoidFunction original) {
    if (!original) return nullptr; // Never advertise an unsupported entry point.
#define MAP(api, wrapper) if (std::strcmp(name, #api) == 0 && functions.api) return reinterpret_cast<PFN_vkVoidFunction>(wrapper)
    // Decoding always goes through the permanent copy; the rest is tracing only.
    MAP(vkCmdDecodeVideoKHR, Decode);
    if (!VulkanDecodeTraceEnabled()) return original;
    MAP(vkCreateVideoSessionKHR, CreateSession);
    MAP(vkDestroyVideoSessionKHR, DestroySession);
    MAP(vkCreateVideoSessionParametersKHR, CreateParameters);
    MAP(vkUpdateVideoSessionParametersKHR, UpdateParameters);
    MAP(vkDestroyVideoSessionParametersKHR, DestroyParameters);
    MAP(vkCmdBeginVideoCodingKHR, BeginCoding);
    MAP(vkCmdControlVideoCodingKHR, ControlCoding);
    MAP(vkCmdEndVideoCodingKHR, EndCoding);
    MAP(vkCreateImageView, CreateView);
    MAP(vkDestroyImageView, DestroyView);
    MAP(vkQueueSubmit2, Submit);
    if (std::strcmp(name, "vkQueueSubmit2KHR") == 0 && functions.vkQueueSubmit2)
        return reinterpret_cast<PFN_vkVoidFunction>(Submit);
#undef MAP
    return original;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DeviceProc(VkDevice device, const char* name) {
    auto original = functions.deviceProc(device, name);
    return device == functions.device ? Wrap(name, original) : original;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL InstanceProc(VkInstance instance, const char* name) {
    auto original = functions.instanceProc(instance, name);
    if (instance != functions.instance || !original) return original;
    if (std::strcmp(name, "vkGetDeviceProcAddr") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(DeviceProc);
    // Instance lookups have no device identity. Intercept device functions only
    // through DeviceProc, which can leave unrelated devices entirely alone.
    return original;
}
}

bool VulkanDecodeTraceEnabled() {
    static const bool enabled = GpuDebugSetting("OPENSHOT_GPU_TRACE_DECODE") == "1";
    return enabled;
}
void InstallVulkanDecodeHooks(AVVulkanDeviceContext* context) {
    if (!context || !context->get_proc_addr) return;
    const std::lock_guard<std::mutex> lock(installMutex);
    if (context->get_proc_addr == InstanceProc) return;
    // Never replace a published dispatch table while a worker uses it.
    if (functions.instanceProc) return;
    const auto deviceProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(context->get_proc_addr(context->inst, "vkGetDeviceProcAddr"));
    if (!deviceProc) return;
    functions.instance = context->inst;
    functions.device = context->act_dev;
    functions.instanceProc = context->get_proc_addr;
    functions.deviceProc = deviceProc;
#define LOAD(name) functions.name = reinterpret_cast<PFN_##name>(deviceProc(context->act_dev, #name));
    TRACE_FUNCTIONS(LOAD)
    if (!functions.vkQueueSubmit2)
        functions.vkQueueSubmit2 = reinterpret_cast<PFN_vkQueueSubmit2>(deviceProc(context->act_dev, "vkQueueSubmit2KHR"));
#undef LOAD
#undef TRACE_FUNCTIONS
    context->get_proc_addr = InstanceProc;
    if (functions.vkCmdDecodeVideoKHR)
        Logger::Instance()->Log("Vulkan decode uses permanent picture structures", Logger::LevelInfo);
    if (VulkanDecodeTraceEnabled())
        Logger::Instance()->Log("Vulkan decode trace enabled: unsampled driver-call diagnostics; normal GPU synchronization unchanged",
                            Logger::LevelInfo);
}
void TraceVulkanDecoderCall(const char* stage, const void* reader,
    const AVCodecContext* codec, const AVPacket* packet, int result, int64_t requested_frame) {
    if (!VulkanDecodeTraceEnabled()) return;
    try {
        std::ostringstream out;
        out << "Vulkan decoder " << stage << " reader=" << reader << " codec=" << codec
            << " OS-thread=0x" << std::hex << NativeThreadId() << std::dec
            << " result=" << result;
        if (codec) out << " codec-id=" << codec->codec_id << " profile=" << codec->profile << " level=" << codec->level
            << " size=" << codec->width << 'x' << codec->height << " threads=" << codec->thread_count
            << " threading=" << codec->active_thread_type;
        if (packet) out << " pts=" << packet->pts << " dts=" << packet->dts << " bytes=" << packet->size;
        if (requested_frame >= 0) out << " requested-frame=" << requested_frame;
        Logger::Instance()->Log(out.str(), Logger::LevelInfo);
    } catch (...) {}
}
}
