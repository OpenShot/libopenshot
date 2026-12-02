#include "Qt/PreviewCheckerboard.h"
#include <QOffscreenSurface>
#include <QOpenGLFramebufferObject>
#include <QOpenGLShaderProgram>
#include <QOpenGLBuffer>
#include <QOpenGLVertexArrayObject>
#include <QVector2D>
#include <QVector4D>
#include <cmath>
// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "openshot_catch.h"
#include "Frame.h"
#include "Clip.h"
#include "Timeline.h"
#include "FFmpegReader.h"
#include "effects/Caption.h"
#include "VulkanFrameImage.h"
#include "VulkanCompositor.h"
#include "GpuDevices.h"
#include "Qt/VideoRenderer.h"
#include "Qt/VulkanOpenGLPresenter.h"
#include "Qt/VulkanPresentationSupport.h"
#include <QApplication>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLExtraFunctions>
#include <QOpenGLWidget>
#include <QPainter>
#include <QThread>
#include <QDebug>
#include <QDockWidget>
#include <QMainWindow>
#include <QPointer>
#include <QMenu>
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
}
namespace {
class Preview : public QOpenGLWidget {
    Q_OBJECT
public:
    openshot::VulkanOpenGLPresenter presenter{reinterpret_cast<uintptr_t>(this)};
    bool nativeDraw = false;
    bool textureStatePreserved = false;
    bool unpackStatePreserved = true;
    bool noGlErrors = true;
    int cpuDeliveries = 0;
    QImage cpuImage;
    bool checkComposition = false;
    bool compositionCompleted = true;
    GLsync compositionFence = nullptr;
public slots:
    void present(QImage image) {
        // Match VideoWidget::present, including clearing the retained GPU frame.
        presenter.Clear();
        cpuImage = image;
        ++cpuDeliveries;
        update();
    }
public:
    void initializeGL() override {
        auto* current = context();
        typedef const GLubyte* (APIENTRYP GetString)(GLenum);
        auto getString = reinterpret_cast<GetString>(current->getProcAddress("glGetString"));
        qWarning() << "Presentation test Qt context:" << qVersion() << current->format()
                   << "OpenGL ES:" << current->isOpenGLES()
                   << "glCreateProgram:" << bool(current->getProcAddress("glCreateProgram"));
        if (getString)
            qWarning() << "Presentation test GL:" << reinterpret_cast<const char*>(getString(GL_VENDOR))
                       << reinterpret_cast<const char*>(getString(GL_RENDERER))
                       << reinterpret_cast<const char*>(getString(GL_VERSION));
    }
    void paintGL() override {
        QPainter painter(this);
        painter.fillRect(rect(), Qt::blue);
        painter.beginNativePainting();
        // Qt also uploads textures for popup labels and screenshot overlays.
        // Native drawing must leave its texture binding intact.
        auto* gl = context()->functions();
        GLuint qtTextures[2] = {};
        gl->glGenTextures(2, qtTextures);
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glBindTexture(GL_TEXTURE_2D, qtTextures[0]);
#ifdef __APPLE__
        GLuint qtRectangle = 0;
        gl->glGenTextures(1, &qtRectangle);
        gl->glBindTexture(GL_TEXTURE_RECTANGLE, qtRectangle);
#endif
        gl->glActiveTexture(GL_TEXTURE1);
        gl->glBindTexture(GL_TEXTURE_2D, qtTextures[1]);
#ifndef __APPLE__
        // A different Qt/native painter may leave a PBO and pixel offsets set.
        // Exercise initial allocation and later uploads with that inherited state.
        GLuint qtUnpack = 0;
        gl->glGenBuffers(1, &qtUnpack);
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, qtUnpack);
        gl->glBufferData(GL_PIXEL_UNPACK_BUFFER, 16, nullptr, GL_STREAM_DRAW);
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, 256);
        gl->glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
        gl->glPixelStorei(GL_UNPACK_SKIP_PIXELS, 1);
#endif
        nativeDraw = presenter.Draw(0, 0, width() * devicePixelRatioF(), height() * devicePixelRatioF());
        noGlErrors = gl->glGetError() == GL_NO_ERROR;
#ifndef __APPLE__
        GLint unpack = 0, alignment = 0, rowLength = 0, skipRows = 0, skipPixels = 0;
        gl->glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack);
        gl->glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        gl->glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rowLength);
        gl->glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skipRows);
        gl->glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skipPixels);
        unpackStatePreserved = unpack == GLint(qtUnpack) && alignment == 8 && rowLength == 256 &&
                               skipRows == 1 && skipPixels == 1;
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        gl->glDeleteBuffers(1, &qtUnpack);
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        gl->glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        gl->glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
#endif
        GLint active = 0, binding = 0, otherBinding = 0;
        gl->glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        gl->glActiveTexture(GL_TEXTURE1);
        gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &otherBinding);
        gl->glBindTexture(GL_TEXTURE_2D, 0);
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
        textureStatePreserved = binding == GLint(qtTextures[0]) && active == GL_TEXTURE1 &&
                                otherBinding == GLint(qtTextures[1]);
