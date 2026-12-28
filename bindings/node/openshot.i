/**
 * @file
 * @brief SWIG configuration for libopenshot (to generate Node.js Node-API bindings)
 *
 * Generated with: swig -javascript -napi -c++
 *
 * This file mirrors bindings/python/openshot.i. Upstream SWIG (4.2/4.3) does
 * not ship std_shared_ptr.i or std_list.i for the Node-API backend, so the
 * typemaps for those (and for value containers, which are converted to plain
 * JS arrays/objects) are defined below, before they are applied.
 *
 * @section LICENSE
 */
// Copyright (c) 2008-2026 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

%module openshot

/* Suppress warnings about ignored operator= */
%warnfilter(362);

/* JUCE thread internals are implementation details, not binding API */
%ignore juce::Thread;
namespace juce {
    class Thread {};
}

/* Don't generate multiple wrappers for functions with default args */
%feature("compactdefaultargs", "1");

/* Include various SWIG helpers */
%include "typemaps.i"
%include "std_string.i"
%include "std_vector.i"
%include "std_map.i"
%include <stdint.i>
%apply uint64_t { uintptr_t };

/* Unhandled STL Exception Handling */
%include <std_except.i>

/* Qt widgets are not wrapped for Node; QtPlayer::SetQWidget(uintptr_t) remains */
class QWidget;
%ignore openshot::QtPlayer::SetQWidget(QWidget *);

%newobject openshot::Clip::CreateReader;

/* Ownership: methods such as Timeline::AddClip, Clip::AddEffect and
 * Clip(ReaderBase*) store raw pointers without taking ownership, and these
 * bindings do not change that. JS-created objects are deleted by their own
 * GC finalizers, in no particular order, so callers must detach a parent
 * (Timeline::Close() then Clear()) before its children can be collected.
 * See "Object lifetimes" in README.md. */

/* SWIG/Node cannot dispatch one name across static and instance overloads */
%rename(GetSamplesPerFrameStatic) openshot::Frame::GetSamplesPerFrame(int64_t, openshot::Fraction, int, int);

/* Comparison operators: SWIG/Node already defines `equals` (pointer identity)
 * on every wrapper, so expose value comparisons under distinct names. */
%ignore operator==;
%ignore operator<;
%ignore operator>;
%ignore operator>=;
%ignore operator<=;
%ignore operator();
%ignore *::operator=;
%rename(multiply) openshot::Fraction::operator*;
%rename(divide) openshot::Fraction::operator/;

%{
#include "OpenShotVersion.h"
#include "ReaderBase.h"
#include "WriterBase.h"
#include "AudioDevices.h"
#include "AudioRecorder.h"
#include "AudioWaveformer.h"
#include "CameraCaptureReader.h"
#include "CacheBase.h"
#include "CacheDisk.h"
#include "CacheMemory.h"
#include "ChannelLayouts.h"
#include "ChunkReader.h"
#include "ChunkWriter.h"
#include "ClipBase.h"
#include "Clip.h"
#include "Coordinate.h"
#include "Color.h"
#include "DummyReader.h"
#include "EffectBase.h"
#include "Effects.h"
#include "EffectInfo.h"
#include "Enums.h"
#include "Exceptions.h"
#include "FFmpegReader.h"
#include "FFmpegWriter.h"
#include "Fraction.h"
#include "Frame.h"
#include "FrameScope.h"
#include "FrameMapper.h"
#include "PlayerBase.h"
#include "Point.h"
#include "Profiles.h"
#include "ScreenCaptureReader.h"
#include "QtHtmlReader.h"
#include "QtImageReader.h"
#include "QtPlayer.h"
#include "QtTextReader.h"
#include "KeyFrame.h"
#include "RendererBase.h"
#if defined(OPENSHOT_ENABLE_GPU_FRAME)
#include "Qt/VulkanOpenGLPresenter.h"
#include "VulkanCompositor.h"
#include "VulkanFrameImage.h"
#include "GpuDevices.h"
#endif
#include "GpuMetrics.h"
#include "Settings.h"
#include "TimelineBase.h"
#include "Timeline.h"
#include "Qt/VideoCacheThread.h"
#include "Logger.h"

#include <sstream>
%}

