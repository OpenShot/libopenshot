#include "PreviewCheckerboard.h"
// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#define GL_SILENCE_DEPRECATION
#include "VulkanOpenGLPresenter.h"
#include "VideoRenderer.h"
#include "../VulkanFrameImage.h"
#include "../VulkanCompositor.h"
#include "../GpuDevices.h"
#include "../Logger.h"
#include "../MacVulkanInterop.h"
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QPointer>
#include <QWidget>
#include <QVariant>
#include <QDebug>
#include <QThread>
#import <OpenGL/OpenGL.h>
#import <OpenGL/CGLIOSurface.h>
#import <OpenGL/CGLRenderers.h>
#import <CoreVideo/CoreVideo.h>
#include <stdexcept>
extern "C" {
#include <libavutil/hwcontext.h>
}
namespace openshot {
namespace {
// Qt shares the texture units with native painting. Restore both targets used
// by Qt and the IOSurface bridge, including when importing or drawing fails.
class TextureBindingGuard {
    QOpenGLFunctions* gl;
    GLint active = GL_TEXTURE0, texture = 0, rectangle = 0;
public:
    explicit TextureBindingGuard(QOpenGLFunctions* functions) : gl(functions) {
        gl->glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
        gl->glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &rectangle);
    }
    ~TextureBindingGuard() {
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glBindTexture(GL_TEXTURE_2D, texture);
        gl->glBindTexture(GL_TEXTURE_RECTANGLE, rectangle);
        gl->glActiveTexture(active);
    }
};
bool SameDevice(CGLContextObj context, uint64_t registry) {
    if (!context || !registry) return false;
    GLint current = 0;
    if (CGLGetParameter(context, kCGLCPCurrentRendererID, &current) != kCGLNoError) return false;
    CGLRendererInfoObj info = nullptr;
    GLint count = 0;
    if (CGLQueryRendererInfo(0xffffffffu, &info, &count) != kCGLNoError) return false;
    bool matched = false;
    for (GLint i = 0; i < count; ++i) {
        GLint renderer = 0, low = 0, high = 0;
        CGLDescribeRenderer(info, i, kCGLRPRendererID, &renderer);
        if ((renderer & kCGLRendererIDMatchingMask) != (current & kCGLRendererIDMatchingMask)) continue;
        if (CGLDescribeRenderer(info, i, kCGLRPRegistryIDLow, &low) == kCGLNoError &&
            CGLDescribeRenderer(info, i, kCGLRPRegistryIDHigh, &high) == kCGLNoError)
            matched |= ((uint64_t(uint32_t(high)) << 32) | uint32_t(low)) == registry;
    }
    CGLDestroyRendererInfo(info);
    return matched;
}
}
struct VulkanOpenGLPresenter::Impl : QObject, FramePresenter {
    bool checker_enabled = false;
    float checker_size = 16.0f;

