// SPDX-FileCopyrightText: 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later

/**
 * Loads the native `openshot.node` addon from the package root
 * (this file compiles to dist/src/loader.js).
 */
import { createRequire } from "node:module";

const requireAddon = createRequire(__filename);

/** The raw SWIG Node-API module (untyped). Prefer the typed exports from `openshot`. */
export const native: unknown = requireAddon("../../openshot.node");