// Prevent SWIG from ever generating a wrapper for juce::Thread's constructor (or run())
%ignore juce::Thread::Thread;

#ifdef USE_IMAGEMAGICK
    %{
        #include "ImageReader.h"
        #include "ImageWriter.h"
        #include "TextReader.h"
    %}
#endif

#ifdef USE_OPENCV
    %{
        #include "ClipProcessingJobs.h"
        #include "effects/Stabilizer.h"
        #include "effects/Tracker.h"
        #include "effects/ObjectDetection.h"
        #include "effects/Outline.h"
        #include "TrackedObjectBase.h"
        #include "TrackedObjectBBox.h"
    %}
#endif

/* Generic language independent exception handler. */
%include "exception.i"
%exception {
    try {
        $action
    }
    catch (Napi::Error &) {
        throw;  // already a JS exception (raised by a typemap or helper)
    }
    catch (openshot::ExceptionBase &e) {
        SWIG_exception_fail(SWIG_RuntimeError, e.py_message().c_str());
    }
    catch (std::out_of_range &e) {
        SWIG_exception_fail(SWIG_IndexError, e.what());
    }
    catch (std::exception &e) {
        SWIG_exception_fail(SWIG_RuntimeError, e.what());
    }
}

/* ===========================================================================
 * Node-API typemaps that upstream SWIG does not provide
 *
 * - std::shared_ptr<T>: wrapped as a normal T object; the JS object keeps the
 *   shared_ptr alive through a hidden External (released by the GC finalizer).
 *   Objects created from JS (e.g. `new Frame()`) are moved into a shared_ptr
 *   the first time C++ needs one, so ownership is shared from then on.
 * - std::list<T*>: converted to a JS array of (non-owning) T wrappers.
 * - Value containers (std::vector<int>, std::pair<...>, std::map<string,int>,
 *   ...): converted to plain JS arrays / objects.
 * - openshot_node::ByteBuffer: copied into a Node Buffer.
 * ========================================================================= */
