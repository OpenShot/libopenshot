// SPDX-FileCopyrightText: 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef OPENSHOT_GPU_METRICS_H
#define OPENSHOT_GPU_METRICS_H
#include <string>
#include <memory>
namespace openshot {
class Frame;
/// Bounded, operation counters. Export and playback have independent generations.
std::string GpuMetricsSnapshot(bool exporting = false);
void ResetGpuMetrics(bool exporting = false);
#ifndef SWIG
namespace gpu_metrics {
enum Event { DecodeGpu, DecodeCpu, ImageSource, RenderGpu, RenderCpu,
             Readback, Upload, EncodeGpu, EncodeCpu, UploadFailure, Count };
/// Scope follows synchronous timeline work; unrelated background readers are ignored.
struct Counters;
class Scope {
    Scope* previous;
    std::shared_ptr<Counters> counters;
    bool gpu = false, readback = false;
    bool export_frame = false;
    int exceptions;
    friend void Record(Event event);
    friend void RecordExportFrame();
public:
    explicit Scope(bool exporting);
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};
class Reason {
    const char* previous;
public:
    explicit Reason(const char* name);
    ~Reason();
};
bool Exporting();
void Record(Event event);
void RecordRender(const Frame& frame);
/// Mark a measured writer request, including one served from the timeline cache.
void RecordExportFrame();
/// The current thread's reason for CPU work ("Other" outside a Reason scope).
const char* CurrentReason();
}
#endif
}
#endif
