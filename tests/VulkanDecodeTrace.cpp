// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "openshot_catch.h"
#include "VulkanDecodeTrace.h"
#include <QByteArray>
#include <QtGlobal>
#include <cstring>
#include <vector>
extern "C" {
#include <libavutil/hwcontext_vulkan.h>
}

namespace {
template<class T> T Handle(uintptr_t value) { return (T)value; }
VkDevice device = Handle<VkDevice>(0x100);
VkCommandBuffer command = Handle<VkCommandBuffer>(0x200);
const VkVideoDecodeInfoKHR* receivedDecode = nullptr;
// What a driver that keeps pointers into the decode structures would hold on to.
const VkImageView* keptOutput = nullptr;
const VkImageView* keptReference = nullptr;
const VkBuffer* keptBitstream = nullptr;
const VkVideoBeginCodingInfoKHR* receivedBegin = nullptr;
const VkSubmitInfo2* receivedSubmit = nullptr;
int decodeCalls = 0, beginCalls = 0, endCalls = 0, destroyCalls = 0;
VkResult createResult = VK_SUCCESS;
VKAPI_ATTR void VKAPI_CALL Sentinel() {}
VKAPI_ATTR void VKAPI_CALL Decode(VkCommandBuffer buffer, const VkVideoDecodeInfoKHR* info) {
    CHECK(buffer == command);
    receivedDecode = info;
    if (!decodeCalls) {
        keptOutput = &info->dstPictureResource.imageViewBinding;
        keptBitstream = &info->srcBuffer;
        if (info->referenceSlotCount)
            keptReference = &info->pReferenceSlots[0].pPictureResource->imageViewBinding;
    }
    ++decodeCalls;
}
VKAPI_ATTR void VKAPI_CALL Begin(VkCommandBuffer buffer, const VkVideoBeginCodingInfoKHR* info) {
    CHECK(buffer == command);
    receivedBegin = info;
    ++beginCalls;
}
VKAPI_ATTR void VKAPI_CALL End(VkCommandBuffer buffer, const VkVideoEndCodingInfoKHR*) {
    CHECK(buffer == command);
    ++endCalls;
}
VKAPI_ATTR void VKAPI_CALL Destroy(VkDevice value, VkVideoSessionParametersKHR parameters, const VkAllocationCallbacks*) {
    CHECK(value == device);
    CHECK(parameters == Handle<VkVideoSessionParametersKHR>(0x400));
    ++destroyCalls;
}
VKAPI_ATTR VkResult VKAPI_CALL Create(VkDevice value, const VkVideoSessionParametersCreateInfoKHR*,
    const VkAllocationCallbacks*, VkVideoSessionParametersKHR* parameters) {
    CHECK(value == device);
    if (createResult == VK_SUCCESS) *parameters = Handle<VkVideoSessionParametersKHR>(0x400);
    return createResult;
}
VKAPI_ATTR VkResult VKAPI_CALL Submit(VkQueue, uint32_t count, const VkSubmitInfo2* info, VkFence) {
    CHECK(count == 1);
    receivedSubmit = info;
    return VK_ERROR_DEVICE_LOST;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DeviceProc(VkDevice, const char* name) {
    if (!std::strcmp(name, "vkCmdDecodeVideoKHR")) return reinterpret_cast<PFN_vkVoidFunction>(Decode);
    if (!std::strcmp(name, "vkCmdBeginVideoCodingKHR")) return reinterpret_cast<PFN_vkVoidFunction>(Begin);
    if (!std::strcmp(name, "vkCmdEndVideoCodingKHR")) return reinterpret_cast<PFN_vkVoidFunction>(End);
    if (!std::strcmp(name, "vkCreateVideoSessionParametersKHR")) return reinterpret_cast<PFN_vkVoidFunction>(Create);
    if (!std::strcmp(name, "vkDestroyVideoSessionParametersKHR")) return reinterpret_cast<PFN_vkVoidFunction>(Destroy);
    if (!std::strcmp(name, "vkQueueSubmit2") || !std::strcmp(name, "vkQueueSubmit2KHR")) return reinterpret_cast<PFN_vkVoidFunction>(Submit);
    if (!std::strcmp(name, "vkUnrelated")) return Sentinel;
    return nullptr;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL InstanceProc(VkInstance, const char* name) {
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(DeviceProc);
    return DeviceProc(device, name);
}
}

TEST_CASE("Vulkan decode hooks give the driver permanent structures and preserve its calls", "[vulkan][diagnostics]") {
    // No driver is needed: exercise the same function-pointer ABI FFmpeg uses.
    const bool wasSet = qEnvironmentVariableIsSet("OPENSHOT_GPU_TRACE_DECODE");
    const auto previous = qgetenv("OPENSHOT_GPU_TRACE_DECODE");
    struct Restore {
        bool wasSet; QByteArray value;
        ~Restore() {
            if (wasSet) qputenv("OPENSHOT_GPU_TRACE_DECODE", value);
            else qunsetenv("OPENSHOT_GPU_TRACE_DECODE");
        }
    } restore{wasSet, previous};
    qputenv("OPENSHOT_GPU_TRACE_DECODE", "1");
    AVVulkanDeviceContext context{};
    context.inst = Handle<VkInstance>(0x300);
    context.act_dev = device;
    context.get_proc_addr = InstanceProc;
    openshot::InstallVulkanDecodeHooks(&context);
    REQUIRE(context.get_proc_addr != InstanceProc);
    const auto installed = context.get_proc_addr;
    openshot::InstallVulkanDecodeHooks(&context);
    CHECK(context.get_proc_addr == installed);
    const auto resolve = reinterpret_cast<PFN_vkGetDeviceProcAddr>(context.get_proc_addr(context.inst, "vkGetDeviceProcAddr"));
    REQUIRE(resolve);
    CHECK(resolve(device, "vkDestroyVideoSessionKHR") == nullptr);
    CHECK(resolve(device, "vkUnrelated") == Sentinel);
    CHECK(resolve(Handle<VkDevice>(0x101), "vkCmdDecodeVideoKHR") == reinterpret_cast<PFN_vkVoidFunction>(Decode));
    CHECK(context.get_proc_addr(Handle<VkInstance>(0x301), "vkGetDeviceProcAddr") == reinterpret_cast<PFN_vkVoidFunction>(DeviceProc));
    CHECK(context.get_proc_addr(context.inst, "vkCmdDecodeVideoKHR") == reinterpret_cast<PFN_vkVoidFunction>(Decode));

    VkVideoPictureResourceInfoKHR picture{VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
    picture.imageViewBinding = Handle<VkImageView>(0x500);
    picture.codedExtent = {1280, 720};
    VkVideoReferenceSlotInfoKHR slot{VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR};
    slot.slotIndex = 1;
    slot.pPictureResource = &picture;
    StdVideoDecodeH264ReferenceInfo stdReference{};
    stdReference.FrameNum = 8;
    stdReference.PicOrderCnt[0] = 16;
    stdReference.PicOrderCnt[1] = 18;
    VkVideoDecodeH264DpbSlotInfoKHR dpb{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR};
    dpb.pStdReferenceInfo = &stdReference;
    slot.pNext = &dpb;
    StdVideoDecodeH264PictureInfo stdPicture{};
    stdPicture.frame_num = 9;
    stdPicture.seq_parameter_set_id = 2;
    stdPicture.pic_parameter_set_id = 3;
    const uint32_t offset = 0;
    VkVideoDecodeH264PictureInfoKHR h264{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR};
    h264.pStdPictureInfo = &stdPicture;
    h264.sliceCount = 1;
    h264.pSliceOffsets = &offset;
    VkVideoDecodeInfoKHR decode{VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR};
    decode.pNext = &h264;
    decode.srcBufferRange = 4096;
    decode.dstPictureResource = picture;
    decode.pSetupReferenceSlot = &slot;
    decode.referenceSlotCount = 1;
    decode.pReferenceSlots = &slot;
    VkVideoBeginCodingInfoKHR begin{VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR};
    begin.videoSessionParameters = Handle<VkVideoSessionParametersKHR>(0x400);
    begin.referenceSlotCount = 1;
    begin.pReferenceSlots = &slot;
    reinterpret_cast<PFN_vkCmdBeginVideoCodingKHR>(resolve(device, "vkCmdBeginVideoCodingKHR"))(command, &begin);
    auto tracedDecode = reinterpret_cast<PFN_vkCmdDecodeVideoKHR>(resolve(device, "vkCmdDecodeVideoKHR"));
    REQUIRE(tracedDecode != Decode);
    // Pass the sampling boundary that hid the end of Raffi's last trace.
    for (int i = 0; i < 25; ++i) tracedDecode(command, &decode);
    VkVideoEndCodingInfoKHR end{VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR};
    reinterpret_cast<PFN_vkCmdEndVideoCodingKHR>(resolve(device, "vkCmdEndVideoCodingKHR"))(command, &end);
    CHECK(receivedBegin == &begin);
    // The driver sees the caller's values through a permanent copy.
    REQUIRE(receivedDecode);
    const auto* permanent = receivedDecode;
    CHECK(permanent != &decode);
    CHECK(permanent->pNext == &h264);
    CHECK(permanent->srcBufferRange == 4096);
    CHECK(permanent->dstPictureResource.imageViewBinding == picture.imageViewBinding);
    REQUIRE(permanent->referenceSlotCount == 1);
    CHECK(permanent->pReferenceSlots != &slot);
    CHECK(permanent->pReferenceSlots[0].slotIndex == 1);
    CHECK(permanent->pReferenceSlots[0].pNext == &dpb);
    CHECK(permanent->pReferenceSlots[0].pPictureResource != &picture);
    CHECK(permanent->pReferenceSlots[0].pPictureResource->imageViewBinding == picture.imageViewBinding);
    CHECK(permanent->pSetupReferenceSlot != &slot);
    CHECK(permanent->pSetupReferenceSlot->pPictureResource->imageViewBinding == picture.imageViewBinding);
    CHECK(decodeCalls == 25);

    // A later keyframe: new structures, new handles, no references. Every
    // address the driver kept from the first decode now holds a current handle.
    VkVideoPictureResourceInfoKHR keyPicture{VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
    keyPicture.imageViewBinding = Handle<VkImageView>(0x501);
    VkVideoReferenceSlotInfoKHR keySlot{VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR};
    keySlot.pPictureResource = &keyPicture;
    VkVideoDecodeInfoKHR keyframe{VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR};
    keyframe.srcBuffer = Handle<VkBuffer>(0x900);
    keyframe.dstPictureResource = keyPicture;
    keyframe.pSetupReferenceSlot = &keySlot;
    tracedDecode(command, &keyframe);
    CHECK(receivedDecode == permanent);
    CHECK(permanent->referenceSlotCount == 0);
    CHECK(permanent->pReferenceSlots == nullptr);
    REQUIRE(keptOutput);
    REQUIRE(keptReference);
    REQUIRE(keptBitstream);
    CHECK(*keptOutput == keyPicture.imageViewBinding);
    CHECK(*keptReference == keyPicture.imageViewBinding);
    CHECK(*keptBitstream == keyframe.srcBuffer);

#ifdef VK_KHR_video_decode_av1
    // AV1 without film grain: the driver gets empty parameters, never null.
    StdVideoDecodeAV1PictureInfo av1Picture{};
    av1Picture.OrderHint = 7;
    VkVideoDecodeAV1PictureInfoKHR av1{VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR};
    av1.pStdPictureInfo = &av1Picture;
    av1.tileCount = 3;
    keyframe.pNext = &av1;
    tracedDecode(command, &keyframe);
    const auto* sentAv1 = static_cast<const VkVideoDecodeAV1PictureInfoKHR*>(receivedDecode->pNext);
    REQUIRE(sentAv1);
    CHECK(sentAv1->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR);
    CHECK(sentAv1->tileCount == 3);
    REQUIRE(sentAv1->pStdPictureInfo);
    CHECK(sentAv1->pStdPictureInfo->OrderHint == 7);
    REQUIRE(sentAv1->pStdPictureInfo->pFilmGrain);
    CHECK(sentAv1->pStdPictureInfo->pFilmGrain->flags.update_grain == 0);
    CHECK(av1Picture.pFilmGrain == nullptr);

    // AV1 with film grain is passed through untouched.
    StdVideoAV1FilmGrain grain{};
    av1Picture.pFilmGrain = &grain;
    tracedDecode(command, &keyframe);
    CHECK(receivedDecode->pNext == &av1);
    CHECK(decodeCalls == 28);
#else
    tracedDecode(command, &keyframe);
    tracedDecode(command, &keyframe);
#endif

    // More references than the copy holds: the caller's structures are used.
    std::vector<VkVideoReferenceSlotInfoKHR> many(65, slot);
    decode.referenceSlotCount = 65;
    decode.pReferenceSlots = many.data();
    tracedDecode(command, &decode);
    CHECK(receivedDecode == &decode);
    decode.referenceSlotCount = 1;
    decode.pReferenceSlots = &slot;
    CHECK(decodeCalls == 29);
    CHECK(beginCalls == 1);
    CHECK(endCalls == 1);
    CHECK(decode.pReferenceSlots == &slot);
    CHECK(slot.slotIndex == 1);

    VkVideoSessionParametersCreateInfoKHR create{VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR};
    StdVideoH264SequenceParameterSet sps{};
    sps.seq_parameter_set_id = 2;
    StdVideoH264PictureParameterSet pps{};
    pps.pic_parameter_set_id = 3;
    pps.seq_parameter_set_id = 2;
    VkVideoDecodeH264SessionParametersAddInfoKHR add{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR};
    add.stdSPSCount = add.stdPPSCount = 1;
    add.pStdSPSs = &sps;
    add.pStdPPSs = &pps;
    VkVideoDecodeH264SessionParametersCreateInfoKHR h264Parameters{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR};
    h264Parameters.pParametersAddInfo = &add;
    create.pNext = &h264Parameters;
    VkVideoSessionParametersKHR parameters = VK_NULL_HANDLE;
    auto tracedCreate = reinterpret_cast<PFN_vkCreateVideoSessionParametersKHR>(resolve(device, "vkCreateVideoSessionParametersKHR"));
    CHECK(tracedCreate(device, &create, nullptr, &parameters) == VK_SUCCESS);
    CHECK(parameters == Handle<VkVideoSessionParametersKHR>(0x400));
    createResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    CHECK(tracedCreate(device, &create, nullptr, nullptr) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    reinterpret_cast<PFN_vkDestroyVideoSessionParametersKHR>(resolve(device, "vkDestroyVideoSessionParametersKHR"))(device, parameters, nullptr);
    CHECK(destroyCalls == 1);
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    CHECK(reinterpret_cast<PFN_vkQueueSubmit2>(resolve(device, "vkQueueSubmit2"))(Handle<VkQueue>(0x600), 1, &submit, VK_NULL_HANDLE) == VK_ERROR_DEVICE_LOST);
    CHECK(reinterpret_cast<PFN_vkQueueSubmit2KHR>(resolve(device, "vkQueueSubmit2KHR"))(Handle<VkQueue>(0x600), 1, &submit, VK_NULL_HANDLE) == VK_ERROR_DEVICE_LOST);
    CHECK(receivedSubmit == &submit);
}