%{
#include <cmath>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace openshot_node {

/* -------------------------------------------------------------------------
 * Pixel buffers
 * ------------------------------------------------------------------------- */
struct ByteBuffer {
    const unsigned char *data;
    size_t size;
};

/* -------------------------------------------------------------------------
 * Value conversions (C++ value containers <-> plain JS values)
 * ------------------------------------------------------------------------- */
template <class T, class Enable = void> struct Conv;

template <class T>
struct Conv<T, typename std::enable_if<std::is_arithmetic<T>::value && !std::is_same<T, bool>::value>::type> {
    static Napi::Value ToJS(Napi::Env env, T v) { return Napi::Number::New(env, static_cast<double>(v)); }
    static bool Check(const Napi::Value &v) { return v.IsNumber(); }
    /* Rejects values T cannot hold (out of range, or not a whole number for
       integer types) instead of converting them with undefined behaviour */
    static bool FromJS(const Napi::Value &v, T &out) {
        if (!v.IsNumber()) return false;
        const double d = v.As<Napi::Number>().DoubleValue();
        const double lowest = static_cast<double>(std::numeric_limits<T>::lowest());
        const double max = static_cast<double>(std::numeric_limits<T>::max());
        if (std::is_integral<T>::value) {
            // max + 1 is exact for small types and rounds to 2^N for 64-bit ones
            if (!std::isfinite(d) || d != std::trunc(d) || d < lowest || d >= max + 1.0) return false;
        } else if (std::isfinite(d) && (d < lowest || d > max)) {
            return false;
        }
        out = static_cast<T>(d);
        return true;
    }
};

template <> struct Conv<bool> {
    static Napi::Value ToJS(Napi::Env env, bool v) { return Napi::Boolean::New(env, v); }
    static bool Check(const Napi::Value &v) { return v.IsBoolean(); }
    static bool FromJS(const Napi::Value &v, bool &out) {
        if (!v.IsBoolean()) return false;
        out = v.As<Napi::Boolean>().Value();
        return true;
    }
};

template <> struct Conv<std::string> {
    static Napi::Value ToJS(Napi::Env env, const std::string &v) { return Napi::String::New(env, v); }
    static bool Check(const Napi::Value &v) { return v.IsString(); }
    static bool FromJS(const Napi::Value &v, std::string &out) {
        if (!v.IsString()) return false;
        out = v.As<Napi::String>().Utf8Value();
        return true;
    }
};

template <class Seq>
struct SeqConv {
    typedef typename Seq::value_type V;
    static Napi::Value ToJS(Napi::Env env, const Seq &seq) {
        Napi::Array arr = Napi::Array::New(env, seq.size());
        uint32_t i = 0;
        for (const auto &item : seq) arr.Set(i++, Conv<V>::ToJS(env, item));
        return arr;
    }
    static bool Check(const Napi::Value &v) { return v.IsArray(); }
    static bool FromJS(const Napi::Value &v, Seq &out) {
        if (!v.IsArray()) return false;
        Napi::Array arr = v.As<Napi::Array>();
        out.clear();
        for (uint32_t i = 0; i < arr.Length(); ++i) {
            V item;
            if (!Conv<V>::FromJS(arr.Get(i), item)) return false;
            out.push_back(item);
        }
        return true;
    }
};
template <class T> struct Conv<std::vector<T>> : SeqConv<std::vector<T>> {};
template <class T> struct Conv<std::list<T>> : SeqConv<std::list<T>> {};

template <class A, class B> struct Conv<std::pair<A, B>> {
    static Napi::Value ToJS(Napi::Env env, const std::pair<A, B> &p) {
        Napi::Array arr = Napi::Array::New(env, 2);
        arr.Set(0u, Conv<A>::ToJS(env, p.first));
        arr.Set(1u, Conv<B>::ToJS(env, p.second));
        return arr;
    }
    static bool Check(const Napi::Value &v) { return v.IsArray() && v.As<Napi::Array>().Length() == 2; }
    static bool FromJS(const Napi::Value &v, std::pair<A, B> &out) {
        if (!Check(v)) return false;
        Napi::Array arr = v.As<Napi::Array>();
        return Conv<A>::FromJS(arr.Get(0u), out.first) && Conv<B>::FromJS(arr.Get(1u), out.second);
    }
};

template <class V> struct Conv<std::map<std::string, V>> {
    static Napi::Value ToJS(Napi::Env env, const std::map<std::string, V> &m) {
        Napi::Object obj = Napi::Object::New(env);
        for (const auto &kv : m) obj.Set(kv.first, Conv<V>::ToJS(env, kv.second));
        return obj;
    }
    static bool Check(const Napi::Value &v) { return v.IsObject() && !v.IsArray(); }
    static bool FromJS(const Napi::Value &v, std::map<std::string, V> &out) {
        if (!Check(v)) return false;
        Napi::Object obj = v.As<Napi::Object>();
        Napi::Array keys = obj.GetPropertyNames();
        out.clear();
        for (uint32_t i = 0; i < keys.Length(); ++i) {
            std::string key = keys.Get(i).ToString().Utf8Value();
            V item;
            if (!Conv<V>::FromJS(obj.Get(key), item)) return false;
            out[key] = item;
        }
        return true;
    }
};

/* -------------------------------------------------------------------------
 * std::shared_ptr<T> <-> wrapped T
 * ------------------------------------------------------------------------- */
inline std::string SharedKey(swig_type_info *info) {
    return std::string("__openshot_shared_ptr:") + (info && info->name ? info->name : "?");
}

template <class T>
void AttachShared(Napi::Env env, Napi::Object obj, swig_type_info *info, const std::shared_ptr<T> &sp) {
    auto holder = Napi::External<std::shared_ptr<T>>::New(
        env, new std::shared_ptr<T>(sp),
        [](Napi::Env, std::shared_ptr<T> *p) { delete p; });
    // Non-enumerable, non-writable, non-configurable
    obj.DefineProperty(Napi::PropertyDescriptor::Value(SharedKey(info), holder, napi_default));
}

template <class T>
Napi::Value WrapShared(Napi::Env env, const std::shared_ptr<T> &sp, swig_type_info *info) {
    if (!sp) return env.Null();
    Napi::Value wrapped = SWIG_NAPI_NewPointerObj(env, (void *) sp.get(), info, 0);
    if (wrapped.IsObject()) AttachShared<T>(env, wrapped.As<Napi::Object>(), info, sp);
    return wrapped;
}

template <class T>
bool UnwrapShared(Napi::Env env, Napi::Value value, swig_type_info *info, std::shared_ptr<T> &out) {
    if (value.IsNull() || value.IsUndefined()) {
        out.reset();
        return true;
    }
    void *raw = nullptr;
    if (!SWIG_IsOK(SWIG_NAPI_ConvertPtr(value, &raw, info, 0)) || !value.IsObject()) return false;
    Napi::Object obj = value.As<Napi::Object>();

    // Already backed by a shared_ptr (returned from C++, or converted before)
    std::string key = SharedKey(info);
    if (obj.HasOwnProperty(key)) {
        Napi::Value holder = obj.Get(key);
        if (holder.IsExternal()) {
            std::shared_ptr<T> *sp = holder.As<Napi::External<std::shared_ptr<T>>>().Data();
            if (sp && sp->get() == static_cast<T *>(raw)) {
                out = *sp;
                return true;
            }
        }
    }

    // A JS-owned object (e.g. `new Frame()`): hand ownership to a shared_ptr.
    // Otherwise (borrowed raw pointer), share it without taking ownership.
    // The borrowed case is not reachable today: libopenshot returns Frame and
    // AudioBuffer only as shared_ptr. If an API ever returns one as a raw
    // pointer, C++ could keep this non-owning shared_ptr (e.g. in a cache)
    // after the real owner frees the object, so it would need a lifetime
    // rule like those in README.md "Object lifetimes".
    SWIG_NAPI_ObjectWrap_inst *ow = Napi::ObjectWrap<SWIG_NAPI_ObjectWrap_inst>::Unwrap(obj);
    if (ow && ow->owned) {
        ow->owned = false;
        out = std::shared_ptr<T>(static_cast<T *>(raw));
    } else {
        out = std::shared_ptr<T>(static_cast<T *>(raw), [](T *) {});
    }
    if (!obj.HasOwnProperty(key)) AttachShared<T>(env, obj, info, out);
    return true;
}

/* -------------------------------------------------------------------------
 * std::list<T*> / std::vector<std::shared_ptr<T>> -> JS arrays
 * ------------------------------------------------------------------------- */
template <class Seq>
Napi::Value WrapPtrSeq(Napi::Env env, const Seq &seq, swig_type_info *info) {
    Napi::Array arr = Napi::Array::New(env, seq.size());
    uint32_t i = 0;
    for (auto *item : seq) arr.Set(i++, SWIG_NAPI_NewPointerObj(env, (void *) item, info, 0));
    return arr;
}

template <class T>
bool UnwrapPtrList(Napi::Value value, swig_type_info *info, std::list<T *> &out) {
    if (!value.IsArray()) return false;
    Napi::Array arr = value.As<Napi::Array>();
    out.clear();
    for (uint32_t i = 0; i < arr.Length(); ++i) {
        void *raw = nullptr;
        if (!SWIG_IsOK(SWIG_NAPI_ConvertPtr(arr.Get(i), &raw, info, 0))) return false;
        out.push_back(static_cast<T *>(raw));
    }
    return true;
}

template <class T>
Napi::Value WrapSharedVector(Napi::Env env, const std::vector<std::shared_ptr<T>> &seq, swig_type_info *info) {
    Napi::Array arr = Napi::Array::New(env, seq.size());
    for (uint32_t i = 0; i < seq.size(); ++i) arr.Set(i, WrapShared<T>(env, seq[i], info));
    return arr;
}

} // namespace openshot_node
%}

