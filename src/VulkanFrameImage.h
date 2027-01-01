// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef OPENSHOT_VULKAN_FRAME_IMAGE_H
#define OPENSHOT_VULKAN_FRAME_IMAGE_H
#include "FrameImage.h"
#include <cstdint>
#include <memory>
struct AVFrame;
namespace openshot {
namespace color { struct SourceColor; }
/// False when OPENSHOT_RENDER_BACKEND=cpu selects the CPU pipeline at runtime.
bool VulkanRenderingEnabled();
/// Process-wide count of GPU images materialized as CPU pixels (diagnostics).
uint64_t VulkanFrameReadbackCount();
/// Process-wide count of CPU images that could not be uploaded to the GPU.
uint64_t VulkanUploadFailureCount();
/// The graphics card memory this process uses and is allowed, in MiB. Zero
/// before any GPU work, or when the driver does not report it.
uint64_t VulkanMemoryUsedMiB();
uint64_t VulkanMemoryBudgetMiB();
#ifndef SWIG
void RecordVulkanUploadFailure();
#endif
/// A retained FFmpeg Vulkan image. CPU pixels are created only by Materialize().
class VulkanFrameImage final : public FrameImage {
public:
    explicit VulkanFrameImage(const AVFrame* frame, bool premultiplied = false);
    ~VulkanFrameImage() override;
    VulkanFrameImage(const VulkanFrameImage&) = delete;
    VulkanFrameImage& operator=(const VulkanFrameImage&) = delete;
    int GetWidth() const override;
    int GetHeight() const override;
    int64_t GetBytes() const override;
    QImage Materialize() const override;
    /// Borrowed immutable frame; retain a reference before asynchronous use.
    const AVFrame* GetFrame() const;
    bool IsPremultiplied() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
/// Upload CPU pixels once per QImage cache key. Bounded cache; returned surfaces
/// retain their own GPU storage. Mutable QImage access invalidates its cache key.
std::shared_ptr<const FrameImage> UploadVulkanImage(const QImage& image);
void ReleaseVulkanUploads();
/// Allocate device storage without transferring any image pixels.
std::shared_ptr<const FrameImage> AllocateVulkanImage(int width,int height);
/// Reuses the scaling pipeline across frames. Outputs own independent storage.
class VulkanFrameProcessor {
public:
    VulkanFrameProcessor();
    ~VulkanFrameProcessor();
    VulkanFrameProcessor(const VulkanFrameProcessor&) = delete;
    VulkanFrameProcessor& operator=(const VulkanFrameProcessor&) = delete;
    /// Scale and convert a decoded frame to RGBA. color describes the frame
    /// (see color::DescribeFrame); HDR and BT.2020 sources become SDR BT.709.
    std::shared_ptr<const FrameImage> Process(const AVFrame* frame, int width, int height,
        const color::SourceColor& color, bool high_quality = false);
    void Reset();
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
}
#endif
