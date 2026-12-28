// SPDX-FileCopyrightText: 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later

/**
 * libopenshot for Node.js.
 *
 * Everything in the C++ `openshot` namespace is exported under its C++ name
 * (`import { Timeline, Clip, FFmpegReader } from "openshot"`).
 *
 * How C++ types appear in JavaScript:
 *  - `std::vector`, `std::pair` and `std::map<string, int>` values are plain arrays / objects.
 *  - `std::list<Clip*>` (e.g. `Timeline.Clips()`) is an array.
 *  - Wrapped container classes (`PointsVector`, `MetadataMap`, ...) are iterable.
 *  - `Fraction` has `valueOf()` (so `+fps` / `fps * 2` work), `multiply()`, `divide()`, `toJSON()`.
 *  - `Profile` comparisons are `isEqual()`, `isLessThan()`, `isGreaterThan()`.
 *  - `Frame.GetPixelsBytes()` / `GetPixelsRowBytes(row)` return a Node `Buffer`.
 *  - The static `Frame::GetSamplesPerFrame` overload is `Frame.GetSamplesPerFrameStatic`.
 *  - C++ exceptions are thrown as JavaScript `Error`s.
 *  - Calls are synchronous; heavy work belongs in a worker thread.
 */
export * from "./openshot";
export { native } from "./loader";