/* ---------------------------------------------------------------------------
 * ByteBuffer -> Node Buffer (copy)
 * ------------------------------------------------------------------------- */
namespace openshot_node { struct ByteBuffer; }
%typemap(out) openshot_node::ByteBuffer {
    if ($1.data && $1.size > 0) {
        $result = Napi::Buffer<unsigned char>::Copy(env, $1.data, $1.size);
    } else {
        $result = env.Null();
    }
}

/* ---------------------------------------------------------------------------
 * Value containers <-> plain JS
 * ------------------------------------------------------------------------- */
%define OPENSHOT_NODE_NATIVE(TYPE...)
%naturalvar TYPE;
%typemap(out) TYPE {
    $result = openshot_node::Conv< TYPE >::ToJS(env, $1);
}
%typemap(out) TYPE &, const TYPE & {
    $result = openshot_node::Conv< TYPE >::ToJS(env, *$1);
}
%typemap(out) TYPE * {
    $result = $1 ? openshot_node::Conv< TYPE >::ToJS(env, *$1) : env.Null();
}
%typemap(in) TYPE (TYPE temp) {
    if (!openshot_node::Conv< TYPE >::FromJS($input, temp)) {
        SWIG_exception_fail(SWIG_TypeError, "in method '$symname', argument $argnum of type '$type'");
    }
    $1 = temp;
}
%typemap(in) const TYPE & (TYPE temp) {
    if (!openshot_node::Conv< TYPE >::FromJS($input, temp)) {
        SWIG_exception_fail(SWIG_TypeError, "in method '$symname', argument $argnum of type '$type'");
    }
    $1 = &temp;
}
%typemap(typecheck, precedence=SWIG_TYPECHECK_POINTER) TYPE, const TYPE & {
    $1 = openshot_node::Conv< TYPE >::Check($input);
}
%enddef