#ifdef __APPLE__
        GLint rectangle = 0;
        gl->glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &rectangle);
        textureStatePreserved = textureStatePreserved && rectangle == GLint(qtRectangle);
        gl->glBindTexture(GL_TEXTURE_RECTANGLE, 0);
        gl->glDeleteTextures(1, &qtRectangle);
#endif
        gl->glBindTexture(GL_TEXTURE_2D, 0);
        gl->glDeleteTextures(2, qtTextures);
        painter.endNativePainting();
        if (!nativeDraw && !cpuImage.isNull()) painter.drawImage(rect(), cpuImage);
        painter.fillRect(QRect(0, 0, 20, 20), Qt::green);
        if (checkComposition) {
            painter.end();
            auto* extra = context()->extraFunctions();
            if (compositionFence) extra->glDeleteSync(compositionFence);
            compositionFence = extra->glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        }
    }
};
struct Frames {
    AVBufferRef* device = nullptr;
    AVBufferRef* pool = nullptr;
    AVFrame* cpu = av_frame_alloc();
    AVFrame* gpu = av_frame_alloc();
    ~Frames() {
        av_frame_free(&cpu);
        av_frame_free(&gpu);
        av_buffer_unref(&pool);
        av_buffer_unref(&device);
    }
};
}

