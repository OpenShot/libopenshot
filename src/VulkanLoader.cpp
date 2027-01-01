// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "VulkanLoader.h"
#include "Logger.h"
#include <string>
#include <cstdlib>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define OPENSHOT_VULKAN_DEFINE(name) PFN_##name name = nullptr;
OPENSHOT_VULKAN_FUNCTIONS(OPENSHOT_VULKAN_DEFINE)
#undef OPENSHOT_VULKAN_DEFINE

namespace openshot {
bool VulkanProcessExiting() {
#if defined(_WIN32)
    using Query = BOOLEAN (WINAPI*)();
    const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    const auto query = ntdll ? reinterpret_cast<Query>(reinterpret_cast<void*>(
        GetProcAddress(ntdll, "RtlDllShutdownInProgress"))) : nullptr;
    return query && query();
#else
    return false;
#endif
}
}

namespace openshot {
namespace {
bool Load() {
    // Never unloaded: drivers keep threads and state for the process lifetime.
#if defined(_WIN32)
    HMODULE library = LoadLibraryExA("vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    const auto symbol = [library](const char* name) { return reinterpret_cast<void*>(GetProcAddress(library, name)); };
#elif defined(__APPLE__)
    // Pixel sampling and mip-level selection are discontinuous: relaxed
    // reciprocal/trig approximations can select an entirely different pixel
    // or mip level near poles and boundaries. Set this before the first Vulkan
    // instance, including temporary device enumeration. Respect user overrides.
    setenv("MVK_CONFIG_FAST_MATH_ENABLED", "0", 0);
    // MoltenVK ships inside the app and is linked directly
    void* library = RTLD_DEFAULT;
    const auto symbol = [](const char* name) { return dlsym(RTLD_DEFAULT, name); };
#else
    void* library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    const auto symbol = [library](const char* name) { return dlsym(library, name); };
#endif
    if (!library) {
        Logger::Instance()->Log("Vulkan library not found; rendering on the CPU", Logger::LevelWarning);
        return false;
    }
    bool complete = true;
#define OPENSHOT_VULKAN_LOAD(name) \
    name = reinterpret_cast<PFN_##name>(symbol(#name)); \
    if (!name) { \
        Logger::Instance()->Log("Vulkan library lacks " #name "; rendering on the CPU", Logger::LevelWarning); \
        complete = false; \
    }
    OPENSHOT_VULKAN_FUNCTIONS(OPENSHOT_VULKAN_LOAD)
#undef OPENSHOT_VULKAN_LOAD
    return complete;
}
}  // namespace

bool LoadVulkan() {
    static const bool loaded = Load();
    return loaded;
}
}  // namespace openshot
