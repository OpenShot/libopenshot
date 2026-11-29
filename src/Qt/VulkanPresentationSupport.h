// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include <vulkan/vulkan.h>
#include <stdexcept>

namespace openshot {
namespace presentation {
// Extension availability alone does not establish support for a particular
// exported resource/handle combination. Return any dedicated-only constraint.
inline bool CheckExports(const VkExternalBufferProperties& buffer,
                         const VkExternalSemaphoreProperties& semaphore,
                         VkExternalMemoryHandleTypeFlagBits memoryHandle,
                         VkExternalSemaphoreHandleTypeFlagBits semaphoreHandle) {
    const auto& memory = buffer.externalMemoryProperties;
    if (!(memory.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) ||
        !(memory.compatibleHandleTypes & memoryHandle))
        throw std::runtime_error("Vulkan presentation buffer does not support the requested memory export handle");
    if (!(semaphore.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) ||
        !(semaphore.compatibleHandleTypes & semaphoreHandle))
        throw std::runtime_error("Vulkan presentation semaphore does not support the requested export handle");
    return memory.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT;
}
}
}