namespace {
void CheckDockLifecycle(bool sharedContexts, const char* expectedFailure = nullptr, bool cpuTransitions = false,
                        bool uiTransitions = false) {
    if (!openshot::VulkanRenderingEnabled()) {
        WARN("Skipping Vulkan test: CPU mode, or no Vulkan library");
        return;
    }
    const auto platform = qgetenv("QT_QPA_PLATFORM");
    if (platform == "offscreen" || platform == "minimal") {
        WARN("Skipping Vulkan test: presentation needs a native OpenGL display");
        return;
    }
#ifdef __linux__
    if (!qEnvironmentVariableIsSet("DISPLAY") && !qEnvironmentVariableIsSet("WAYLAND_DISPLAY")) {
        WARN("Skipping Vulkan test: presentation needs a display with OpenGL");
        return;
    }
#endif
    Frames data;
    if (openshot::CreateSharedVulkanDevice(&data.device) < 0) {
        WARN("Skipping Vulkan test: no Vulkan device is available");
        return;
    }
#ifdef _WIN32
    if (!qEnvironmentVariableIsSet("QT_OPENGL")) qputenv("QT_OPENGL", "desktop");
#endif
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts, sharedContexts);
    int argc = 1;
    char name[] = "vulkan-dock-lifecycle";
    char* argv[] = {name, nullptr};
    QApplication app(argc, argv);
    QMainWindow window;
    QDockWidget dock("Video Preview", &window);
    dock.setObjectName("preview");
    Preview preview;
    preview.checkComposition = uiTransitions;
    QDockWidget otherDock("Other", &window);
    otherDock.setObjectName("other");
    if (uiTransitions) {
        otherDock.setWidget(new QWidget);
        window.addDockWidget(Qt::BottomDockWidgetArea, &otherDock);
    } else otherDock.hide();
    dock.setWidget(&preview);
    window.addDockWidget(Qt::TopDockWidgetArea, &dock);
    window.resize(400, 300);
    window.show();
    QCoreApplication::processEvents();
    auto* context = preview.context();
    if (!context
#ifdef _WIN32
        || !context->hasExtension("GL_EXT_memory_object_win32") || !context->hasExtension("GL_EXT_semaphore_win32")
#elif !defined(__APPLE__)
        || !context->hasExtension("GL_EXT_memory_object_fd") || !context->hasExtension("GL_EXT_semaphore_fd")
#endif
    ) {
        WARN("Skipping Vulkan test: OpenGL lacks Vulkan memory/semaphore interop");
        return;
    }
    const auto readbacks = openshot::VulkanFrameReadbackCount();
    int compositions = 0;
    QObject::connect(&preview, &QOpenGLWidget::aboutToCompose, [&]() {
        ++compositions;
        // The presenter's earlier-connected slot must finish the producer
        // context before Qt starts composition. Query without waiting here.
        if (uiTransitions && preview.nativeDraw && preview.compositionFence) {
            auto* current = QOpenGLContext::currentContext();
            if (!current || (current != preview.context() && !QOpenGLContext::areSharing(current, preview.context()))) {
                preview.compositionCompleted = false;
                return;
            }
            GLint status = GL_UNSIGNALED;
            current->extraFunctions()->glGetSynciv(
                preview.compositionFence, GL_SYNC_STATUS, 1, nullptr, &status);
            preview.compositionCompleted = preview.compositionCompleted && status == GL_SIGNALED;
        }
    });
    for (int i = 0; i < 12; ++i) {
        INFO("dock cycle=" << i << "; shared contexts=" << sharedContexts);
        // Replacing the source size also replaces the imported presentation
        // buffer while the previous frame's GL work may still be in flight.
        QImage artwork(64 + (i % 2) * 32, 64, QImage::Format_RGBA8888_Premultiplied);
        artwork.fill(Qt::red);
        auto frame = std::make_shared<openshot::Frame>();
        frame->AddDeferredImage(openshot::UploadVulkanImage(artwork));
        REQUIRE(frame->GetDeferredImage());
        if (cpuTransitions) {
            auto cpuFrame = std::make_shared<openshot::Frame>(i + 1, 64, 64, "#00ff00");
            const int clearedDeliveries = preview.cpuDeliveries;
            preview.presenter.Present(cpuFrame);
            preview.presenter.Clear();
            QCoreApplication::processEvents();
            CHECK(preview.cpuDeliveries == clearedDeliveries);
            CHECK(preview.presenter.Width() == 0);
            preview.presenter.Present(cpuFrame);
            // Deliver a newer GPU frame before the queued CPU callback runs.
            preview.presenter.Present(frame);
            const int delivered = preview.cpuDeliveries;
            QCoreApplication::processEvents();
            CHECK(preview.cpuDeliveries == delivered);
            CHECK(preview.presenter.Width() == artwork.width());
        }
        preview.presenter.Present(frame);
        preview.grabFramebuffer();
        CHECK(preview.unpackStatePreserved);
        CHECK(preview.noGlErrors);
        if (expectedFailure) {
            CHECK_FALSE(preview.nativeDraw);
            CHECK(preview.presenter.NativeDraws() == 0);
            CHECK(preview.presenter.FallbackFrames() == 1);
            CHECK(preview.presenter.FallbackReason().find(expectedFailure) != std::string::npos);
            CHECK(openshot::VulkanFrameReadbackCount() > readbacks);
            auto fallback = frame->GetImage();
            REQUIRE_FALSE(fallback->isNull());
            CHECK(fallback->pixelColor(fallback->width() / 2, fallback->height() / 2) == QColor(Qt::red));
            // A second paint must not retry a broken handoff or block forever.
            preview.grabFramebuffer();
            CHECK_FALSE(preview.nativeDraw);
            CHECK(preview.presenter.FallbackFrames() == 1);
            CHECK(preview.unpackStatePreserved);
            return;
        }
        REQUIRE(preview.nativeDraw);
        if (uiTransitions) {
            const auto savedLayout = window.saveState();
            // Keep the same paused frame while exercising top-level composition,
            // which grabFramebuffer alone does not cover.
            window.tabifyDockWidget(&dock, &otherDock);
            otherDock.raise();
            QCoreApplication::processEvents();
            dock.raise();
            QCoreApplication::processEvents();
            QMenu menu(&window);
            menu.addAction("Preview menu");
            menu.popup(window.mapToGlobal(QPoint(30, 30)));
            QCoreApplication::processEvents();
            menu.hide();
            window.hide();
            QCoreApplication::processEvents();
            window.show();
            window.activateWindow();
            REQUIRE(window.restoreState(savedLayout));
            window.repaint();
            QCoreApplication::processEvents();
            auto pausedImage = preview.grabFramebuffer();
            REQUIRE(preview.nativeDraw);
            CHECK(preview.noGlErrors);
            CHECK(pausedImage.pixelColor(pausedImage.width() / 2, pausedImage.height() / 2) == QColor(Qt::red));
            continue;
        }
        QPointer<QOpenGLContext> dockedContext = preview.context();
        dock.setFloating(true);
        QCoreApplication::processEvents();
        if (sharedContexts)
            CHECK(preview.context() == dockedContext);
        else
            CHECK(dockedContext.isNull());
        preview.grabFramebuffer();
        REQUIRE(preview.nativeDraw);
        preview.setFixedHeight(0);
        QCoreApplication::processEvents();
        CHECK_FALSE(preview.presenter.Draw(0, 0, 100, 0));
        dock.setFloating(false);
        preview.setMinimumHeight(0);
        preview.setMaximumHeight(QWIDGETSIZE_MAX);
        window.resize(400 + i * 2, 300 + i * 2);
        QCoreApplication::processEvents();
        auto image = preview.grabFramebuffer();
        INFO(preview.presenter.FallbackReason());
        REQUIRE(preview.nativeDraw);
        REQUIRE_FALSE(image.isNull());
        CHECK(preview.unpackStatePreserved);
        CHECK(preview.noGlErrors);
        CHECK(image.pixelColor(image.width() / 2, image.height() / 2) == QColor(Qt::red));
        if (cpuTransitions) {
            auto cpuFrame = std::make_shared<openshot::Frame>(i + 1, 64, 64, "#00ff00");
            const int delivered = preview.cpuDeliveries;
            preview.presenter.Present(cpuFrame);
            QCoreApplication::processEvents();
            CHECK(preview.cpuDeliveries == delivered + 1);
            image = preview.grabFramebuffer();
            CHECK_FALSE(preview.nativeDraw);
            CHECK(image.pixelColor(image.width() / 2, image.height() / 2) == QColor(Qt::green));
            // Exposure/focus changes while Qt draws a CPU image in its GL widget.
            window.hide();
            QCoreApplication::processEvents();
            window.show();
            window.activateWindow();
            QCoreApplication::processEvents();
            preview.presenter.Present(frame);
            image = preview.grabFramebuffer();
            REQUIRE(preview.nativeDraw);
            CHECK(image.pixelColor(image.width() / 2, image.height() / 2) == QColor(Qt::red));
        }
    }
    CHECK(openshot::VulkanFrameReadbackCount() == readbacks);
    if (uiTransitions) {
        CHECK(compositions > 0);
        CHECK(preview.compositionCompleted);
        preview.makeCurrent();
        if (preview.compositionFence) preview.context()->extraFunctions()->glDeleteSync(preview.compositionFence);
        preview.compositionFence = nullptr;
        preview.doneCurrent();
    }
}
}

