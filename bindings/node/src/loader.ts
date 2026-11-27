// SPDX-FileCopyrightText: 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later

/**
 * Loads the native `openshot.node` addon from the package root
 * (this file compiles to dist/src/loader.js).
 */

/** The raw SWIG Node-API module (untyped). Prefer the typed exports from `openshot`. */
export const native: unknown = require('../../openshot.node');