/* ---------------------------------------------------------------------------
 * std::shared_ptr<T>
 * ------------------------------------------------------------------------- */
%define OPENSHOT_NODE_SHARED_PTR(TYPE...)
%naturalvar std::shared_ptr< TYPE >;
%typemap(out) std::shared_ptr< TYPE > {
    $result = openshot_node::WrapShared< TYPE >(env, $1, $descriptor(TYPE *));
}
%typemap(out) std::shared_ptr< TYPE > &, const std::shared_ptr< TYPE > & {
    $result = openshot_node::WrapShared< TYPE >(env, *$1, $descriptor(TYPE *));
}
%typemap(out) std::shared_ptr< TYPE > * {
    $result = $1 ? openshot_node::WrapShared< TYPE >(env, *$1, $descriptor(TYPE *)) : env.Null();
}
%typemap(in) std::shared_ptr< TYPE > (std::shared_ptr< TYPE > temp) {
    if (!openshot_node::UnwrapShared< TYPE >(env, $input, $descriptor(TYPE *), temp)) {
        SWIG_exception_fail(SWIG_TypeError, "in method '$symname', argument $argnum of type '$type'");
    }
    $1 = temp;
}
%typemap(in) const std::shared_ptr< TYPE > & (std::shared_ptr< TYPE > temp),
             std::shared_ptr< TYPE > & (std::shared_ptr< TYPE > temp) {
    if (!openshot_node::UnwrapShared< TYPE >(env, $input, $descriptor(TYPE *), temp)) {
        SWIG_exception_fail(SWIG_TypeError, "in method '$symname', argument $argnum of type '$type'");
    }
    $1 = &temp;
}
%typemap(typecheck, precedence=SWIG_TYPECHECK_POINTER)
    std::shared_ptr< TYPE >, const std::shared_ptr< TYPE > &, std::shared_ptr< TYPE > & {
    void *vptr = 0;
    $1 = $input.IsNull() || SWIG_IsOK(SWIG_NAPI_ConvertPtr($input, &vptr, $descriptor(TYPE *), 0));
}
%enddef