TEST_CASE("Vulkan preview survives floating and collapsed docks with shared contexts", "[vulkan][presentation][dock-lifecycle]") {
    CheckDockLifecycle(true);
}

TEST_CASE("Vulkan preview survives dock context replacement", "[vulkan][presentation][dock-lifecycle]") {
    CheckDockLifecycle(false);
}

#ifndef __APPLE__
// The external Vulkan/OpenGL handoff is used on Windows/Linux. macOS uses
// the separate Metal/IOSurface presenter and does not install this boundary.
TEST_CASE("Vulkan preview survives paused tab, menu and window composition changes", "[vulkan][presentation][dock-lifecycle]") {
    CheckDockLifecycle(true, nullptr, false, true);
}
#endif

TEST_CASE("Vulkan preview discards stale CPU callbacks and survives fallback exposure changes", "[vulkan][presentation][dock-lifecycle]") {
    CheckDockLifecycle(true, nullptr, true);
}

TEST_CASE("Vulkan preview CPU fallback owns readback pixels at laptop preview sizes", "[vulkan][presentation][fallback]") {
    if (!openshot::VulkanRenderingEnabled()) {
        WARN("Skipping Vulkan test: CPU mode, or no Vulkan library");
        return;
    }
    const auto platform = qgetenv("QT_QPA_PLATFORM");
    if (platform == "offscreen" || platform == "minimal") {
        WARN("Skipping Vulkan test: presentation needs a native OpenGL display");
        return;
    }
#ifdef __linux__
    if (!qEnvironmentVariableIsSet("DISPLAY") && !qEnvironmentVariableIsSet("WAYLAND_DISPLAY")) {
        WARN("Skipping Vulkan test: presentation needs a display with OpenGL");
        return;
    }
#endif
    Frames data;
    if (openshot::CreateSharedVulkanDevice(&data.device) < 0) {
        WARN("Skipping Vulkan test: no Vulkan device is available");
        return;
    }
    struct CpuDisplay {
        bool wasSet = qEnvironmentVariableIsSet("OPENSHOT_PRESENTATION_BACKEND");
        QByteArray previous = qgetenv("OPENSHOT_PRESENTATION_BACKEND");
        CpuDisplay() { qputenv("OPENSHOT_PRESENTATION_BACKEND", "cpu"); }
        ~CpuDisplay() {
            if (wasSet) qputenv("OPENSHOT_PRESENTATION_BACKEND", previous);
            else qunsetenv("OPENSHOT_PRESENTATION_BACKEND");
        }
    } cpuDisplay;
    int argc = 1;
    char name[] = "vulkan-cpu-fallback";
    char* argv[] = {name, nullptr};
    QApplication app(argc, argv);
    QMainWindow window;
    Preview preview;
    window.setCentralWidget(&preview);
    window.resize(400, 300);
    window.show();
    QCoreApplication::processEvents();
    REQUIRE(preview.context());
    const auto readbacks = openshot::VulkanFrameReadbackCount();
    int deliveries = preview.cpuDeliveries;
    for (const auto& size : {QSize(228, 128), QSize(372, 208), QSize(229, 129), QSize(836, 468)}) {
        for (bool premultiplied : {false, true}) {
            INFO("readback=" << size.width() << "x" << size.height() << "; premultiplied=" << premultiplied);
            QImage artwork(size, QImage::Format_RGBA8888_Premultiplied);
            artwork.fill(Qt::red);
            artwork.setPixelColor(size.width() - 1, size.height() - 1, Qt::cyan);
            auto source = std::dynamic_pointer_cast<const openshot::VulkanFrameImage>(openshot::UploadVulkanImage(artwork));
            REQUIRE(source);
            auto frame = std::make_shared<openshot::Frame>();
            frame->AddDeferredImage(std::make_shared<openshot::VulkanFrameImage>(source->GetFrame(), premultiplied));
            source.reset();
            openshot::ReleaseVulkanUploads();
            artwork = QImage();
            preview.presenter.Present(frame);
            preview.grabFramebuffer();
            CHECK_FALSE(preview.nativeDraw);
            CHECK(preview.presenter.FallbackReason().find("OPENSHOT_PRESENTATION_BACKEND=cpu") != std::string::npos);
            // GetImage must own the converted pixels after the Vulkan surface
            // and the original Frame are released before queued UI delivery.
            CHECK_FALSE(frame->GetDeferredImage());
            frame.reset();
            QCoreApplication::processEvents();
            REQUIRE(preview.cpuDeliveries == ++deliveries);
            REQUIRE(preview.cpuImage.size() == size);
            CHECK(preview.cpuImage.pixelColor(size.width() / 2, size.height() / 2) == QColor(Qt::red));
            CHECK(preview.cpuImage.pixelColor(size.width() - 1, size.height() - 1) == QColor(Qt::cyan));
            window.hide();
            QCoreApplication::processEvents();
            window.show();
            window.activateWindow();
            QCoreApplication::processEvents();
            const auto painted = preview.grabFramebuffer();
            REQUIRE_FALSE(painted.isNull());
            CHECK(painted.pixelColor(painted.width() / 2, painted.height() / 2) == QColor(Qt::red));
            CHECK(preview.noGlErrors);
        }
    }
    CHECK(preview.presenter.NativeDraws() == 0);
    CHECK(openshot::VulkanFrameReadbackCount() == readbacks + 8);
}

