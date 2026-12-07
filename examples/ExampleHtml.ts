/**
 * @file
 * @brief TypeScript source file for QtHtmlReader example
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
// $ npx tsc --module commonjs ExampleHtml.ts && node ExampleHtml.js
//
import * as openshot from 'openshot';

const FRAME_COUNT = 100;
const WIDTH = 1280;
const HEIGHT = 720;
const FPS = 30;
const VIDEO_BIT_RATE = 3000000;
const OFFSET = -16;

// QtHtmlReader renders with Qt, which needs a QGuiApplication
openshot.InitQtApplication();

const htmlCode = '<p><span id="red">Check out</span> this HTML!</p>';

const cssCode = `
    * {font-family:sans-serif; font-size:18pt; color:#ffffff;}
    #red {color: #ff0000;}
`;

// Create a QtHtmlReader
const r = new openshot.QtHtmlReader(
    WIDTH,
    HEIGHT,
    OFFSET, // x offset
    OFFSET, // y offset
    openshot.GRAVITY_BOTTOM_RIGHT,
    htmlCode,
    cssCode,
    '#000000', // background color
);

r.Open(); // Open the reader
r.DisplayInfo(); // Display metadata

// Set up Writer
const w = new openshot.FFmpegWriter('nodeHtmlExample.mp4');

w.SetVideoOptions(true, 'libx264', new openshot.Fraction(FPS, 1), WIDTH, HEIGHT,
    new openshot.Fraction(1, 1), false, false, VIDEO_BIT_RATE);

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

// Grab frames from Reader and encode to Writer
for (let frame = 1; frame <= FRAME_COUNT; frame++) {
    const f = r.GetFrame(frame);
    if (f) w.WriteFrame(f);
}

// Close out Reader & Writer
w.Close();
r.Close();

console.log('Completed successfully!');
