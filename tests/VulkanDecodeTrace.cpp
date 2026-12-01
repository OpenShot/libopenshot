// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "openshot_catch.h"
#include "VulkanDecodeTrace.h"
#include <QByteArray>
#include <QtGlobal>
#include <algorithm>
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
const VkVideoBeginCodingInfoKHR* receivedBegin = nullptr;
const VkSubmitInfo2* receivedSubmit = nullptr;
int decodeCalls = 0, beginCalls = 0, endCalls = 0, destroyCalls = 0;
VkResult createResult = VK_SUCCESS;
VKAPI_ATTR void VKAPI_CALL Sentinel() {}
VKAPI_ATTR void VKAPI_CALL Decode(VkCommandBuffer buffer, const VkVideoDecodeInfoKHR* info) {
    CHECK(buffer == command);
    receivedDecode = info;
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
// A stand-in driver that hands out a new view handle for every real creation.
uintptr_t nextView = 0x1000;
int viewCreates = 0, conversionDestroys = 0;
std::vector<VkImageView> viewDestroys;
VKAPI_ATTR VkResult VKAPI_CALL CreateView(VkDevice value, const VkImageViewCreateInfo*,
    const VkAllocationCallbacks*, VkImageView* view) {
    CHECK(value == device);
    *view = Handle<VkImageView>(nextView++);
    ++viewCreates;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyView(VkDevice value, VkImageView view, const VkAllocationCallbacks*) {
    CHECK(value == device);
    viewDestroys.push_back(view);
}
VKAPI_ATTR void VKAPI_CALL DestroyConversion(VkDevice value, VkSamplerYcbcrConversion, const VkAllocationCallbacks*) {
    CHECK(value == device);
    ++conversionDestroys;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DeviceProc(VkDevice, const char* name) {
    if (!std::strcmp(name, "vkCreateImageView")) return reinterpret_cast<PFN_vkVoidFunction>(CreateView);
    if (!std::strcmp(name, "vkDestroyImageView")) return reinterpret_cast<PFN_vkVoidFunction>(DestroyView);
    if (!std::strcmp(name, "vkDestroySamplerYcbcrConversion")) return reinterpret_cast<PFN_vkVoidFunction>(DestroyConversion);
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

TEST_CASE("Vulkan decode hooks preserve driver calls and share one image view per image", "[vulkan][diagnostics]") {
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
    CHECK(receivedDecode == &decode);
    CHECK(decodeCalls == 25);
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

    // Decoder image views: one per pooled image, kept until the decoder closes.
    const auto createView = reinterpret_cast<PFN_vkCreateImageView>(resolve(device, "vkCreateImageView"));
    const auto destroyView = reinterpret_cast<PFN_vkDestroyImageView>(resolve(device, "vkDestroyImageView"));
    const auto destroyConversion = reinterpret_cast<PFN_vkDestroySamplerYcbcrConversion>(
        resolve(device, "vkDestroySamplerYcbcrConversion"));
    REQUIRE(createView != CreateView);
    REQUIRE(destroyView != DestroyView);
    REQUIRE(destroyConversion != DestroyConversion);
    const auto destroyed = [](VkImageView view) {
        return std::count(viewDestroys.begin(), viewDestroys.end(), view);
    };
    const auto conversionA = Handle<VkSamplerYcbcrConversion>(0x700);
    const auto conversionB = Handle<VkSamplerYcbcrConversion>(0x701);
    VkSamplerYcbcrConversionInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
    sampler.conversion = conversionA;
    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.pNext = &sampler;
    viewInfo.image = Handle<VkImage>(0x800);
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    // The first picture's view survives FFmpeg destroying it, and the next
    // picture decoded into the same image gets the same view back.
    VkImageView first = VK_NULL_HANDLE, again = VK_NULL_HANDLE, other = VK_NULL_HANDLE;
    REQUIRE(createView(device, &viewInfo, nullptr, &first) == VK_SUCCESS);
    destroyView(device, first, nullptr);
    CHECK(viewDestroys.empty());
    for (int i = 0; i < 100; ++i) {
        REQUIRE(createView(device, &viewInfo, nullptr, &again) == VK_SUCCESS);
        CHECK(again == first);
        destroyView(device, again, nullptr);
    }
    CHECK(viewCreates == 1);
    CHECK(viewDestroys.empty());

    // A different image, or a different decoder's conversion, never shares.
    viewInfo.image = Handle<VkImage>(0x801);
    REQUIRE(createView(device, &viewInfo, nullptr, &other) == VK_SUCCESS);
    CHECK(other != first);
    VkImageView otherDecoder = VK_NULL_HANDLE;
    sampler.conversion = conversionB;
    REQUIRE(createView(device, &viewInfo, nullptr, &otherDecoder) == VK_SUCCESS);
    CHECK(otherDecoder != other);
    CHECK(viewCreates == 3);

    // Views FFmpeg did not create through its video code are left alone.
    VkImageView plain = VK_NULL_HANDLE;
    VkImageViewCreateInfo plainInfo = viewInfo;
    plainInfo.pNext = nullptr;
    REQUIRE(createView(device, &plainInfo, nullptr, &plain) == VK_SUCCESS);
    destroyView(device, plain, nullptr);
    CHECK(destroyed(plain) == 1);

    // Closing decoder A releases its idle view at once. The view of a picture
    // FFmpeg still holds (other) is released when FFmpeg lets go of it.
    destroyConversion(device, conversionA, nullptr);
    CHECK(conversionDestroys == 1);
    CHECK(destroyed(first) == 1);
    CHECK(destroyed(other) == 0);
    CHECK(destroyed(otherDecoder) == 0);
    destroyView(device, other, nullptr);
    CHECK(destroyed(other) == 1);

    // A new decoder reusing the same image and conversion handles starts fresh.
    sampler.conversion = conversionA;
    viewInfo.image = Handle<VkImage>(0x800);
    VkImageView reopened = VK_NULL_HANDLE;
    REQUIRE(createView(device, &viewInfo, nullptr, &reopened) == VK_SUCCESS);
    CHECK(reopened != first);
    destroyView(device, reopened, nullptr);
    destroyConversion(device, conversionA, nullptr);
    CHECK(destroyed(reopened) == 1);

    // Decoder B: nothing is destroyed twice and nothing is left behind.
    destroyView(device, otherDecoder, nullptr);
    CHECK(destroyed(otherDecoder) == 0);
    destroyConversion(device, conversionB, nullptr);
    CHECK(destroyed(otherDecoder) == 1);
    CHECK(conversionDestroys == 3);
    CHECK(viewDestroys.size() == 5);
}
