// SPDX-FileCopyrightText: 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later

/**
 * Locates and loads the native `openshot.node` addon built by CMake.
 *
 * Search order:
 *   1. $OPENSHOT_NODE_ADDON (absolute path to openshot.node)
 *   2. <package root>/openshot.node   (CMake build tree and installed package)
 *   3. <package root>/build/openshot.node
 */
import * as fs from 'node:fs';
import * as path from 'node:path';

function candidates(): string[] {
    const out: string[] = [];
    const env = process.env.OPENSHOT_NODE_ADDON;
    if (env) out.push(path.resolve(env));
    // dist/src/loader.js -> package root is two levels up
    const root = path.resolve(__dirname, '..', '..');
    out.push(path.join(root, 'openshot.node'));
    out.push(path.join(root, 'build', 'openshot.node'));
    return out;
}

function load(): unknown {
    const tried = candidates();
    for (const file of tried) {
        if (fs.existsSync(file)) {
            // eslint-disable-next-line @typescript-eslint/no-require-imports
            return require(file);
        }
    }
    throw new Error(
        'openshot: could not find the native addon (openshot.node). Looked in:\n  ' +
            tried.join('\n  ') +
            '\nBuild libopenshot with -DENABLE_NODE=ON, or set OPENSHOT_NODE_ADDON.',
    );
}

/** The raw SWIG Node-API module (untyped). Prefer the typed exports from `openshot`. */
export const native: unknown = load();
