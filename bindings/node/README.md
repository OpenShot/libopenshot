<!--
© OpenShot Studios, LLC

SPDX-License-Identifier: LGPL-3.0-or-later
-->

# libopenshot for Node.js (TypeScript)

Node.js bindings for [libopenshot](https://github.com/OpenShot/libopenshot),
generated with SWIG's Node-API backend (`swig -javascript -napi`) and typed
with TypeScript declarations generated from the same SWIG parse tree.
The API mirrors the Python bindings (`bindings/python`).

```ts
import { Timeline, Clip, FFmpegReader, Fraction, LAYOUT_STEREO } from 'openshot';

const t = new Timeline(1280, 720, new Fraction(30, 1), 44100, 2, LAYOUT_STEREO);
const clip = new Clip(new FFmpegReader('video.mp4'));
t.AddClip(clip);
t.Open();

const frame = t.GetFrame(1);          // Frame | null
const rgba = frame?.GetPixelsBytes(); // Buffer (RGBA8888, frame.GetBytesPerLine() per row)
t.Close();
```

## Requirements

- libopenshot's own build dependencies (see `INSTALL.md` in the repository root)
- SWIG 4.1 or newer
- Node.js 18 or newer, with npm
- CMake 3.14 or newer

In the commands below, `<libopenshot>` is your libopenshot source directory and
`<build>` is your CMake build directory.

## Building

```bash
# Fetch the build-time packages (node-addon-api and TypeScript), once
cd <libopenshot>/bindings/node
npm install

# Configure with the Node bindings enabled, then build
cmake -S <libopenshot> -B <build> -DENABLE_NODE=ON
cmake --build <build>

# Optionally, run the tests
ctest --test-dir <build> -L Node --output-on-failure
```

The build creates an npm package at `<build>/bindings/node/package`.

## Using the bindings

Add the package to your project by path:

```bash
cd <your project>
npm install <build>/bindings/node/package
```

npm links to the package rather than copying it, so rebuilding libopenshot
updates your project automatically. Then:

```ts
import { FFmpegReader } from 'openshot';

const reader = new FFmpegReader('video.mp4');
reader.Open();
console.log(reader.info.width, reader.info.height);
reader.Close();
```

On a machine without a display (a server, CI or a container), set
`QT_QPA_PLATFORM=offscreen` when running Node.

Readers that render text with Qt (`QtHtmlReader`, `QtTextReader`, and the
`Caption` effect) need a Qt application. Call `InitQtApplication()` once
before using them; see `examples/ExampleHtml.ts`.
