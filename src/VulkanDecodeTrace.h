// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include <cstdint>

struct AVVulkanDeviceContext;
struct AVCodecContext;
struct AVPacket;

namespace openshot {
// Opt-in tracing of the actual Vulkan Video calls issued by FFmpeg. This is
// separate from sampled preview diagnostics so a crashing call is not omitted.
bool VulkanDecodeTraceEnabled();
// Hook the Vulkan calls FFmpeg makes on the shared device. Always passes
// vkCmdDecodeVideoKHR a permanent copy of its structures (Intel's Windows
// driver keeps pointers into them; harmless elsewhere), and also installs the
// tracing above when it is enabled.
void InstallVulkanDecodeHooks(AVVulkanDeviceContext* context);
void TraceVulkanDecoderCall(const char* stage, const void* reader,
    const AVCodecContext* codec, const AVPacket* packet, int result = 0, int64_t requested_frame = -1);
}
