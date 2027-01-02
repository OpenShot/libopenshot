// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
// Platform declarations must be enabled before any header includes vulkan.h.
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include "VulkanOpenGLPresenter.h"
#include "VulkanPresentationSupport.h"
#include "VideoRenderer.h"
#include "../VulkanFrameImage.h"
#include "../VulkanCompositor.h"
#include "../VulkanMemory.h"
#include "../GpuDevices.h"
#include "../GpuDebug.h"
#include "../Logger.h"
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QPointer>
#include <QWidget>
#include <QOpenGLWidget>
#include <QVariant>
#include <QDebug>
#include <QByteArray>
#include <QThread>
#include <QEvent>
#include "ExternalOpenGL.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#include <stdexcept>
#include <cstring>
#include <chrono>
#include <algorithm>
#include <vector>
#include <cstdio>
extern "C" {
#include <libavutil/hwcontext_vulkan.h>
}
#include "../VulkanLoader.h"
#include "../VulkanQueue.h"

namespace openshot {
namespace {
// Keep Qt's formatting for events, sizes and contexts without writing to stderr.
template<typename... Args>
void logPresentation(const Args&... fields) {
    QString message;
    (QDebug(&message) << ... << fields);
    Logger::Instance()->Log(message.toStdString(), Logger::LevelInfo);
}

void discardGlErrors(QOpenGLFunctions* gl) {
    // Some lost contexts keep reporting an error; never spin forever draining
    // their flags. A healthy GL context has only a small finite set of errors.
    for (int i = 0; i < 16 && gl->glGetError() != GL_NO_ERROR; ++i) {}
}
void check(VkResult result, const char* operation) {
    if (result == VK_SUCCESS) return;
    ReportVulkanResult(result);
    throw std::runtime_error(std::string(operation) + ": " + VulkanResultName(result));
}
// A fence that depends on the other API's semaphore may never signal if a
// driver drops that signal. The GUI thread must not wait for it forever.
struct HandoffTimeout : std::runtime_error { using std::runtime_error::runtime_error; };
uint64_t handoffTimeoutNs() {
    bool set = false;
    const int milliseconds = qEnvironmentVariableIntValue("OPENSHOT_PRESENTATION_TIMEOUT_MS", &set);
    return uint64_t(set && milliseconds > 0 ? milliseconds : 5000) * 1000000ull;
}
void checkGl(QOpenGLFunctions* gl, const char* operation) {
    const GLenum error = gl->glGetError();
    if (error == GL_NO_ERROR) return;
    discardGlErrors(gl);
    throw std::runtime_error(std::string(operation) + ": OpenGL error " + std::to_string(error));
}
// Qt and other native painters share pixel-store state with us. Both texture
// allocation (nullptr) and upload must be independent of an inherited PBO or
// nonzero pixel/row skips. Restore the caller's state even on failure.
class PixelUnpackGuard {
    QOpenGLFunctions* gl;
    GLint buffer = 0, alignment = 4, rowLength = 0, skipRows = 0, skipPixels = 0;
public:
    explicit PixelUnpackGuard(QOpenGLFunctions* functions) : gl(functions) {
        gl->glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &buffer);
        gl->glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        gl->glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rowLength);
        gl->glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skipRows);
        gl->glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skipPixels);
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        gl->glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        gl->glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    }
    ~PixelUnpackGuard() {
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buffer);
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, rowLength);
        gl->glPixelStorei(GL_UNPACK_SKIP_ROWS, skipRows);
        gl->glPixelStorei(GL_UNPACK_SKIP_PIXELS, skipPixels);
    }
};
// Error handling can leave native painting early. Restore Qt's draw state on
// those exits as well as after a successful draw.
class DrawStateGuard {
    QOpenGLFunctions* gl;
    QOpenGLExtraFunctions* extra;
    GLint viewport[4] = {}, vertexArray = 0, arrayBuffer = 0, program = 0;
    GLboolean colorMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    const GLenum capabilities[4] = {GL_DEPTH_TEST, GL_SCISSOR_TEST, GL_STENCIL_TEST, GL_BLEND};
    GLboolean enabled[4] = {};
public:
    explicit DrawStateGuard(QOpenGLContext* context) : gl(context->functions()), extra(context->extraFunctions()) {
        gl->glGetIntegerv(GL_VIEWPORT, viewport);
        gl->glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vertexArray);
        gl->glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &arrayBuffer);
        gl->glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        gl->glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
        for (int i = 0; i < 4; ++i) enabled[i] = gl->glIsEnabled(capabilities[i]);
    }
    ~DrawStateGuard() {
        extra->glBindVertexArray(vertexArray);
        gl->glBindBuffer(GL_ARRAY_BUFFER, arrayBuffer);
        gl->glUseProgram(program);
        gl->glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        gl->glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
        for (int i = 0; i < 4; ++i) {
            if (enabled[i]) gl->glEnable(capabilities[i]);
            else gl->glDisable(capabilities[i]);
        }
    }
};
// Qt shares this context with its widget texture cache. Leaving our video
// texture bound can interfere with later Qt popup/overlay texture uploads.
class TextureBindingGuard {
    QOpenGLFunctions* gl;
    GLint active = GL_TEXTURE0;
    GLint texture = 0;
public:
    explicit TextureBindingGuard(QOpenGLFunctions* functions) : gl(functions) {
        gl->glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    }
    ~TextureBindingGuard() {
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glBindTexture(GL_TEXTURE_2D, texture);
        gl->glActiveTexture(active);
    }
};
template<class T> T glFunction(QOpenGLContext* context, const char* name) {
    auto function = reinterpret_cast<T>(context->getProcAddress(name));
    if (!function) throw std::runtime_error(name);
    return function;
}
#ifdef _WIN32
// GpuDebug: OPENSHOT_PRESENTATION_HANDLE=kmt shares through the older global
// (KMT) handles, which are never closed, instead of NT handles.
const bool kKmtHandles = GpuDebugSetting("OPENSHOT_PRESENTATION_HANDLE") == "kmt";
const auto kMemoryHandle = kKmtHandles ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT
                                       : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
const auto kSemaphoreHandle = kKmtHandles ? VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT
                                          : VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