%define OPENSHOT_NODE_SHARED_PTR_VECTOR(TYPE...)
%naturalvar std::vector< std::shared_ptr< TYPE > >;
%typemap(out) std::vector< std::shared_ptr< TYPE > > {
    $result = openshot_node::WrapSharedVector< TYPE >(env, $1, $descriptor(TYPE *));
}
%typemap(out) const std::vector< std::shared_ptr< TYPE > > & {
    $result = openshot_node::WrapSharedVector< TYPE >(env, *$1, $descriptor(TYPE *));
}
%enddef

/* ---------------------------------------------------------------------------
 * std::list<T*>
 * ------------------------------------------------------------------------- */
%define OPENSHOT_NODE_PTR_LIST(TYPE...)
%naturalvar std::list< TYPE * >;
%typemap(out) std::list< TYPE * > {
    $result = openshot_node::WrapPtrSeq(env, static_cast< const std::list< TYPE * > & >($1), $descriptor(TYPE *));
}
%typemap(out) std::list< TYPE * > &, const std::list< TYPE * > & {
    $result = openshot_node::WrapPtrSeq(env, *$1, $descriptor(TYPE *));
}
%typemap(out) std::list< TYPE * > * {
    $result = $1 ? openshot_node::WrapPtrSeq(env, *$1, $descriptor(TYPE *)) : env.Null();
}
%typemap(in) const std::list< TYPE * > & (std::list< TYPE * > temp) {
    if (!openshot_node::UnwrapPtrList< TYPE >($input, $descriptor(TYPE *), temp)) {
        SWIG_exception_fail(SWIG_TypeError, "in method '$symname', argument $argnum of type '$type'");
    }
    $1 = &temp;
}
%typemap(typecheck, precedence=SWIG_TYPECHECK_POINTER) const std::list< TYPE * > & {
    $1 = $input.IsArray();
}
%enddef

/* ========================================================================= */

#ifdef USE_IMAGEMAGICK
    OPENSHOT_NODE_SHARED_PTR(Magick::Image)
#endif
OPENSHOT_NODE_SHARED_PTR(juce::AudioBuffer<float>)
OPENSHOT_NODE_SHARED_PTR(openshot::Frame)
OPENSHOT_NODE_SHARED_PTR_VECTOR(openshot::Frame)

OPENSHOT_NODE_PTR_LIST(openshot::Clip)
OPENSHOT_NODE_PTR_LIST(openshot::EffectBase)

/* Value containers become plain JS arrays / objects (Python: tuples / dicts) */
OPENSHOT_NODE_NATIVE(std::vector<int>)
OPENSHOT_NODE_NATIVE(std::vector<float>)
OPENSHOT_NODE_NATIVE(std::vector<double>)
OPENSHOT_NODE_NATIVE(std::vector<std::string>)
OPENSHOT_NODE_NATIVE(std::vector<std::vector<float> >)
OPENSHOT_NODE_NATIVE(std::list<std::string>)
OPENSHOT_NODE_NATIVE(std::pair<int, int>)
OPENSHOT_NODE_NATIVE(std::pair<double, double>)
OPENSHOT_NODE_NATIVE(std::pair<float, float>)
OPENSHOT_NODE_NATIVE(std::pair<std::string, std::string>)
OPENSHOT_NODE_NATIVE(std::vector<std::pair<std::string, std::string> >)
OPENSHOT_NODE_NATIVE(std::map<std::string, int>)

/* Wrap std templates (vector, map) as classes, like the Python bindings */
%template(CoordinateVector) std::vector<openshot::Coordinate>;
%template(PointsVector) std::vector<openshot::Point>;
%template(FieldVector) std::vector<openshot::Field>;
%template(MappedFrameVector) std::vector<openshot::MappedFrame>;
%template(MetadataMap) std::map<std::string, std::string>;

/* std_map.i for Node has no way to enumerate keys */
%extend std::map<std::string, std::string> {
    std::vector<std::string> keys() const {
        std::vector<std::string> out;
        out.reserve($self->size());
        for (const auto &kv : *$self) out.push_back(kv.first);
        return out;
    }
}

%{
namespace openshot_node {
inline std::map<std::string, int> FractionMap(const openshot::Fraction &f) {
    return {{"num", f.num}, {"den", f.den}};
}
}
%}