TEST_CASE("Vulkan presentation validates external export capabilities", "[vulkan][presentation]") {
    VkExternalBufferProperties buffer{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    buffer.externalMemoryProperties.externalMemoryFeatures = VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
    buffer.externalMemoryProperties.compatibleHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkExternalSemaphoreProperties semaphore{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    semaphore.externalSemaphoreFeatures = VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;
    semaphore.compatibleHandleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    const auto validate = [&]() {
        return openshot::presentation::CheckExports(buffer, semaphore,
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT);
    };
    SECTION("exportable compatible resources need no dedicated allocation") {
        CHECK_FALSE(validate());
    }
    SECTION("dedicated-only export is honored") {
        buffer.externalMemoryProperties.externalMemoryFeatures |= VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT;
        CHECK(validate());
    }
    SECTION("import-only memory cannot be exported") {
        buffer.externalMemoryProperties.externalMemoryFeatures = VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
        CHECK_THROWS_AS(validate(), std::runtime_error);
    }
    SECTION("incompatible memory handle is rejected") {
        buffer.externalMemoryProperties.compatibleHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        CHECK_THROWS_AS(validate(), std::runtime_error);
    }
    SECTION("import-only semaphore cannot be exported") {
        semaphore.externalSemaphoreFeatures = VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
        CHECK_THROWS_AS(validate(), std::runtime_error);
    }
    SECTION("incompatible semaphore handle is rejected") {
        semaphore.compatibleHandleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        CHECK_THROWS_AS(validate(), std::runtime_error);
    }
}

#ifndef __APPLE__
TEST_CASE("Vulkan preview falls back after an OpenGL import error", "[vulkan][presentation][handoff-failure]") {
    qputenv("OPENSHOT_PRESENTATION_TEST", "import-error");
    CheckDockLifecycle(true, "import memory");
    qunsetenv("OPENSHOT_PRESENTATION_TEST");
}

TEST_CASE("Vulkan preview falls back after an OpenGL wait error", "[vulkan][presentation][handoff-failure]") {
    qputenv("OPENSHOT_PRESENTATION_TEST", "wait-error");
    CheckDockLifecycle(true, "Wait for Vulkan presentation semaphore");
    qunsetenv("OPENSHOT_PRESENTATION_TEST");
}

TEST_CASE("Vulkan preview falls back after an OpenGL upload error", "[vulkan][presentation][handoff-failure]") {
    qputenv("OPENSHOT_PRESENTATION_TEST", "upload-error");
    CheckDockLifecycle(true, "Upload presentation texture");
    qunsetenv("OPENSHOT_PRESENTATION_TEST");
}

TEST_CASE("Vulkan preview falls back after an OpenGL signal error", "[vulkan][presentation][handoff-failure]") {
    qputenv("OPENSHOT_PRESENTATION_TEST", "signal-error");
    CheckDockLifecycle(true, "Signal OpenGL presentation semaphore");
    qunsetenv("OPENSHOT_PRESENTATION_TEST");
}
#endif

TEST_CASE("Vulkan presentation keeps image on GPU and preserves Qt overlays", "[vulkan][presentation]") {
    // CTest reports "Skipping Vulkan test:" as skipped; see tests/CMakeLists.txt.
    if (!openshot::VulkanRenderingEnabled()) {
        WARN("Skipping Vulkan test: CPU mode, or no Vulkan library");
        return;
    }
    const QByteArray platform = qgetenv("QT_QPA_PLATFORM");
#ifdef __linux__
    if ((platform.isEmpty() || platform.startsWith("xcb")) && !qEnvironmentVariableIsSet("DISPLAY") &&
        !qEnvironmentVariableIsSet("WAYLAND_DISPLAY")) {
        WARN("Skipping Vulkan test: presentation needs a display with OpenGL");
        return;
    }
#endif
    if (platform == "offscreen" || platform == "minimal") {
        WARN("Skipping Vulkan test: presentation needs a native OpenGL display");
        return;
    }
    Frames data;
    if (openshot::CreateSharedVulkanDevice(&data.device) < 0) {
        WARN("Skipping Vulkan test: no Vulkan device is available");
        return;
    }
    int argc = 1;
    char name[] = "vulkan-presentation";
    char* argv[] = {name, nullptr};
#ifdef _WIN32
    // Match the editor: ANGLE/Direct3D cannot import Vulkan Win32 resources.
    if (!qEnvironmentVariableIsSet("QT_OPENGL"))
        qputenv("QT_OPENGL", "desktop");
#endif
    QApplication app(argc, argv);
    data.pool = av_hwframe_ctx_alloc(data.device);
    REQUIRE(data.pool);
    auto pool = reinterpret_cast<AVHWFramesContext*>(data.pool->data);
    pool->format = AV_PIX_FMT_VULKAN;
    pool->sw_format = AV_PIX_FMT_RGBA;
    pool->width = pool->height = 64;
    REQUIRE(av_hwframe_ctx_init(data.pool) >= 0);
    REQUIRE(av_hwframe_get_buffer(data.pool, data.gpu, 0) >= 0);
    data.cpu->format = AV_PIX_FMT_RGBA;
    data.cpu->width = data.cpu->height = 64;
    REQUIRE(av_frame_get_buffer(data.cpu, 32) >= 0);
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            auto p = data.cpu->data[0] + y * data.cpu->linesize[0] + x * 4;
            p[0] = y < 32 ? 255 : 0; p[1] = 0; p[2] = y < 32 ? 0 : 255; p[3] = 255;
        }
    }
    REQUIRE(av_hwframe_transfer_data(data.gpu, data.cpu, 0) >= 0);
    auto frame = std::make_shared<openshot::Frame>();
    frame->AddDeferredImage(std::make_shared<openshot::VulkanFrameImage>(data.gpu, true));
    Preview widget;
    widget.resize(128, 128);
    VideoRenderer renderer;
    renderer.OverrideWidget(reinterpret_cast<uintptr_t>(&widget));
    widget.show();
    QCoreApplication::processEvents();
    auto* context = widget.context();
    if (!context
#ifdef _WIN32
        || !context->hasExtension("GL_EXT_memory_object_win32") || !context->hasExtension("GL_EXT_semaphore_win32")
#elif !defined(__APPLE__)
        || !context->hasExtension("GL_EXT_memory_object_fd") || !context->hasExtension("GL_EXT_semaphore_fd")
#endif
    ) {
        WARN("Skipping Vulkan test: OpenGL lacks Vulkan memory/semaphore interop");
        return;
    }
    const auto readbacks = openshot::VulkanFrameReadbackCount();
    renderer.paint(frame);
    for (int i = 0; i < 20; ++i) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
    QImage image;
    // Exercise both semaphore directions repeatedly; a single frame can hide
    // a race where Vulkan consumes its own release signal before GL waits.
    for (int i = 0; i < 64; ++i) {
        image = widget.grabFramebuffer();
        if (i == 0 && qEnvironmentVariableIsSet("OPENSHOT_PRESENTATION_CAPTURE"))
            image.save(qEnvironmentVariable("OPENSHOT_PRESENTATION_CAPTURE"));
        INFO("frame=" << i << " top=" << image.pixelColor(image.width()/2, image.height()/4).name().toStdString()
             << " bottom=" << image.pixelColor(image.width()/2, 3*image.height()/4).name().toStdString());
        REQUIRE(widget.nativeDraw);
        CHECK(widget.textureStatePreserved);
        REQUIRE(image.pixelColor(image.width()/2, image.height()/4) == QColor(Qt::red));
        REQUIRE(image.pixelColor(image.width()/2, 3*image.height()/4) == QColor(Qt::blue));
    }
    REQUIRE(widget.nativeDraw);
    CHECK(widget.textureStatePreserved);
    CHECK(widget.presenter.NativeDraws() >= 64);
    CHECK(widget.presenter.FallbackFrames() == 0);
    CHECK(widget.presenter.FallbackReason().empty());
    CHECK(openshot::VulkanFrameReadbackCount() == readbacks);
    REQUIRE(frame->GetDeferredImage());
    REQUIRE_FALSE(image.isNull());
    if (qEnvironmentVariableIsSet("OPENSHOT_PRESENTATION_CAPTURE"))
        image.save(qEnvironmentVariable("OPENSHOT_PRESENTATION_CAPTURE"));
    INFO("center=" << image.pixelColor(image.width()/2, image.height()/2).name().toStdString()
        << " overlay=" << image.pixelColor(5, 5).name().toStdString());
    CHECK(image.pixelColor(image.width()/2, image.height()/4) == QColor(Qt::red));
    CHECK(image.pixelColor(image.width()/2, 3*image.height()/4) == QColor(Qt::blue));
    CHECK(image.pixelColor(5, 5) == QColor(Qt::green));
    // CPU-origin artwork follows upload -> compositor -> native presentation.
    QImage artwork(64, 64, QImage::Format_RGBA8888_Premultiplied);
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x)
            artwork.setPixelColor(x, y, y < 32 ? Qt::red : Qt::blue);
    auto uploaded = openshot::UploadVulkanImage(artwork);
    frame->AddDeferredImage(openshot::RenderVulkanImage(uploaded, nullptr, 64, 64, QTransform(), 1.0, Qt::transparent));
    renderer.paint(frame);
    for (int i = 0; i < 20; ++i) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
    image = widget.grabFramebuffer();
    CHECK(widget.nativeDraw);
    CHECK(widget.presenter.FallbackFrames() == 0);
    CHECK(openshot::VulkanFrameReadbackCount() == readbacks);
    CHECK(image.pixelColor(image.width()/2, image.height()/4) == QColor(Qt::red));
    CHECK(image.pixelColor(image.width()/2, 3*image.height()/4) == QColor(Qt::blue));
    // A new frame size replaces the presenter's shared OpenGL image.
    QImage resized(96, 48, QImage::Format_RGBA8888_Premultiplied);
    for (int y = 0; y < resized.height(); ++y)
        for (int x = 0; x < resized.width(); ++x)
            resized.setPixelColor(x, y, y < resized.height() / 2 ? Qt::blue : Qt::red);
    frame->AddDeferredImage(openshot::RenderVulkanImage(openshot::UploadVulkanImage(resized), nullptr,
                                                        96, 48, QTransform(), 1.0, Qt::transparent));
    renderer.paint(frame);
    for (int i = 0; i < 20; ++i) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
    image = widget.grabFramebuffer();
    CHECK(widget.nativeDraw);
    CHECK(widget.presenter.FallbackFrames() == 0);
    CHECK(image.pixelColor(image.width()/2, image.height()/4) == QColor(Qt::blue));
    CHECK(image.pixelColor(image.width()/2, 3*image.height()/4) == QColor(Qt::red));
    // H.264 decode -> Caption -> timeline transform -> native presentation.
    // Cue changes, repeated cues, and empty frames must all retain GPU pixels.
    openshot::FFmpegReader reader(TEST_MEDIA_PATH "sintel_trailer-720p.mp4");
    openshot::Caption caption("00:00.000 --> 00:00.500\nVulkan caption");
    caption.top = openshot::Keyframe(0.3);
    openshot::Clip clip(&reader);
    clip.AddEffect(&caption);
    openshot::Timeline timeline(640, 360, openshot::Fraction(24, 1), 48000, 2, openshot::LAYOUT_STEREO);
    timeline.SetMaxSize(640, 360);
    timeline.AddClip(&clip);
    timeline.Open();
    for (int n : {2, 8, 9, 24}) {
        auto captioned = timeline.GetFrame(n);
        REQUIRE(captioned->GetDeferredImage());
        renderer.paint(captioned);
        QCoreApplication::processEvents();
        image = widget.grabFramebuffer();
        CHECK(widget.nativeDraw);
        CHECK(widget.presenter.FallbackFrames() == 0);
        CHECK(openshot::VulkanFrameReadbackCount() == readbacks);
        REQUIRE(captioned->GetDeferredImage());
    }
    CHECK(reader.HardwareDecodeSuccessful());
    timeline.Close();
    clip.RemoveEffect(&caption);

    // Recovery must not read pixels from a dead device or throw through paintGL.
    openshot::ReportVulkanResult(VK_ERROR_DEVICE_LOST);
    CHECK_NOTHROW(widget.presenter.Present(frame));
    CHECK_FALSE(widget.presenter.Draw(0, 0, 128, 128));
    CHECK(widget.presenter.FallbackReason().find("device lost") != std::string::npos);
    CHECK(openshot::VulkanFrameReadbackCount() == readbacks);
    widget.presenter.Clear();
    CHECK_FALSE(widget.presenter.Draw(0, 0, 128, 128));
    CHECK_FALSE(widget.presenter.FallbackReason().empty());
}

