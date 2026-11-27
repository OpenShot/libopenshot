// SPDX-FileCopyrightText: 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later

/**
 * libopenshot for Node.js.
 *
 * Everything in the C++ `openshot` namespace is exported with the same names
 * as the Python bindings (`import { Timeline, Clip, FFmpegReader } from 'openshot'`).
 *
 * Differences from Python, due to JavaScript:
 *  - `std::vector`/`std::pair`/`std::map<string,int>` values are plain arrays / objects.
 *  - `std::list<Clip*>` (e.g. `Timeline.Clips()`) is an array.
 *  - Wrapped vector classes (CoordinateVector, PointsVector, ...) are iterable.
 *  - `Fraction` has `valueOf()` (so `+fps` / `fps * 2` work), `multiply()`, `divide()`, `toJSON()`.
 *  - `Profile` comparisons are `isEqual()`, `isLessThan()`, `isGreaterThan()`.
 *  - `Frame.GetPixelsBytes()` / `GetPixelsRowBytes(row)` return a Node `Buffer`.
 *  - The static `Frame::GetSamplesPerFrame` overload is `Frame.GetSamplesPerFrameStatic`.
 *  - Calls are synchronous (like Python); heavy work belongs in a worker thread.
 */
import * as api from './openshot';

export * from './openshot';
export { native } from './loader';

/* ---- iteration helpers for SWIG container classes ---------------------- */

interface SizedVector<T> {
    size(): number;
    get(i: number): T;
}
interface StringMap {
    keys(): string[];
    get(key: string): string;
}

function makeVectorIterable(ctor: { prototype: object } | undefined): void {
    if (!ctor || Symbol.iterator in ctor.prototype) return;
    Object.defineProperty(ctor.prototype, Symbol.iterator, {
        configurable: true,
        writable: true,
        value: function* (this: SizedVector<unknown>) {
            const n = this.size();
            for (let i = 0; i < n; i++) yield this.get(i);
        },
    });
}

function makeMapIterable(ctor: { prototype: object } | undefined): void {
    if (!ctor || Symbol.iterator in ctor.prototype) return;
    Object.defineProperty(ctor.prototype, Symbol.iterator, {
        configurable: true,
        writable: true,
        value: function* (this: StringMap) {
            for (const key of this.keys()) yield [key, this.get(key)] as [string, string];
        },
    });
}

const exportsByName = api as unknown as Record<string, { prototype: object } | undefined>;

for (const name of [
    'CoordinateVector',
    'PointsVector',
    'FieldVector',
    'MappedFrameVector',
    'AudioDeviceInfoVector',
    'CameraCaptureModeVector',
    'GpuDeviceVector',
]) {
    makeVectorIterable(exportsByName[name]);
}
makeMapIterable(exportsByName['MetadataMap']);

/** Deprecated source-compatibility alias (matches the Python bindings). */
export const ZmqLogger = api.Logger;
export type ZmqLogger = api.Logger;