/* Make openshot.Fraction behave like a JS number where it makes sense */
%extend openshot::Fraction {
    /* Allows `+frac`, `frac * 2`, comparisons, etc. */
    double valueOf() {
        return $self->ToDouble();
    }
    const std::string toString() {
        std::ostringstream result;
        result << $self->num << ":" << $self->den;
        return result.str();
    }
    std::map<std::string, int> GetMap() {
        return openshot_node::FractionMap(*$self);
    }
    /* JSON.stringify(frac) => {"den":1,"num":30} */
    std::map<std::string, int> toJSON(const std::string& key = "") {
        (void) key;  // JSON.stringify passes the property name; not needed
        return openshot_node::FractionMap(*$self);
    }
}

%extend openshot::Profile {
    bool isEqual(const openshot::Profile& other) const {
        return (*self == other);
    }
    bool isLessThan(const openshot::Profile& other) const {
        return (*self < other);
    }
    bool isGreaterThan(const openshot::Profile& other) const {
        return (*self > other);
    }
}

%extend openshot::OpenShotVersion {
    const std::string toString() {
        return std::string(OPENSHOT_VERSION_FULL);
    }
}

/* Qt text rendering (QtHtmlReader, QtTextReader, Caption) needs a
   QGuiApplication. Python scripts create one with PyQt; Node has no Qt, so
   this creates one if none exists. It is never destroyed and its event loop
   is never run. Returns true if an application was created by this call, and
   false if a QGuiApplication (or QApplication) already exists. Throws if a
   non-GUI QCoreApplication exists, since Qt allows only one application. */
%{
#include <QGuiApplication>
%}
%inline %{
bool InitQtApplication() {
    if (QCoreApplication *app = QCoreApplication::instance()) {
        if (qobject_cast<QGuiApplication *>(app)) return false;
        throw std::runtime_error(
            "a non-GUI QCoreApplication already exists; Qt text rendering needs a QGuiApplication");
    }
    static int argc = 1;
    static char arg0[] = "node";
    static char* argv[] = {arg0, nullptr};
    new QGuiApplication(argc, argv);
    return true;
}
%}

%extend openshot::Frame {
    /* Copy of the whole RGBA8888 image as a Node Buffer (null if no image) */
    openshot_node::ByteBuffer GetPixelsBytes() {
        openshot_node::ByteBuffer out = {NULL, 0};
        std::shared_ptr<QImage> img = $self->GetImage();
        if (!img) return out;
        const size_t size =
            static_cast<size_t>(img->bytesPerLine()) *
            static_cast<size_t>(img->height());
        const unsigned char* p = img->constBits();
        if (!p || size == 0) return out;
        out.data = p;
        out.size = size;
        return out;
    }

    /* Copy of a single scanline as a Node Buffer */
    openshot_node::ByteBuffer GetPixelsRowBytes(int row) {
        openshot_node::ByteBuffer out = {NULL, 0};
        std::shared_ptr<QImage> img = $self->GetImage();
        if (!img) return out;
        if (row < 0 || row >= img->height()) {
            throw std::out_of_range("row out of range");
        }
        const unsigned char* p = img->constScanLine(row);
        if (!p) return out;
        out.data = p;
        out.size = static_cast<size_t>(img->bytesPerLine());
        return out;
    }

    int GetBytesPerLine() {
        std::shared_ptr<QImage> img = $self->GetImage();
        return img ? img->bytesPerLine() : 0;
    }
}

/* C++ name hiding: every effect declares Json()/SetJson(string), which hides
 * EffectBase::Json(int64_t) and EffectBase::SetJson(int64_t, string). SWIG
 * reproduces that, so re-expose them (virtual calls through EffectBase). */