    QPointer<QWidget> widget;
    std::shared_ptr<Frame> frame;
    std::shared_ptr<const VulkanFrameImage> display_surface;
    bool fallback_delivered = false;
    uint64_t frame_generation = 0;
    uint64_t native_draws = 0, fallback_frames = 0;
    std::string last_failure;
    bool unavailable(const std::string& reason) { last_failure = reason; return false; }
    explicit Impl(QWidget* value) : widget(value) {
        value->setProperty("openshot_gpu_presenter", QVariant::fromValue(static_cast<QObject*>(this)));
    }
    ~Impl() override { if (widget) widget->setProperty("openshot_gpu_presenter", QVariant()); }
    void fallback() {
        if (!fallback_delivered && frame && widget) {
            fallback_delivered = true; ++fallback_frames; display_surface.reset();
            // A dead GPU cannot provide CPU pixels. The next rendered frame
            // will use the CPU path instead of reading this stale surface.
            if (VulkanDeviceLost() && frame->GetDeferredImage()) return;
            try {
                const QImage image = *frame->GetImage();
                const auto generation = frame_generation;
                QMetaObject::invokeMethod(this, [this, generation, image]() {
                    if (generation != frame_generation || !widget) return;
                    QMetaObject::invokeMethod(widget, "present", Qt::DirectConnection, Q_ARG(QImage, image));
                }, Qt::QueuedConnection);
            } catch (const std::exception& error) {
                last_failure = std::string("GPU preview fallback could not read the frame: ") + error.what();
                Logger::Instance()->Log(last_failure, Logger::LevelWarning);
            }
        }
    }
    void PresentFrame(const std::shared_ptr<Frame>& value) override {
        ++frame_generation;
        frame = value; display_surface.reset(); fallback_delivered = false;
        if (frame && !frame->GetDeferredImage()) {
            last_failure = "Frame is CPU-backed (decode, rendering, or an effect required CPU pixels)";
            fallback();
        }
        if (widget) {
            if (frame && frame->GetDeferredImage() && widget->metaObject()->indexOfMethod("gpu_presented(int)") >= 0)
                QMetaObject::invokeMethod(widget, "gpu_presented", Qt::DirectConnection,
                    Q_ARG(int, static_cast<int>(frame->number)));
            widget->update();
        }
    }
    bool draw(int x, int y, int width, int height) {
        if (qEnvironmentVariable("OPENSHOT_PRESENTATION_BACKEND") == "cpu")
            return unavailable("OPENSHOT_PRESENTATION_BACKEND=cpu (Vulkan processing remains enabled)");
        auto* context = QOpenGLContext::currentContext();
        auto cgl = CGLGetCurrentContext();
        if (!context || !cgl) return unavailable("No current Qt/CGL OpenGL context");
        if (!frame || !widget) return unavailable("No video frame or preview widget");
        if (fallback_delivered) return false;
        if (VulkanDeviceLost())
            return unavailable("GPU device lost (driver reset or GPU timeout); the CPU is used for the rest of this session");
        auto surface = display_surface ? display_surface : std::dynamic_pointer_cast<const VulkanFrameImage>(frame->GetDeferredImage());
        if (!surface) return unavailable("Frame cannot be presented as a shared Mac Vulkan surface");
        auto* fc = reinterpret_cast<const AVHWFramesContext*>(surface->GetFrame()->hw_frames_ctx->data);
        if (fc->sw_format != AV_PIX_FMT_RGBA || !IsMacVulkanFrame(surface->GetFrame())) {
            surface = std::dynamic_pointer_cast<const VulkanFrameImage>(RenderVulkanImage(
                surface, nullptr, surface->GetWidth(), surface->GetHeight(), QTransform(), 1.0, Qt::black));
            if (!surface) return unavailable("Frame cannot be presented as a shared Mac Vulkan surface");
        }
        const AVFrame* source = surface->GetFrame();
        auto pixel = static_cast<CVPixelBufferRef>(MacVulkanPixelBuffer(source));
        if (!pixel) return unavailable("Vulkan frame has no shared Core Video pixel buffer");
        if (!SameDevice(cgl, MacVulkanDeviceRegistryID(source)))
            return unavailable("Qt/OpenGL and Vulkan/Metal selected different GPUs");
        display_surface = surface;
        WaitMacVulkanFrame(source);
        auto io = CVPixelBufferGetIOSurface(pixel);
        if (!io) return unavailable("Core Video pixel buffer has no IOSurface");
        auto* gl = context->functions();
        auto* extra = context->extraFunctions();
        TextureBindingGuard textureBinding(gl);
        const bool core = context->format().profile() == QSurfaceFormat::CoreProfile;
        QOpenGLShaderProgram program;
        const char* vertex = core ?
            "#version 150\nin vec2 vertex;out vec2 uv;void main(){uv=vec2((vertex.x+1.0)*0.5,(1.0-vertex.y)*0.5);gl_Position=vec4(vertex,0,1);}" :
            "#version 120\nattribute vec2 vertex;varying vec2 uv;void main(){uv=vec2((vertex.x+1.0)*0.5,(1.0-vertex.y)*0.5);gl_Position=vec4(vertex,0,1);}";
        // CGL's supported 32-bit IOSurface view is BGRA. Our compositor stores
        // RGBA bytes, so undo the view's red/blue interpretation in the sampler.
        const std::string fragment = std::string(core ?
            "#version 150\nuniform sampler2DRect video;uniform vec2 size;in vec2 uv;out vec4 color;\n" :
            "#version 120\n#extension GL_ARB_texture_rectangle : enable\nuniform sampler2DRect video;uniform vec2 size;varying vec2 uv;\n") +
            PreviewCheckerboardShader() + (core ?
            "void main(){color=preview_checkerboard(texture(video,uv*size).bgra);}" :
            "void main(){gl_FragColor=preview_checkerboard(texture2DRect(video,uv*size).bgra);}");
        if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertex) ||
            !program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragment.c_str()) || !program.link())
            throw std::runtime_error(program.log().toStdString());
        GLuint texture = 0, buffer = 0, vao = 0;
        GLint oldViewport[4], oldVao = 0;
        gl->glGetIntegerv(GL_VIEWPORT, oldViewport);
        if (core) gl->glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &oldVao);
        auto cleanup = [&]() {
            if (buffer) gl->glDeleteBuffers(1, &buffer);
            if (vao) { extra->glBindVertexArray(oldVao); extra->glDeleteVertexArrays(1, &vao); }
            if (texture) gl->glDeleteTextures(1, &texture);
            gl->glViewport(oldViewport[0], oldViewport[1], oldViewport[2], oldViewport[3]);
        };
        try {
            gl->glActiveTexture(GL_TEXTURE0);
            gl->glGenTextures(1, &texture);
            gl->glBindTexture(GL_TEXTURE_RECTANGLE, texture);
            const auto imported = CGLTexImageIOSurface2D(cgl, GL_TEXTURE_RECTANGLE, GL_RGBA8,
                source->width, source->height, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, io, 0);
            if (imported != kCGLNoError) throw std::runtime_error("CGL shared IOSurface import failed");
            gl->glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl->glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl->glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl->glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            if (core) { extra->glGenVertexArrays(1, &vao); extra->glBindVertexArray(vao); }
            const float vertices[] = {-1,-1, 1,-1, -1,1, 1,1};
            gl->glGenBuffers(1, &buffer); gl->glBindBuffer(GL_ARRAY_BUFFER, buffer);
            gl->glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
            if (!program.bind()) throw std::runtime_error("Bind Mac presentation shader");
            program.setUniformValue("video", 0);
            program.setUniformValue("checker_enabled", checker_enabled);
            program.setUniformValue("checker_size", checker_size);
            program.setUniformValue("checker_origin", QVector2D(x, y + height));
            program.setUniformValue("size", QVector2D(source->width, source->height));
            const int attribute = program.attributeLocation("vertex");
            program.enableAttributeArray(attribute); program.setAttributeBuffer(attribute, GL_FLOAT, 0, 2);
            gl->glViewport(x, y, width, height);
            gl->glDisable(GL_DEPTH_TEST); gl->glDisable(GL_SCISSOR_TEST);
            gl->glDisable(GL_STENCIL_TEST); gl->glDisable(GL_BLEND);
            gl->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            // The next renderer may reuse the retained surface after PresentFrame.
            // Complete GL sampling before releasing our reference to that IOSurface.
            gl->glFinish();
            const auto error = gl->glGetError();
            program.disableAttributeArray(attribute); program.release();
            gl->glBindBuffer(GL_ARRAY_BUFFER, 0);
            if (error != GL_NO_ERROR) throw std::runtime_error("Mac shared-texture presentation failed");
            cleanup();
            return true;
        } catch (...) { cleanup(); throw; }
    }
};
VulkanOpenGLPresenter::VulkanOpenGLPresenter(uintptr_t widget) : impl(new Impl(reinterpret_cast<QWidget*>(widget))) {}
VulkanOpenGLPresenter::~VulkanOpenGLPresenter() = default;
void VulkanOpenGLPresenter::SetCheckerboard(bool enabled, float square_size) {
    impl->checker_enabled = enabled;
    impl->checker_size = square_size > 0.0f ? square_size : 16.0f;
}

