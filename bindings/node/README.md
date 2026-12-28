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
import { Timeline, Clip, FFmpegReader, Fraction, LAYOUT_STEREO } from "openshot";

const t = new Timeline(1280, 720, new Fraction(30, 1), 44100, 2, LAYOUT_STEREO);
const clip = new Clip(new FFmpegReader("video.mp4"));
t.AddClip(clip);
t.Open();

const frame = t.GetFrame(1);          // Frame | null
const rgba = frame?.GetPixelsBytes(); // Buffer (RGBA8888, frame.GetBytesPerLine() per row)
t.Close();
t.Clear(); // detach the clip before it can be garbage collected (see Object lifetimes)
```

## Requirements

- libopenshot's own build dependencies (see `INSTALL.md` in the repository root)
- SWIG 4.1 or newer
- Node.js 20 or newer, with npm
- CMake 3.14 or newer
- On Windows (untested): `node.lib` for your Node.js version, from
  `https://nodejs.org/dist/<version>/win-x64/node.lib`, passed to CMake as
  `-DNODE_LIBRARY=<path to node.lib>`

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
import { FFmpegReader } from "openshot";

const reader = new FFmpegReader("video.mp4");
reader.Open();
console.log(reader.info.width, reader.info.height);
reader.Close();
```

On a machine without a display (a server, CI or a container), set
`QT_QPA_PLATFORM=offscreen` when running Node.

Readers that render text with Qt (`QtHtmlReader`, `QtTextReader`, and the
`Caption` effect) need a Qt application. Call `InitQtApplication()` once
before using them; see `examples/ExampleHtml.ts`.

## Object lifetimes

libopenshot's C++ API stores plain pointers to objects it does not own: a
`Timeline` points to the clips and effects added to it, and a `Clip` to its
reader and effects. Objects you create in JavaScript are freed by the garbage
collector in no particular order, so a timeline can be destroyed after the
clips, effects or readers it points to, and Node can crash.

Detach a timeline before letting go of it, or before the script ends:

```ts
const t = new Timeline(1280, 720, new Fraction(30, 1), 44100, 2, LAYOUT_STEREO);
try {
    const clip = new Clip(new FFmpegReader("video.mp4"));
    clip.AddEffect(new Blur());
    t.AddClip(clip);
    t.Open();
    // ... render ...
} finally {
    t.Close(); // closes the clips and their readers
    t.Clear(); // the timeline lets go of its clips and effects
}
```

The same applies to a clip that is not on a timeline: call `Close()` on it
before letting go of its reader.