TEST_CASE("Preview checkerboard shader composites premultiplied alpha in one draw", "[preview][checkerboard]")
{
#ifdef __linux__
    // QApplication aborts before context.create() on display-less xcb runners.
    // Check before constructing Qt, as the other presentation tests do.
    if (!qEnvironmentVariableIsSet("DISPLAY") && !qEnvironmentVariableIsSet("WAYLAND_DISPLAY")) {
        WARN("Skipping Vulkan test: checkerboard needs a display with OpenGL");
        return;
    }
#endif
    int argc = 1;
    char name[] = "checkerboard-test";
    char* argv[] = {name, nullptr};
    std::unique_ptr<QApplication> application;
    if (!QApplication::instance())
        application.reset(new QApplication(argc, argv));
    QOpenGLContext context;
    if (!context.create()) {
        WARN("Skipping Vulkan test: checkerboard needs an OpenGL context");
        return;
    }
    QOffscreenSurface surface;
    surface.setFormat(context.format());
    surface.create();
    if (!surface.isValid() || !context.makeCurrent(&surface)) {
        WARN("Skipping Vulkan test: checkerboard needs a current OpenGL surface");
        return;
    }
    // Windows GDI Generic can create a context but only implements OpenGL
    // 1.1. Match the preview widget's minimum and check optional FBO support
    // before constructing shader or framebuffer resources.
    if (context.format().version() < qMakePair(2, 0) ||
        !QOpenGLShaderProgram::hasOpenGLShaderPrograms(&context) ||
        !QOpenGLFramebufferObject::hasOpenGLFramebufferObjects()) {
        WARN("Skipping Vulkan test: checkerboard needs OpenGL 2.0 shaders and framebuffer objects");
        return;
    }
    INFO("checkerboard OpenGL " << context.format().majorVersion() << "."
         << context.format().minorVersion() << ", OpenGL ES=" << context.isOpenGLES());
    QOpenGLFunctions* gl = context.functions();
    QOpenGLFramebufferObject target(64, 64);
    REQUIRE(target.bind());
    QOpenGLShaderProgram program;
    REQUIRE(program.addShaderFromSourceCode(QOpenGLShader::Vertex,
        "attribute vec2 vertex;void main(){gl_Position=vec4(vertex,0,1);}"));
    const std::string fragment = std::string("uniform vec4 pixel;\n") + openshot::PreviewCheckerboardShader() +
        "void main(){gl_FragColor=preview_checkerboard(pixel);}";
    REQUIRE(program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragment.c_str()));
    REQUIRE(program.link());
    REQUIRE(program.bind());
    QOpenGLVertexArrayObject vao;
    vao.create(); vao.bind();
    QOpenGLBuffer buffer(QOpenGLBuffer::VertexBuffer);
    REQUIRE(buffer.create());
    REQUIRE(buffer.bind());
    const float vertices[] = {-1,-1, 1,-1, -1,1, 1,1};
    buffer.allocate(vertices, sizeof(vertices));
    program.enableAttributeArray("vertex");
    program.setAttributeBuffer("vertex", GL_FLOAT, 0, 2);
    program.setUniformValue("checker_size", 16.0f);
    program.setUniformValue("checker_origin", QVector2D(0, 64));
    gl->glViewport(0, 0, 64, 64);
    gl->glDisable(GL_BLEND);
    for (bool enabled : {false, true}) {
        for (int alpha : {0, 64, 255}) {
            program.setUniformValue("checker_enabled", enabled);
            program.setUniformValue("pixel", QVector4D(alpha / 255.0f, 0, 0, alpha / 255.0f));
            gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            for (int x : {4, 20}) {
                unsigned char pixel[4] = {};
                gl->glReadPixels(x, 59, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
                const int background = x == 4 ? 160 : 208;
                const int red = enabled ? std::lround(alpha + background * (1 - alpha / 255.0)) : alpha;
                const int other = enabled ? std::lround(background * (1 - alpha / 255.0)) : 0;
                CHECK(std::abs(int(pixel[0]) - red) <= 1);
                CHECK(std::abs(int(pixel[1]) - other) <= 1);
                CHECK(pixel[3] == (enabled ? 255 : alpha));
            }
        }
    }
    program.disableAttributeArray("vertex");
    buffer.release(); vao.release(); program.release(); target.release();
}

#include "VulkanPresentation.moc"