%define OPENSHOT_NODE_UNHIDE_EFFECT_JSON(CLS)
%extend CLS {
    std::string Json(int64_t requested_frame) const {
        return static_cast<const openshot::EffectBase *>($self)->Json(requested_frame);
    }
    void SetJson(int64_t requested_frame, const std::string value) {
        static_cast<openshot::EffectBase *>($self)->SetJson(requested_frame, value);
    }
}
%enddef
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::PitchShift)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Bars)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Blur)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Brightness)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Caption)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::ChromaKey)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::ColorMap)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::ColorShift)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Crop)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Deinterlace)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::FilmGrain)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Hue)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::LensFlare)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Mask)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Negate)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Pixelate)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Saturation)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Sharpen)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Shift)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::SphericalProjection)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Timer)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::DenoiseImage)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Distort)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Wave)
#ifdef USE_OPENCV
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Stabilizer)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Tracker)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::ObjectDetection)
OPENSHOT_NODE_UNHIDE_EFFECT_JSON(openshot::Outline)
#endif

%include "OpenShotVersion.h"
%include "ReaderBase.h"
%include "WriterBase.h"
%include "AudioDevices.h"
%include "AudioRecorder.h"
%include "AudioWaveformer.h"
%include "CameraCaptureReader.h"
%template(CameraCaptureModeVector) std::vector<openshot::CameraCaptureMode>;
%include "CacheBase.h"
%include "CacheDisk.h"
%include "CacheMemory.h"
%include "ChannelLayouts.h"
%include "ChunkReader.h"
%include "ChunkWriter.h"
%include "ClipBase.h"
%include "Clip.h"
%include "Coordinate.h"
%include "Color.h"
%include "DummyReader.h"
%include "EffectBase.h"
%include "Effects.h"
%include "EffectInfo.h"
%include "Enums.h"
%include "Exceptions.h"
%include "FFmpegReader.h"
%include "FFmpegWriter.h"
%include "Fraction.h"
%include "Frame.h"
%include "FrameScope.h"
%include "FrameMapper.h"
%include "PlayerBase.h"
%include "Point.h"
%include "Profiles.h"
%include "ScreenCaptureReader.h"
%include "QtHtmlReader.h"
%include "QtImageReader.h"
%include "QtPlayer.h"
%include "QtTextReader.h"
%include "KeyFrame.h"
%include "AnimatedCurve.h"
%include "RendererBase.h"
#if defined(OPENSHOT_ENABLE_GPU_FRAME)
%include "Qt/VulkanOpenGLPresenter.h"
namespace openshot { void ReleaseVulkanMemory(); uint64_t VulkanFrameReadbackCount(); uint64_t VulkanUploadFailureCount(); }
%include "GpuDevices.h"
%template(GpuDeviceVector) std::vector<openshot::GpuDevice>;
#endif
%include "GpuMetrics.h"
%include "Settings.h"
%include "TimelineBase.h"
%include "Qt/VideoCacheThread.h"
%include "Timeline.h"
%include "Logger.h"

#ifdef USE_OPENCV
    %include "ClipProcessingJobs.h"
    %include "TrackedObjectBase.h"
    %include "TrackedObjectBBox.h"
#endif

#ifdef USE_IMAGEMAGICK
    %include "ImageReader.h"
    %include "ImageWriter.h"
    %include "TextReader.h"
#endif

/* Effects */
%include "audio_effects/PitchShift.h"
%include "effects/Bars.h"
%include "effects/Blur.h"
%include "effects/Brightness.h"
%include "effects/Caption.h"
%include "effects/ChromaKey.h"
%include "effects/ColorMap.h"
%include "effects/ColorShift.h"
%include "effects/Crop.h"
%include "effects/Deinterlace.h"
%include "effects/FilmGrain.h"
%include "effects/Hue.h"
%include "effects/LensFlare.h"
%include "effects/Mask.h"
%include "effects/Negate.h"
%include "effects/Pixelate.h"
%include "effects/Saturation.h"
%include "effects/Sharpen.h"
%include "effects/Shift.h"
%include "effects/SphericalProjection.h"
%include "effects/Timer.h"
%include "effects/DenoiseImage.h"
%include "effects/Distort.h"
%include "effects/Wave.h"
#ifdef USE_OPENCV
    %include "effects/Stabilizer.h"
    %include "effects/Tracker.h"
    %include "effects/ObjectDetection.h"
    %include "effects/Outline.h"
#endif
