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
export * from './openshot';
export { native } from './loader';