bool VulkanOpenGLPresenter::Draw(int x, int y, int width, int height) {
    if (width <= 0 || height <= 0)
        return impl->unavailable("Preview has no drawable area during a dock layout change");
    try { if (impl->draw(x,y,width,height)) { impl->last_failure.clear(); ++impl->native_draws; return true; } }
    catch (const std::exception& error) { impl->last_failure = error.what(); qWarning() << "Mac Vulkan presentation fallback:" << error.what(); }
    impl->fallback(); return false;
}
int VulkanOpenGLPresenter::Width() const { return impl->frame ? impl->frame->GetWidth() : 0; }
int VulkanOpenGLPresenter::Height() const { return impl->frame ? impl->frame->GetHeight() : 0; }
void VulkanOpenGLPresenter::Clear() { ++impl->frame_generation; impl->frame.reset(); impl->display_surface.reset(); }
uint64_t VulkanOpenGLPresenter::NativeDraws() const { return impl->native_draws; }
uint64_t VulkanOpenGLPresenter::FallbackFrames() const { return impl->fallback_frames; }
std::string VulkanOpenGLPresenter::FallbackReason() const { return impl->last_failure; }
void VulkanOpenGLPresenter::Present(std::shared_ptr<Frame> frame) {
    if (QThread::currentThread() == impl->thread()) impl->PresentFrame(frame);
    else QMetaObject::invokeMethod(impl.get(), [receiver=impl.get(), frame]() { receiver->PresentFrame(frame); }, Qt::QueuedConnection);
}
}