const GLenum kGLHandle = kKmtHandles ? GL_HANDLE_TYPE_OPAQUE_WIN32_KMT_EXT : GL_HANDLE_TYPE_OPAQUE_WIN32_EXT;
constexpr const char* kMemoryExtension = "GL_EXT_memory_object_win32";
constexpr const char* kSemaphoreExtension = "GL_EXT_semaphore_win32";
using ImportMemory = PFNGLIMPORTMEMORYWIN32HANDLEEXTPROC;
using ImportSemaphore = PFNGLIMPORTSEMAPHOREWIN32HANDLEEXTPROC;
#else
constexpr auto kMemoryHandle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
constexpr auto kSemaphoreHandle = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
constexpr GLenum kGLHandle = GL_HANDLE_TYPE_OPAQUE_FD_EXT;
constexpr const char* kMemoryExtension = "GL_EXT_memory_object_fd";
constexpr const char* kSemaphoreExtension = "GL_EXT_semaphore_fd";
using ImportMemory = PFNGLIMPORTMEMORYFDEXTPROC;
using ImportSemaphore = PFNGLIMPORTSEMAPHOREFDEXTPROC;
#endif
constexpr VkImageSubresourceRange kColor = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
std::string pixelText(const unsigned char* pixel) {
    char text[16];
    std::snprintf(text, sizeof(text), "#%02x%02x%02x%02x", pixel[0], pixel[1], pixel[2], pixel[3]);
    return text;
}
}
// Frames reach OpenGL through a presenter-owned linear buffer, never through
// shared image memory. NVIDIA's Windows driver returns zeros when FFmpeg or
// compositor frames are read through an exported alias of their memory, and
// Maxwell GPUs raise a TEX LAYOUT exception (then a TDR) when OpenGL samples
// an imported optimal-tiling Vulkan image. Vulkan copies each frame into the
// buffer, and OpenGL unpacks it into its own texture. The buffer and its
// OpenGL import persist until the frame size, device, or context changes.
struct SharedTarget {
    AVBufferRef* device_ref = nullptr;
    VkDevice device = VK_NULL_HANDLE;
    QPointer<QOpenGLContext> context;
    int width = 0, height = 0;
    uint32_t family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    VkBuffer pixels = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    // Separate directions: reusing one binary semaphore lets Vulkan's
    // acquire consume its own release signal before GL can wait on it.
    VkSemaphore handoff[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commands[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkFence fence = VK_NULL_HANDLE;
    VkFence copy_fence = VK_NULL_HANDLE;
    bool pending = false;
    bool copy_pending = false;
    // A handoff fence timed out: its work may never retire.
    bool stalled = false;
    // GpuDebug "signal-missing": a timeline value that is never reached.
    VkSemaphore stall = VK_NULL_HANDLE;
    // PresentFrame and Clear can replace the displayed image before the copy completes.
    std::shared_ptr<const VulkanFrameImage> copy_source;
    GLuint gl_memory = 0, gl_pixels = 0, texture = 0, gl_semaphores[2] = {0, 0}, buffer = 0, vertex_array = 0;
    std::unique_ptr<QOpenGLShaderProgram> program;
    PFNGLWAITSEMAPHOREEXTPROC wait_semaphore = nullptr;
    PFNGLSIGNALSEMAPHOREEXTPROC signal_semaphore = nullptr;
    // GpuDebug: a host-visible copy of the frame's centre pixel.
    VkBuffer probe = VK_NULL_HANDLE;
    VkDeviceMemory probe_memory = VK_NULL_HANDLE;
    const unsigned char* probe_pixel = nullptr;
#ifdef _WIN32
    // Imported Win32 handles stay open while OpenGL uses them: a driver may
    // resolve the handle after the import call returns.
    std::vector<HANDLE> handles;
#endif
};
struct VulkanOpenGLPresenter::Impl : QObject, FramePresenter {
    QPointer<QWidget> widget;
    std::shared_ptr<Frame> frame;
    std::shared_ptr<const VulkanFrameImage> display_surface;
    bool fallback_delivered = false;
    uint64_t frame_generation = 0;
    uint64_t target_generation = 0;
    bool previous_frame_gpu = false;
    uint64_t native_draws = 0;
    uint64_t fallback_frames = 0;
    std::string last_failure;
    // After a failed draw the CPU shows frames until retry_after, and each
    // further failure in a row doubles the wait (up to 30 seconds).
    int failures_in_a_row = 0;
    std::chrono::steady_clock::time_point retry_after;
    std::string paused_reason;
    QPointer<QOpenGLContext> logged_context;
    bool identity_logged = false;
    uint64_t debug_frames = 0;
    std::string debug_geometry;
    SharedTarget target;
    QMetaObject::Connection context_cleanup;
    // The Vulkan/OpenGL handoff stalled once. Keep this session on the CPU preview.
    bool handoff_broken = false;
    bool unavailable(const std::string& reason) { last_failure = reason; return false; }
    explicit Impl(QWidget* value) : widget(value) {
        value->setProperty("openshot_gpu_presenter", QVariant::fromValue(static_cast<QObject*>(this)));
        if (GpuDebug()) value->installEventFilter(this);
        if (auto* preview = qobject_cast<QOpenGLWidget*>(value)) {
            QObject::connect(preview, &QOpenGLWidget::aboutToCompose, this, [this, preview]() {
                if (!target.pending || !target.context || preview->context() != target.context) return;
                // Qt normally only flushes when sharing the widget texture with
                // its window compositor. Retire our external Vulkan/GL handoff
                // before that context starts its own uploads/draws. This runs
                // after paintGL's QPainter has finished, even on paused/UI-only
                // repaints, and does not copy pixels through system memory.
                QPointer<QOpenGLContext> previous = QOpenGLContext::currentContext();
                auto* previousSurface = previous ? previous->surface() : nullptr;
                const bool switchContext = previous != target.context;
                if (switchContext) preview->makeCurrent();
                if (QOpenGLContext::currentContext() == target.context) {
                    target.context->functions()->glFinish();
                    try { waitPending(); }
                    catch (const std::exception& error) {
                        Logger::Instance()->Log(std::string("GPU presentation composition: ") + error.what(), Logger::LevelWarning);
                        if (target.stalled) releaseTarget("handoff timeout");
                    }
                }
                if (switchContext) {
                    if (previous && previousSurface) previous->makeCurrent(previousSurface);
                    else preview->doneCurrent();
                }
            }, Qt::DirectConnection);
            QObject::connect(preview, &QOpenGLWidget::aboutToResize, this, [this, preview]() {
                if (!target.context || preview->context() != target.context) return;
                // Qt is about to replace its framebuffer. Retire our external
                // semaphore/GL work before Qt destroys that render target, even
                // when AA_ShareOpenGLContexts keeps the context across redocks.
                preview->makeCurrent();
                if (QOpenGLContext::currentContext() != target.context) return;
                if (GpuDebug())
                    logPresentation("GPU presentation framebuffer resize:", preview->size(),
                                    "context=", target.context.data(), "pending=", target.pending);
                target.context->functions()->glFinish();
                try { waitPending(); }
                catch (const std::exception& error) {
                    Logger::Instance()->Log(std::string("GPU presentation resize: ") + error.what(), Logger::LevelWarning);
                    if (target.stalled) releaseTarget("handoff timeout");
                }
            }, Qt::DirectConnection);
        }
    }
    bool eventFilter(QObject* watched, QEvent* event) override {
        const auto type = event->type();
        if (watched == widget && (type == QEvent::WindowActivate || type == QEvent::WindowDeactivate ||
                                  type == QEvent::Show || type == QEvent::Hide || type == QEvent::ParentChange)) {
            auto* preview = qobject_cast<QOpenGLWidget*>(widget.data());
            logPresentation("GPU presentation widget event:", type,
                            "frame generation=", frame_generation, "target=", target_generation,
                            "context=", (preview ? preview->context() : nullptr),
                            "current=", QOpenGLContext::currentContext(),
                            "visible=", (widget && widget->isVisible()),
                            "pending=", target.pending, "copy pending=", target.copy_pending,
                            "thread=", QThread::currentThreadId());
        }
        return QObject::eventFilter(watched, event);
    }
    ~Impl() override {
        // The widget is still alive when the editor disposes its presenter.
        // Imported GL resources must be retired before their Vulkan backing.
        if (auto* preview = qobject_cast<QOpenGLWidget*>(widget.data())) {
            if (target.context && preview->context() == target.context)
                preview->makeCurrent();
        }
        releaseTarget("presenter destruction");
        if (widget) widget->setProperty("openshot_gpu_presenter", QVariant());
    }
    void PresentFrame(const std::shared_ptr<Frame>& value) override {
        ++frame_generation;
        frame = value;
        display_surface.reset();
        fallback_delivered = false;
        const bool gpu = frame && bool(frame->GetDeferredImage());
        if (GpuDebug() && (gpu != previous_frame_gpu || frame_generation <= 10 || frame_generation % 60 == 0))
            logPresentation("GPU presentation frame:", (frame ? frame->number : 0),
                            "generation=", frame_generation, "GPU=", gpu,
                            "target=", target_generation, "thread=", QThread::currentThreadId(),
                            "visible=", (widget && widget->isVisible()),
                            "active=", (widget && widget->window()->isActiveWindow()));
        previous_frame_gpu = gpu;
        if (frame && !gpu) {
            last_failure = "Frame is CPU-backed (decode, rendering, or an effect required CPU pixels)";
            fallback();
        }
        if (widget) {
            if (gpu && widget->metaObject()->indexOfMethod("gpu_presented(int)") >= 0)
                QMetaObject::invokeMethod(widget, "gpu_presented", Qt::DirectConnection,
                                          Q_ARG(int, static_cast<int>(frame->number)));
            widget->update();
        }
    }
    void fallback(bool painting = false) {
        if (!fallback_delivered && frame && widget) {
            fallback_delivered = true;
            ++fallback_frames;
            display_surface.reset();
            // A lost device cannot provide CPU pixels. Let the GUI clear its
            // caches and request a fresh CPU-rendered frame instead.
            if (VulkanDeviceLost() && frame->GetDeferredImage()) return;
            const auto generation = frame_generation;
            const bool trace = GpuDebug() && (fallback_frames <= 20 || fallback_frames % 100 == 0);
            const std::string prefix = trace ? "GPU CPU fallback " + std::to_string(generation) + ": " : "";
            const auto checkpoint = [&](const char* stage) {
                if (trace) Logger::Instance()->Log(prefix + stage, Logger::LevelInfo);
            };
            try {
                checkpoint("GetImage begin");
                const QImage image = *frame->GetImage();
                // Draw runs on the widget thread. The background was already
                // cleared, so provide the pixels for this paint before returning.
                // The slot only stores an image. Calling present() directly here
                // would clear the presenter and schedule another paint.
                if (painting && !image.isNull() && widget && widget->thread() == QThread::currentThread()
                        && widget->metaObject()->indexOfMethod("gpu_fallback_image(QImage)") >= 0
                        && QMetaObject::invokeMethod(widget, "gpu_fallback_image", Qt::DirectConnection,
                                                     Q_ARG(QImage, image))) {
                    checkpoint("image ready for current paint");
                    return;
                }
                checkpoint("GetImage complete; queue delivery");
                // A newer native frame may arrive before this queued CPU image.
                // VideoWidget::present clears the presenter, so stale callbacks
                // must not erase that newer frame (or survive an explicit Clear).
                const bool queued = QMetaObject::invokeMethod(this, [this, generation, image, trace, prefix]() {
                    if (generation != frame_generation || !widget) {
                        if (trace) Logger::Instance()->Log(prefix + "discard stale delivery", Logger::LevelInfo);
                        return;
                    }
                    if (trace) Logger::Instance()->Log(prefix + "widget delivery begin", Logger::LevelInfo);
                    const bool delivered = QMetaObject::invokeMethod(widget, "present", Qt::DirectConnection, Q_ARG(QImage, image));
                    if (trace) Logger::Instance()->Log(prefix + (delivered ? "widget delivery complete" : "widget delivery failed"), Logger::LevelInfo);
                }, Qt::QueuedConnection);
                if (trace) checkpoint(queued ? "delivery queued" : "queue delivery failed");
            } catch (const std::exception& error) {
                last_failure = std::string("GPU preview fallback could not read the frame: ") + error.what();
                Logger::Instance()->Log(last_failure, Logger::LevelWarning);
            }
        }
    }
    void waitFence(VkFence fence, const char* operation) {
        const VkResult result = vkWaitForFences(target.device, 1, &fence, VK_TRUE, handoffTimeoutNs());
        if (result == VK_TIMEOUT) {
            target.stalled = true;
            throw HandoffTimeout(std::string(operation) + ": GPU preview handoff timed out");
        }
        check(result, operation);
    }
    bool copyStuck() const {
        return target.copy_pending && vkWaitForFences(target.device, 1, &target.copy_fence, VK_TRUE, 0) != VK_SUCCESS;
    }
    // Returns false when submitted work can never retire. Its Vulkan objects
    // must then stay alive: destroying them while pending is invalid.
    bool recoverStalledHandoff() {
        handoff_broken = true;
        Logger::Instance()->Log("GPU preview handoff timed out; using the CPU preview for the rest of this session",
                                Logger::LevelWarning);
        if (copyStuck()) return false;
        if (!target.pending) return true;
        // OpenGL never signaled its side. Signal it from Vulkan so the queued
        // acquire can retire and its resources can be freed.
        auto* dc = reinterpret_cast<AVHWDeviceContext*>(target.device_ref->data);
        auto* vk = static_cast<AVVulkanDeviceContext*>(dc->hwctx);
        VkSubmitInfo signal{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        signal.signalSemaphoreCount = 1;
        signal.pSignalSemaphores = &target.handoff[1];
        vk->lock_queue(dc, target.family, 0);
        const VkResult submitted = vkQueueSubmit(target.queue, 1, &signal, VK_NULL_HANDLE);
        vk->unlock_queue(dc, target.family, 0);
        return submitted == VK_SUCCESS &&
            vkWaitForFences(target.device, 1, &target.fence, VK_TRUE, 2000000000ull) == VK_SUCCESS;
    }
    void waitCopy() {
        if (!target.copy_pending) return;
        waitFence(target.copy_fence, "Wait for presentation copy submission");
        target.copy_pending = false;
        target.copy_source.reset();
        check(vkResetFences(target.device, 1, &target.copy_fence), "Reset presentation copy fence");
    }
    void waitPending() {
        if (target.pending) {
            waitFence(target.fence, "Wait for presentation transfer");
            target.pending = false;
            check(vkResetFences(target.device, 1, &target.fence), "Reset presentation fence");
        }
        waitCopy();
    }
    // OpenGL objects are deleted only while their context is current; otherwise
    // they are released with that context.
    void releaseTarget(const char* reason) {
        QObject::disconnect(context_cleanup);
        context_cleanup = {};
        auto* context = QOpenGLContext::currentContext();
        if (GpuDebug() && target.device)
            logPresentation("GPU presentation retiring target:", target_generation, reason,
                            "frame generation=", frame_generation, "size=", target.width, target.height,
                            "context=", target.context.data(), "current=", context,
                            "pending=", target.pending, "copy pending=", target.copy_pending,
                            "thread=", QThread::currentThreadId());
        // OpenGL waits for a stuck Vulkan copy, so glFinish would never return.
        const bool glBlocked = target.device && target.stalled && copyStuck();
        if (target.context && context == target.context && !glBlocked) {
            // A Vulkan fence covers the buffer handoff, but not all GL/Qt work
            // using the imported objects. Finish that work before freeing the
            // external allocation, especially across resize/redock transitions.
            context->functions()->glFinish();
        }
        bool abandoned = false;
        if (target.device) {
            if (target.stalled) abandoned = !recoverStalledHandoff();
            else {
                try { waitPending(); }
                catch (const HandoffTimeout&) { abandoned = !recoverStalledHandoff(); }
                catch (const std::exception&) { vkDeviceWaitIdle(target.device); }
            }
        }
        if (target.context && context == target.context) {
            auto gl = context->functions();
            if (target.vertex_array) context->extraFunctions()->glDeleteVertexArrays(1, &target.vertex_array);
            if (target.buffer) gl->glDeleteBuffers(1, &target.buffer);
            if (target.gl_pixels) gl->glDeleteBuffers(1, &target.gl_pixels);
            if (target.texture) gl->glDeleteTextures(1, &target.texture);
            if (target.gl_memory)
                reinterpret_cast<PFNGLDELETEMEMORYOBJECTSEXTPROC>(context->getProcAddress("glDeleteMemoryObjectsEXT"))(1, &target.gl_memory);
            if (target.gl_semaphores[0] || target.gl_semaphores[1])
                reinterpret_cast<PFNGLDELETESEMAPHORESEXTPROC>(context->getProcAddress("glDeleteSemaphoresEXT"))(2, target.gl_semaphores);
        }
        target.program.reset(); // Qt defers deletion until the context is current.
        if (abandoned) {
            // Pending work still references these objects and the queue may be
            // blocked behind it. Leak them with their device and stop using the GPU.
            Logger::Instance()->Log("GPU preview handoff could not be recovered; its GPU buffers are kept until exit",
                                    Logger::LevelWarning);
            ReportVulkanResult(VK_ERROR_DEVICE_LOST);
            target.device = VK_NULL_HANDLE;
            target.device_ref = nullptr;
            // The pending copy still reads this frame.
            new std::shared_ptr<const VulkanFrameImage>(std::move(target.copy_source));
        }
        if (target.device) {
            if (target.fence) vkDestroyFence(target.device, target.fence, nullptr);
            if (target.copy_fence) vkDestroyFence(target.device, target.copy_fence, nullptr);
            if (target.pool) vkDestroyCommandPool(target.device, target.pool, nullptr);
            for (auto semaphore : target.handoff)
                if (semaphore) vkDestroySemaphore(target.device, semaphore, nullptr);
            if (target.stall) vkDestroySemaphore(target.device, target.stall, nullptr);
            if (target.pixels) vkDestroyBuffer(target.device, target.pixels, nullptr);
            if (target.memory) vkFreeMemory(target.device, target.memory, nullptr);
            if (target.probe) vkDestroyBuffer(target.device, target.probe, nullptr);
            if (target.probe_memory) vkFreeMemory(target.device, target.probe_memory, nullptr);
        }
#ifdef _WIN32
        for (auto handle : target.handles) CloseHandle(handle);
#endif
        av_buffer_unref(&target.device_ref);
        target = SharedTarget();
    }
    // GpuDebug: a 4-byte host-visible buffer that receives the frame's centre pixel.
    void createProbe(const VkPhysicalDeviceMemoryProperties& memoryProperties) {
        VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        create.size = 4;
        create.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        check(vkCreateBuffer(target.device, &create, nullptr, &target.probe), "Create debug probe");
        VkMemoryRequirements needs;
        vkGetBufferMemoryRequirements(target.device, target.probe, &needs);
        const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = needs.size;
        allocate.memoryTypeIndex = UINT32_MAX;
        for (uint32_t i = 0; i < memoryProperties.memoryTypeCount && allocate.memoryTypeIndex == UINT32_MAX; ++i)
            if ((needs.memoryTypeBits & (1u << i)) && (memoryProperties.memoryTypes[i].propertyFlags & wanted) == wanted)
                allocate.memoryTypeIndex = i;
        if (allocate.memoryTypeIndex == UINT32_MAX) throw std::runtime_error("No host-visible debug probe memory");
        check(vkAllocateMemory(target.device, &allocate, nullptr, &target.probe_memory), "Allocate debug probe");
        check(vkBindBufferMemory(target.device, target.probe, target.probe_memory, 0), "Bind debug probe");
        void* mapped = nullptr;
        check(vkMapMemory(target.device, target.probe_memory, 0, VK_WHOLE_SIZE, 0, &mapped), "Map debug probe");
        target.probe_pixel = static_cast<const unsigned char*>(mapped);
    }
    void createTarget(QOpenGLContext* context, const AVHWFramesContext* fc, int width, int height) {
        auto vk = static_cast<AVVulkanDeviceContext*>(fc->device_ctx->hwctx);
        VkPhysicalDeviceExternalBufferInfo bufferInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bufferInfo.handleType = kMemoryHandle;
        VkExternalBufferProperties bufferProperties{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        vkGetPhysicalDeviceExternalBufferProperties(vk->phys_dev, &bufferInfo, &bufferProperties);
        VkPhysicalDeviceExternalSemaphoreInfo semaphoreExportInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO};
        semaphoreExportInfo.handleType = kSemaphoreHandle;
        VkExternalSemaphoreProperties semaphoreProperties{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
        vkGetPhysicalDeviceExternalSemaphoreProperties(vk->phys_dev, &semaphoreExportInfo, &semaphoreProperties);
        const bool exportDedicatedOnly = presentation::CheckExports(
            bufferProperties, semaphoreProperties, kMemoryHandle, kSemaphoreHandle);
        target.device_ref = av_buffer_ref(fc->device_ref);
        if (!target.device_ref) throw std::bad_alloc();
        target.device = vk->act_dev;
        target.context = context;
        context_cleanup = QObject::connect(context, &QOpenGLContext::aboutToBeDestroyed,
            this, [this]() {
                // Floating/redocking a QOpenGLWidget can replace its context.
                // Clean up while that context still exists, not on a later Draw
                // after QPointer has become null and GL imports are orphaned.
                if (auto* preview = qobject_cast<QOpenGLWidget*>(widget.data()))
                    preview->makeCurrent();
                releaseTarget("context destruction");
            }, Qt::DirectConnection);
        target.width = width;
        target.height = height;
        ++target_generation;
        target.family = VulkanComputeQueueFamily(vk);
        vkGetDeviceQueue(target.device, target.family, 0, &target.queue);
        auto gl = context->functions();
        auto extra = context->extraFunctions();
        auto createMemory = glFunction<PFNGLCREATEMEMORYOBJECTSEXTPROC>(context, "glCreateMemoryObjectsEXT");
        auto memoryParameter = glFunction<PFNGLMEMORYOBJECTPARAMETERIVEXTPROC>(context, "glMemoryObjectParameterivEXT");
        auto bufferMemory = glFunction<PFNGLBUFFERSTORAGEMEMEXTPROC>(context, "glBufferStorageMemEXT");
        auto createSemaphores = glFunction<PFNGLGENSEMAPHORESEXTPROC>(context, "glGenSemaphoresEXT");
        glFunction<PFNGLDELETEMEMORYOBJECTSEXTPROC>(context, "glDeleteMemoryObjectsEXT");
        glFunction<PFNGLDELETESEMAPHORESEXTPROC>(context, "glDeleteSemaphoresEXT");
        target.wait_semaphore = glFunction<PFNGLWAITSEMAPHOREEXTPROC>(context, "glWaitSemaphoreEXT");
        target.signal_semaphore = glFunction<PFNGLSIGNALSEMAPHOREEXTPROC>(context, "glSignalSemaphoreEXT");
#ifdef _WIN32
        auto importMemory = glFunction<ImportMemory>(context, "glImportMemoryWin32HandleEXT");
        auto importSemaphore = glFunction<ImportSemaphore>(context, "glImportSemaphoreWin32HandleEXT");
        auto getMemoryHandle = reinterpret_cast<PFN_vkGetMemoryWin32HandleKHR>(vkGetDeviceProcAddr(target.device, "vkGetMemoryWin32HandleKHR"));
        auto getSemaphoreHandle = reinterpret_cast<PFN_vkGetSemaphoreWin32HandleKHR>(vkGetDeviceProcAddr(target.device, "vkGetSemaphoreWin32HandleKHR"));
#else
        auto importMemory = glFunction<ImportMemory>(context, "glImportMemoryFdEXT");
        auto importSemaphore = glFunction<ImportSemaphore>(context, "glImportSemaphoreFdEXT");
        auto getMemoryHandle = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(target.device, "vkGetMemoryFdKHR"));
        auto getSemaphoreHandle = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(vkGetDeviceProcAddr(target.device, "vkGetSemaphoreFdKHR"));
#endif
        if (!getMemoryHandle || !getSemaphoreHandle)
            throw std::runtime_error("Vulkan device lacks external memory/semaphore export");

        const VkDeviceSize size = VkDeviceSize(width) * height * 4;
        // Some OpenGL drivers close the program when the card is full, so never
        // ask them for the shared preview image unless it clearly fits.
        if (vulkan_memory::Critical(vulkan_memory::QueryHeap(), size))
            throw std::runtime_error("Not enough free GPU memory for the preview image");
        VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        external.handleTypes = kMemoryHandle;
        VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &external};
        create.size = size;
        create.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        create.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateBuffer(target.device, &create, nullptr, &target.pixels), "Create presentation buffer");
        VkMemoryDedicatedRequirements dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 requirements{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
        VkBufferMemoryRequirementsInfo2 requirementInfo{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
        requirementInfo.buffer = target.pixels;
        vkGetBufferMemoryRequirements2(target.device, &requirementInfo, &requirements);
        VkPhysicalDeviceMemoryProperties memoryProperties;
        vkGetPhysicalDeviceMemoryProperties(vk->phys_dev, &memoryProperties);
        uint32_t memoryType = UINT32_MAX;
        for (uint32_t i = 0; i < memoryProperties.memoryTypeCount && memoryType == UINT32_MAX; ++i)
            if ((requirements.memoryRequirements.memoryTypeBits & (1u << i)) &&
                (memoryProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                memoryType = i;
        if (memoryType == UINT32_MAX) throw std::runtime_error("No device-local presentation memory");
        const bool requireDedicated = dedicated.requiresDedicatedAllocation || exportDedicatedOnly;
        bool useDedicated = dedicated.prefersDedicatedAllocation || requireDedicated;
        // GpuDebug: OPENSHOT_PRESENTATION_DEDICATED=0|1 overrides the driver's preference.
        const auto forceDedicated = GpuDebugSetting("OPENSHOT_PRESENTATION_DEDICATED");
        if (forceDedicated == "1")
            useDedicated = true;
        else if (forceDedicated == "0" && !requireDedicated)
            useDedicated = false;
        VkMemoryDedicatedAllocateInfo dedicatedInfo{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicatedInfo.buffer = target.pixels;
        VkExportMemoryAllocateInfo exportInfo{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, useDedicated ? &dedicatedInfo : nullptr};
        exportInfo.handleTypes = kMemoryHandle;
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exportInfo};
        allocate.allocationSize = requirements.memoryRequirements.size;
        allocate.memoryTypeIndex = memoryType;
        {
            vulkan_memory::Reservation reserve(allocate.allocationSize);
            check(vkAllocateMemory(target.device, &allocate, nullptr, &target.memory), "Allocate presentation memory");
        }
        check(vkBindBufferMemory(target.device, target.pixels, target.memory, 0), "Bind presentation memory");
        if (GpuDebug()) {
            const auto& type = memoryProperties.memoryTypes[memoryType];
            char flags[64];
            std::snprintf(flags, sizeof(flags), "0x%x; heap %u flags=0x%x", type.propertyFlags, type.heapIndex,
                          memoryProperties.memoryHeaps[type.heapIndex].flags);
            Logger::Instance()->Log("GPU debug presentation buffer: " + std::to_string(width) + "x" +
                std::to_string(height) + "; size=" + std::to_string(size) + "; allocation=" +
                std::to_string(requirements.memoryRequirements.size) + "; memory type " + std::to_string(memoryType) +
                " flags=" + flags + "; dedicated prefers=" + std::to_string(dedicated.prefersDedicatedAllocation) +
                " requires=" + std::to_string(requireDedicated) + " used=" +
                std::to_string(useDedicated) + "; override=" + forceDedicated.toStdString()
#ifdef _WIN32
                + "; handles=" + (kKmtHandles ? "kmt" : "nt")
#endif
                , Logger::LevelInfo);
            createProbe(memoryProperties);
        }
        // Stop at the failed import/storage operation in every build. Debug
        // logging must not change whether an invalid resource is used next.
        const auto glStep = [&](const char* name) {
            checkGl(gl, name);
            if (GpuDebug())
                Logger::Instance()->Log(std::string("GPU debug OpenGL ") + name + ": error=0", Logger::LevelInfo);
        };

        createMemory(1, &target.gl_memory);
        glStep("create memory object");
        GLint glDedicated = useDedicated;
        memoryParameter(target.gl_memory, GL_DEDICATED_MEMORY_OBJECT_EXT, &glDedicated);
        glStep("configure memory object");
        const bool rejectImport = GpuDebugSetting("OPENSHOT_PRESENTATION_TEST") == "import-error";
#ifdef _WIN32
        VkMemoryGetWin32HandleInfoKHR memoryInfo{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
        memoryInfo.memory = target.memory;
        memoryInfo.handleType = kMemoryHandle;
        HANDLE memoryHandle = nullptr;
        check(getMemoryHandle(target.device, &memoryInfo, &memoryHandle), "Export presentation memory");
        if (rejectImport) gl->glBindBuffer(GL_TEXTURE_2D, 0); // GpuDebug: reject before consuming the handle.
        else importMemory(target.gl_memory, requirements.memoryRequirements.size, kGLHandle, memoryHandle);
        if (!kKmtHandles) target.handles.push_back(memoryHandle);
        glStep("import memory");
#else
        VkMemoryGetFdInfoKHR memoryInfo{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        memoryInfo.memory = target.memory;
        memoryInfo.handleType = kMemoryHandle;
        int memoryFd = -1;
        check(getMemoryHandle(target.device, &memoryInfo, &memoryFd), "Export presentation memory");
        if (rejectImport) gl->glBindBuffer(GL_TEXTURE_2D, 0); // GpuDebug: GL does not consume this fd.
        else importMemory(target.gl_memory, requirements.memoryRequirements.size, kGLHandle, memoryFd);
        try { glStep("import memory"); } // GL owns the fd only after successful import.
        catch (...) { close(memoryFd); throw; }
#endif
        GLint previousUnpack = 0, previousTexture = 0;
        gl->glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &previousUnpack);
        gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
        gl->glGenBuffers(1, &target.gl_pixels);
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, target.gl_pixels);
        glStep("create pixel buffer");
        bufferMemory(GL_PIXEL_UNPACK_BUFFER, size, target.gl_memory, 0);
        glStep("buffer storage");
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, previousUnpack);
        gl->glGenTextures(1, &target.texture);
        gl->glBindTexture(GL_TEXTURE_2D, target.texture);
        glStep("create presentation texture");
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glStep("texture");
        gl->glBindTexture(GL_TEXTURE_2D, previousTexture);

        VkExportSemaphoreCreateInfo exportSemaphore{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
        exportSemaphore.handleTypes = kSemaphoreHandle;
        VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &exportSemaphore};
        createSemaphores(2, target.gl_semaphores);
        glStep("create semaphore objects");
        for (int direction = 0; direction < 2; ++direction) {
            check(vkCreateSemaphore(target.device, &semaphoreInfo, nullptr, &target.handoff[direction]), "Create presentation semaphore");
#ifdef _WIN32
            VkSemaphoreGetWin32HandleInfoKHR handleInfo{VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR};
            handleInfo.semaphore = target.handoff[direction];
            handleInfo.handleType = kSemaphoreHandle;
            HANDLE semaphoreHandle = nullptr;
            check(getSemaphoreHandle(target.device, &handleInfo, &semaphoreHandle), "Export presentation semaphore");
            importSemaphore(target.gl_semaphores[direction], kGLHandle, semaphoreHandle);
            if (!kKmtHandles) target.handles.push_back(semaphoreHandle);
#else
            VkSemaphoreGetFdInfoKHR handleInfo{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
            handleInfo.semaphore = target.handoff[direction];
            handleInfo.handleType = kSemaphoreHandle;
            int semaphoreFd = -1;
            check(getSemaphoreHandle(target.device, &handleInfo, &semaphoreFd), "Export presentation semaphore");
            importSemaphore(target.gl_semaphores[direction], kGLHandle, semaphoreFd);
            try { glStep("import semaphore"); }
            catch (...) { close(semaphoreFd); throw; }
#endif
#ifdef _WIN32
            glStep("import semaphore");
#endif
        }
        checkGl(gl, "Initialize OpenGL presentation imports");

        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = target.family;
        check(vkCreateCommandPool(target.device, &poolInfo, nullptr, &target.pool), "Create presentation command pool");
        VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocation.commandPool = target.pool;
        allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocation.commandBufferCount = 2;
        check(vkAllocateCommandBuffers(target.device, &allocation, target.commands), "Allocate presentation commands");
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        check(vkCreateFence(target.device, &fenceInfo, nullptr, &target.fence), "Create presentation fence");
        check(vkCreateFence(target.device, &fenceInfo, nullptr, &target.copy_fence), "Create presentation copy fence");
        // The acquire from OpenGL is the same every frame.
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(target.commands[1], &begin), "Begin presentation acquire");
        VkBufferMemoryBarrier acquire{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        acquire.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        acquire.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        acquire.dstQueueFamilyIndex = target.family;
        acquire.buffer = target.pixels;
        acquire.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(target.commands[1], VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 1, &acquire, 0, nullptr);
        check(vkEndCommandBuffer(target.commands[1]), "End presentation acquire");

        target.program.reset(new QOpenGLShaderProgram);
        if (!target.program->addShaderFromSourceCode(QOpenGLShader::Vertex,
            "attribute vec2 vertex; varying vec2 uv; void main(){uv=vec2((vertex.x+1.0)*0.5,(1.0-vertex.y)*0.5);gl_Position=vec4(vertex,0,1);}") ||
            !target.program->addShaderFromSourceCode(QOpenGLShader::Fragment,
            "uniform sampler2D video; varying vec2 uv; void main(){gl_FragColor=texture2D(video,uv);}") || !target.program->link())
            throw std::runtime_error("OpenGL presentation shader: " + target.program->log().toStdString());
        const float vertices[] = {-1,-1, 1,-1, -1,1, 1,1};
        GLint previousVertexArray = 0;
        gl->glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousVertexArray);
        extra->glGenVertexArrays(1, &target.vertex_array);
        extra->glBindVertexArray(target.vertex_array);
        gl->glGenBuffers(1, &target.buffer);
        gl->glBindBuffer(GL_ARRAY_BUFFER, target.buffer);
        gl->glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
        const int vertex = target.program->attributeLocation("vertex");
        target.program->enableAttributeArray(vertex);
        target.program->setAttributeBuffer(vertex, GL_FLOAT, 0, 2);
        gl->glBindBuffer(GL_ARRAY_BUFFER, 0);
        extra->glBindVertexArray(previousVertexArray);
    }
    bool draw(int x, int y, int width, int height) {
        if (qEnvironmentVariable("OPENSHOT_PRESENTATION_BACKEND") == "cpu")
            return unavailable("OPENSHOT_PRESENTATION_BACKEND=cpu (Vulkan processing remains enabled)");
        auto lastStage = std::chrono::steady_clock::now();
        const bool trace = GpuDebug();
        // GpuDebug switches: draw solid magenta instead of the video, or have
        // the CPU wait for each side instead of sharing semaphores.
        const auto testMode = GpuDebugSetting("OPENSHOT_PRESENTATION_TEST");
        const bool pattern = testMode == "pattern";
        static const bool cpuWait = GpuDebugSetting("OPENSHOT_PRESENTATION_SYNC") == "wait";
        auto stage = [&](const char* name) {
            if (!trace) return;
            auto now = std::chrono::steady_clock::now();
            logPresentation("GPU presentation", name, std::chrono::duration<double, std::milli>(now-lastStage).count());
            lastStage = now;
        };
        auto context = QOpenGLContext::currentContext();
        if (!context) return unavailable("No current Qt OpenGL context");
        if (auto* preview = qobject_cast<QOpenGLWidget*>(widget.data())) {
            if (preview->context() != context || !preview->isValid() ||
                preview->width() <= 0 || preview->height() <= 0 || !preview->defaultFramebufferObject())
                return unavailable("Preview OpenGL framebuffer is unavailable during a dock layout change");
        }
        if (logged_context != context) {
            auto text = [&](GLenum name) {
                const auto* value = context->functions()->glGetString(name);
                return value ? reinterpret_cast<const char*>(value) : "unknown";
            };
            Logger::Instance()->Log(std::string("GPU presentation Qt context: vendor=") + text(GL_VENDOR) +
                "; renderer=" + text(GL_RENDERER) + "; version=" + text(GL_VERSION) +
                "; OpenGL ES=" + (context->isOpenGLES() ? "yes" : "no") +
                "; external memory=" + (context->hasExtension(kMemoryExtension) ? "yes" : "no") +
                "; external semaphore=" + (context->hasExtension(kSemaphoreExtension) ? "yes" : "no"), Logger::LevelInfo);
            logged_context = context;
            identity_logged = false;
        }
        stage("begin draw");
        if (context->isOpenGLES())
            return unavailable("Vulkan presentation requires desktop OpenGL; Qt selected OpenGL ES/ANGLE (try QT_OPENGL=desktop)");
        if (!frame || !widget) return unavailable("No video frame or preview widget");
        if (fallback_delivered) return false;
        if (VulkanDeviceLost())
            return unavailable("GPU device lost (driver reset or GPU timeout); the CPU is used for the rest of this session");
        if (handoff_broken)
            return unavailable("GPU preview handoff timed out; the CPU preview is used for the rest of this session");
        if (std::chrono::steady_clock::now() < retry_after) return unavailable(paused_reason);
        auto authoritative = frame->GetDeferredImage();
        if (!authoritative) return unavailable("Frame has no deferred GPU surface");
        auto surface = display_surface ? display_surface : std::dynamic_pointer_cast<const VulkanFrameImage>(authoritative);
        if (!surface) return unavailable("Frame cannot be presented as a Vulkan RGBA surface");
        auto inputContext = reinterpret_cast<AVHWFramesContext*>(surface->GetFrame()->hw_frames_ctx->data);
        if (inputContext->sw_format != AV_PIX_FMT_RGBA) {
            stage("begin RGBA conversion");
            surface = std::dynamic_pointer_cast<const VulkanFrameImage>(RenderVulkanImage(
                surface, nullptr, surface->GetWidth(), surface->GetHeight(), QTransform(), 1.0, Qt::black));
            if (!surface) return unavailable("Frame cannot be presented as a Vulkan RGBA surface");
        }
        display_surface = surface;
        stage("surface");
        const AVFrame* source = surface->GetFrame();
        auto fc = reinterpret_cast<AVHWFramesContext*>(source->hw_frames_ctx->data);
        auto vfc = static_cast<AVVulkanFramesContext*>(fc->hwctx);
        auto dc = fc->device_ctx;
        auto vk = static_cast<AVVulkanDeviceContext*>(dc->hwctx);
        auto image = reinterpret_cast<AVVkFrame*>(source->data[0]);
        // Multi-plane decode surfaces must first go through the RGBA compositor.
        if (fc->sw_format != AV_PIX_FMT_RGBA || vfc->format[0] != VK_FORMAT_R8G8B8A8_UNORM || image->img[1])
            return unavailable("Unsupported Vulkan image format for OpenGL sharing");
        if (!(vfc->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
            return unavailable("Vulkan frame cannot be copied for OpenGL sharing");
        VkPhysicalDeviceIDProperties identity{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &identity};
        vkGetPhysicalDeviceProperties2(vk->phys_dev, &properties);
        const bool logIdentity = !identity_logged;
        if (logIdentity) {
            Logger::Instance()->Log(std::string("GPU presentation Vulkan device: ") + properties.properties.deviceName +
                "; UUID=" + QByteArray(reinterpret_cast<const char*>(identity.deviceUUID), VK_UUID_SIZE).toHex().toStdString(),
                Logger::LevelInfo);
            identity_logged = true;
        }
        if (!context->hasExtension(kMemoryExtension) || !context->hasExtension(kSemaphoreExtension))
            return unavailable("OpenGL driver lacks external memory or semaphore sharing extensions");
        auto gl = context->functions();
        auto extra = context->extraFunctions();
        TextureBindingGuard textureBinding(gl);
        PixelUnpackGuard pixelUnpack(gl);
        DrawStateGuard drawState(context);
        // Errors from the caller must not be attributed to our next operation.
        discardGlErrors(gl);
        auto getUuid = glFunction<PFNGLGETUNSIGNEDBYTEI_VEXTPROC>(context, "glGetUnsignedBytei_vEXT");
        GLint deviceCount = 0;
        gl->glGetIntegerv(GL_NUM_DEVICE_UUIDS_EXT, &deviceCount);
        bool sameDevice = false;
        for (int i = 0; i < deviceCount; ++i) {
            GLubyte uuid[GL_UUID_SIZE_EXT];
            getUuid(GL_DEVICE_UUID_EXT, i, uuid);
            if (logIdentity)
                Logger::Instance()->Log("GPU presentation OpenGL device UUID=" +
                    QByteArray(reinterpret_cast<const char*>(uuid), GL_UUID_SIZE_EXT).toHex().toStdString(), Logger::LevelInfo);
            sameDevice = sameDevice || std::memcmp(uuid, identity.deviceUUID, VK_UUID_SIZE) == 0;
        }
        if (!sameDevice) {
            const auto* renderer = gl->glGetString(GL_RENDERER);
            return unavailable(std::string("Qt/OpenGL and Vulkan selected different GPUs (OpenGL: ") +
                (renderer ? reinterpret_cast<const char*>(renderer) : "unknown") +
                "; Vulkan: " + properties.properties.deviceName + ")");
        }
        if (VulkanComputeQueueFamily(vk) < 0)
            return unavailable("Vulkan device lacks a compute queue");

        bool locked = false;
        uint64_t copyValue = 0;
        // GpuDebug: centre pixel at each step, for the first 10 frames and every 60th.
        const bool probeFrame = trace && (++debug_frames <= 10 || debug_frames % 60 == 0);
        std::string pixels;
        try {
            if (target.context != context || target.device != vk->act_dev ||
                target.width != source->width || target.height != source->height) {
                releaseTarget("size/device/context change");
                createTarget(context, fc, source->width, source->height);
                stage("create shared buffer");
            }
            // The previous frame's commands must retire before re-recording.
            waitPending();
            stage("previous frame");
            const auto submit = [&](const VkSubmitInfo& info, VkFence signalFence) {
                vk->lock_queue(dc, target.family, 0);
                const auto result = vkQueueSubmit(target.queue, 1, &info, signalFence);
                vk->unlock_queue(dc, target.family, 0);
                check(result, "Submit presentation transfer");
            };
            vfc->lock_frame(fc, image);
            locked = true;
            VkCommandBuffer copy = target.commands[0];
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            check(vkBeginCommandBuffer(copy, &begin), "Begin presentation copy");
            // FFmpeg frames are concurrent or owned by the compute family, so
            // the copy needs no ownership transfer of the source.
            VkImageMemoryBarrier toCopy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            toCopy.srcAccessMask = image->access[0];
            toCopy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            toCopy.oldLayout = image->layout[0];
            toCopy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            toCopy.srcQueueFamilyIndex = toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toCopy.image = image->img[0];
            toCopy.subresourceRange = kColor;
            vkCmdPipelineBarrier(copy, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &toCopy);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {static_cast<uint32_t>(target.width), static_cast<uint32_t>(target.height), 1};
            if (pattern)
                vkCmdFillBuffer(copy, target.pixels, 0, VK_WHOLE_SIZE, 0xFFFF00FFu); // RGBA ff00ffff
            else
                vkCmdCopyImageToBuffer(copy, image->img[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.pixels, 1, &region);
            if (target.probe) {
                VkBufferImageCopy centre{};
                centre.imageSubresource = region.imageSubresource;
                centre.imageOffset = {target.width / 2, target.height / 2, 0};
                centre.imageExtent = {1, 1, 1};
                vkCmdCopyImageToBuffer(copy, image->img[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.probe, 1, &centre);
                VkMemoryBarrier toHost{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                vkCmdPipelineBarrier(copy, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                     0, 1, &toHost, 0, nullptr, 0, nullptr);
            }
            VkBufferMemoryBarrier release{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
            release.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            release.srcQueueFamilyIndex = target.family;
            release.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            release.buffer = target.pixels;
            release.size = VK_WHOLE_SIZE;
            vkCmdPipelineBarrier(copy, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 0, 0, nullptr, 1, &release, 0, nullptr);
            check(vkEndCommandBuffer(copy), "End presentation copy");
            // Advance the frame's timeline and release the copy to OpenGL.
            const uint64_t waitValue = image->sem_value[0];
            const uint64_t signalValues[2] = {image->sem_value[0] + 1, 0};
            const VkSemaphore copySignals[2] = {image->sem[0], target.handoff[0]};
            VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
            timeline.waitSemaphoreValueCount = 1;
            timeline.pWaitSemaphoreValues = &waitValue;
            timeline.signalSemaphoreValueCount = cpuWait ? 1 : 2;
            timeline.pSignalSemaphoreValues = signalValues;
            const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkSubmitInfo copyInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO, &timeline};
            copyInfo.waitSemaphoreCount = 1;
            copyInfo.pWaitSemaphores = &image->sem[0];
            copyInfo.pWaitDstStageMask = &waitStage;
            copyInfo.commandBufferCount = 1;
            copyInfo.pCommandBuffers = &copy;
            copyInfo.signalSemaphoreCount = cpuWait ? 1 : 2;
            copyInfo.pSignalSemaphores = copySignals;
            submit(copyInfo, target.copy_fence);
            target.copy_pending = true;
            target.copy_source = surface;
            copyValue = ++image->sem_value[0];
            image->layout[0] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            image->access[0] = VK_ACCESS_TRANSFER_READ_BIT;
            vfc->unlock_frame(fc, image);
            locked = false;
            stage("copy submit");
            if (cpuWait || probeFrame) {
                VkSemaphoreWaitInfo copyDone{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
                copyDone.semaphoreCount = 1;
                copyDone.pSemaphores = &image->sem[0];
                copyDone.pValues = &copyValue;
                check(vkWaitSemaphores(target.device, &copyDone, UINT64_MAX), "Wait for presentation copy");
                if (probeFrame && target.probe_pixel)
                    pixels += "vulkan=" + pixelText(target.probe_pixel);
            }

            if (!cpuWait) {
                // GpuDebug: reject an invalid buffer target instead of queuing
                // the wait, to exercise the same GL-error/cleanup path safely.
                if (testMode == "wait-error") gl->glBindBuffer(GL_TEXTURE_2D, 0);
                else target.wait_semaphore(target.gl_semaphores[0], 1, &target.gl_pixels, 0, nullptr, nullptr);
                checkGl(gl, "Wait for Vulkan presentation semaphore");
            }
            if (probeFrame) {
                using GetBufferSubData = void (QOPENGLF_APIENTRYP)(GLenum, GLintptr, GLsizeiptr, void*);
                auto getBufferSubData = reinterpret_cast<GetBufferSubData>(context->getProcAddress("glGetBufferSubData"));
                unsigned char pixel[4] = {0, 0, 0, 0};
                GLint previousCopy = 0;
                gl->glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previousCopy);
                gl->glBindBuffer(GL_COPY_READ_BUFFER, target.gl_pixels);
                if (getBufferSubData)
                    getBufferSubData(GL_COPY_READ_BUFFER, (GLintptr(target.height / 2) * target.width + target.width / 2) * 4, 4, pixel);
                gl->glBindBuffer(GL_COPY_READ_BUFFER, previousCopy);
                pixels += " buffer=" + pixelText(pixel);
            }
            GLint viewport[4], previousVertexArray = 0;
            gl->glGetIntegerv(GL_VIEWPORT, viewport);
            gl->glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousVertexArray);
            gl->glActiveTexture(GL_TEXTURE0);
            gl->glBindTexture(GL_TEXTURE_2D, target.texture);
            gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, target.gl_pixels);
            // GpuDebug: offset 1 exceeds this tightly sized PBO by one byte.
            const void* offset = testMode == "upload-error" ? reinterpret_cast<const void*>(1) : nullptr;
            gl->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, target.width, target.height, GL_RGBA, GL_UNSIGNED_BYTE, offset);
            gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            checkGl(gl, "Upload presentation texture");
            if (probeFrame) {
                unsigned char pixel[4] = {0, 0, 0, 0};
                GLint previousFramebuffer = 0;
                GLuint probe = 0;
                gl->glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFramebuffer);
                gl->glGenFramebuffers(1, &probe);
                gl->glBindFramebuffer(GL_FRAMEBUFFER, probe);
                gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.texture, 0);
                gl->glReadPixels(target.width / 2, target.height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
                gl->glBindFramebuffer(GL_FRAMEBUFFER, previousFramebuffer);
                gl->glDeleteFramebuffers(1, &probe);
                const GLenum readError = gl->glGetError();
                pixels += " texture=" + pixelText(pixel) + (readError ? " (GL error " + std::to_string(readError) + ")" : "");
            }
            gl->glViewport(x, y, width, height);
            gl->glDisable(GL_DEPTH_TEST);
            gl->glDisable(GL_SCISSOR_TEST);
            gl->glDisable(GL_STENCIL_TEST);
            gl->glDisable(GL_BLEND);
            gl->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            target.program->bind();
            target.program->setUniformValue("video", 0);
            extra->glBindVertexArray(target.vertex_array);
            gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            checkGl(gl, "Draw presentation texture");
            if (trace) {
                const auto error = gl->glGetError();
                GLint framebuffer = 0, activeProgram = 0, boundTexture = 0;
                gl->glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
                gl->glGetIntegerv(GL_CURRENT_PROGRAM, &activeProgram);
                gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &boundTexture);
                logPresentation("GPU presentation draw state: error=", error,
                                "framebuffer=", framebuffer, "program=", activeProgram,
                                "texture=", boundTexture);
                // Log where the frame lands whenever that changes.
                const qreal ratio = widget ? widget->devicePixelRatioF() : 0.0;
                const std::string geometry = "draw " + std::to_string(x) + "," + std::to_string(y) + " " +
                    std::to_string(width) + "x" + std::to_string(height) + "; frame " + std::to_string(target.width) +
                    "x" + std::to_string(target.height) + "; GL viewport " + std::to_string(viewport[0]) + "," +
                    std::to_string(viewport[1]) + " " + std::to_string(viewport[2]) + "x" + std::to_string(viewport[3]) +
                    "; framebuffer " + std::to_string(framebuffer) + "; widget " +
                    std::to_string(widget ? widget->width() : 0) + "x" + std::to_string(widget ? widget->height() : 0) +
                    " at scale " + std::to_string(ratio) + "; pattern=" + std::to_string(pattern) +
                    " cpu wait=" + std::to_string(cpuWait) + "; GL error=" + std::to_string(error);
                if (geometry != debug_geometry) {
                    debug_geometry = geometry;
                    Logger::Instance()->Log("GPU debug presentation " + geometry, Logger::LevelInfo);
                }
            }
            if (probeFrame) {
                unsigned char pixel[4] = {0, 0, 0, 0};
                gl->glReadPixels(x + width / 2, y + height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
                const GLenum readError = gl->glGetError();
                pixels += " screen=" + pixelText(pixel) + (readError ? " (GL error " + std::to_string(readError) + ")" : "");
                Logger::Instance()->Log("GPU debug preview pixels, frame " + std::to_string(debug_frames) + ": " + pixels,
                                        Logger::LevelInfo);
            }
            extra->glBindVertexArray(previousVertexArray);
            target.program->release();
            gl->glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
            checkGl(gl, "Draw presentation texture");
            // Signals once the unpack above has finished reading the buffer.
            if (cpuWait) {
                gl->glFinish();
            } else {
                // GpuDebug: generate a defined GL error without queuing a signal.
                if (testMode == "signal-error") gl->glBindBuffer(GL_TEXTURE_2D, 0);
                // GpuDebug: act like a driver that accepts the signal but never delivers it.
                else if (testMode == "signal-missing") {}
                else target.signal_semaphore(target.gl_semaphores[1], 1, &target.gl_pixels, 0, nullptr, nullptr);
                // Do not queue a Vulkan wait unless OpenGL accepted its signal.
                // An invalid signal would otherwise leave the fence unsignaled.
                checkGl(gl, "Signal OpenGL presentation semaphore");
                gl->glFlush();
            }
            checkGl(gl, "Flush OpenGL presentation");
            stage("GL draw flush");

            VkSubmitInfo acquireInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            acquireInfo.waitSemaphoreCount = cpuWait ? 0 : 1;
            acquireInfo.pWaitSemaphores = &target.handoff[1];
            acquireInfo.pWaitDstStageMask = &waitStage;
            acquireInfo.commandBufferCount = 1;
            acquireInfo.pCommandBuffers = &target.commands[1];
            const uint64_t neverReached = 1;
            VkTimelineSemaphoreSubmitInfo stallWait{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
            if (testMode == "signal-missing") {
                // Some drivers block inside vkQueueSubmit on an unsignaled binary
                // semaphore. A timeline wait leaves the fence pending instead.
                if (!target.stall) {
                    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
                    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
                    VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
                    check(vkCreateSemaphore(target.device, &create, nullptr, &target.stall), "Create stalled handoff");
                }
                stallWait.waitSemaphoreValueCount = 1;
                stallWait.pWaitSemaphoreValues = &neverReached;
                acquireInfo.pNext = &stallWait;
                acquireInfo.waitSemaphoreCount = 1;
                acquireInfo.pWaitSemaphores = &target.stall;
            }
            submit(acquireInfo, target.fence);
            target.pending = true;
            stage("acquire submit");
            return true;
        } catch (...) {
            if (locked) vfc->unlock_frame(fc, image);
            // A half-finished handoff leaves the semaphores unusable.
            // releaseTarget waits on the copy fence even if a failed GL signal
            // prevented the acquire submit. Never wait on that missing signal.
            releaseTarget("draw failure");
            throw;
        }
    }
};
VulkanOpenGLPresenter::VulkanOpenGLPresenter(uintptr_t widget)
    : impl(new Impl(reinterpret_cast<QWidget*>(widget))) {}
VulkanOpenGLPresenter::~VulkanOpenGLPresenter() = default;
bool VulkanOpenGLPresenter::Draw(int x, int y, int width, int height) {
    // There is nowhere to display a CPU fallback either. Keep the GPU frame so
    // expanding a collapsed dock can present it without a readback.
    if (width <= 0 || height <= 0)
        return impl->unavailable("Preview has no drawable area during a dock layout change");
    try {
        if (impl->draw(x, y, width, height)) {
            impl->last_failure.clear();
            impl->failures_in_a_row = 0;
            ++impl->native_draws;
            return true;
        }
    } catch (const std::exception& error) {
        impl->last_failure = error.what();
        Logger::Instance()->Log(std::string("Vulkan presentation fallback: ") + error.what(), Logger::LevelWarning);
        if (!VulkanDeviceLost()) {
            // Usually low GPU memory: free cached GPU images, then retry later
            // instead of failing again on every frame.
            ReleaseVulkanMemory();
            const int failures = ++impl->failures_in_a_row;
            const auto delay = std::chrono::milliseconds(std::min(30000, 500 << std::min(failures - 1, 6)));
            impl->retry_after = std::chrono::steady_clock::now() + delay;
            impl->paused_reason = std::string("GPU preview paused after an error; retrying shortly (") +
                error.what() + ")";
            Logger::Instance()->Log("GPU preview failed (" + std::to_string(failures) + " in a row); retrying in " +
                std::to_string(delay.count()) + " ms: " + error.what(), Logger::LevelWarning);
        }
    }
    impl->fallback(true);
    return false;
}
int VulkanOpenGLPresenter::Width() const { return impl->frame ? impl->frame->GetWidth() : 0; }
int VulkanOpenGLPresenter::Height() const { return impl->frame ? impl->frame->GetHeight() : 0; }
void VulkanOpenGLPresenter::Clear() {
    ++impl->frame_generation;
    impl->frame.reset();
    impl->display_surface.reset();
}
uint64_t VulkanOpenGLPresenter::NativeDraws() const { return impl->native_draws; }
uint64_t VulkanOpenGLPresenter::FallbackFrames() const { return impl->fallback_frames; }
std::string VulkanOpenGLPresenter::FallbackReason() const { return impl->last_failure; }
void VulkanOpenGLPresenter::Present(std::shared_ptr<Frame> frame) {
    if (QThread::currentThread() == impl->thread()) {
        impl->PresentFrame(frame);
    } else {
        QMetaObject::invokeMethod(impl.get(), [receiver=impl.get(), frame]() {
            receiver->PresentFrame(frame);
        }, Qt::QueuedConnection);
    }
}
}
