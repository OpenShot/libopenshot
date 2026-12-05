/**
 * @file
 * @brief TypeScript source file for the openshot Node.js bindings example
 *
 * @ref License
 */

// Copyright (c) 2008-2026 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

// This can be run against an uninstalled build of libopenshot configured with
// -DENABLE_NODE=ON, by installing the package generated in the build tree:
//
// $ npm install <build-dir>/bindings/node/package
// $ npx tsc --module commonjs Example.ts && node Example.js
//
import * as openshot from 'openshot';

// Create an FFmpegReader
const r = new openshot.FFmpegReader('sintel_trailer-720p.mp4');

r.Open(); // Open the reader
r.DisplayInfo(); // Display metadata

// Set up Writer
const w = new openshot.FFmpegWriter('nodeExample.mp4');

if (r.info.has_audio) {
    w.SetAudioOptions(true, 'libmp3lame', r.info.sample_rate, r.info.channels, r.info.channel_layout, 128000);
}
w.SetVideoOptions(true, 'libx264', new openshot.Fraction(30000, 1000), 1280, 720,
    new openshot.Fraction(1, 1), false, false, 3000000);

const metadata = w.info.metadata;
metadata.set('title', 'testtest');
metadata.set('artist', 'aaa');
metadata.set('album', 'bbb');
metadata.set('year', '2015');
metadata.set('description', 'ddd');
metadata.set('comment', 'comment');
metadata.set('copyright', 'copyright OpenShot!');

// Open the Writer
w.Open();

// Grab 100 frames from Reader and encode to Writer
for (let frame = 1; frame <= 100; frame++) {
    const f = r.GetFrame(frame);
    if (f) w.WriteFrame(f);
}

// Close out Reader & Writer
w.Close();
r.Close();

console.log('Completed successfully!');
