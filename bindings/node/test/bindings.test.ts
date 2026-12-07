// SPDX-FileCopyrightText: 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later

/**
 * Tests for the Node.js / TypeScript bindings (run by `ctest -L Node`).
 * Compiling this file also type-checks the generated declarations.
 */
import { test } from 'node:test';
import * as assert from 'node:assert/strict';
import * as fs from 'node:fs';
import * as os from 'node:os';
import * as path from 'node:path';

import * as openshot from '../src';
import {
    CacheMemory,
    Clip,
    Blur,
    DummyReader,
    FFmpegReader,
    FFmpegWriter,
    Fraction,
    Frame,
    Keyframe,
    Point,
    PointsVector,
    Profile,
    Timeline,
} from '../src';

const mediaDir = process.env.OPENSHOT_TEST_MEDIA_DIR
    ?? path.resolve(__dirname, '..', '..', '..', '..', '..', 'examples');

// Format of the test readers, timelines and videos
const WIDTH = 320;
const HEIGHT = 240;
const FPS = 30;
const SAMPLE_RATE = 44100;
const BYTES_PER_PIXEL = 4; // RGBA8888

const dummyReader = (seconds: number): DummyReader =>
    new DummyReader(new Fraction(FPS, 1), WIDTH, HEIGHT, SAMPLE_RATE, 2, seconds);

const newTimeline = (): Timeline =>
    new Timeline(WIDTH, HEIGHT, new Fraction(FPS, 1), SAMPLE_RATE, 2, openshot.LAYOUT_STEREO);

test('version and constants', () => {
    assert.match(openshot.OPENSHOT_VERSION_FULL, /^\d+\.\d+\.\d+/);
    assert.equal(new openshot.OpenShotVersion().toString(), openshot.OPENSHOT_VERSION_FULL);
    assert.equal(typeof openshot.LAYOUT_STEREO, 'number');
});

test('every generated export exists in the native addon', () => {
    const missing = Object.entries(openshot)
        .filter(([, value]) => value === undefined)
        .map(([name]) => name);
    assert.deepEqual(missing, []);
    // and every native class / function / constant is exported with types
    const native = openshot.native as Record<string, unknown>;
    const untyped = Object.getOwnPropertyNames(native).filter((name) => !(name in openshot));
    assert.deepEqual(untyped, []);
});

test('Fraction behaves like a number', () => {
    const num = 30000;
    const den = 1001;
    const tolerance = 0.001;
    const fps = new Fraction(num, den);
    assert.equal(fps.num, num);
    assert.equal(fps.den, den);
    assert.equal(fps.toString(), '30000:1001');
    assert.ok(Math.abs(+fps - num / den) < tolerance);
    assert.ok(Math.abs(fps.valueOf() * 2 - 2 * num / den) < tolerance);
    assert.deepEqual(fps.GetMap(), { num, den });
    assert.equal(JSON.stringify(fps), '{"den":1001,"num":30000}');
    assert.equal(fps.multiply(new Fraction(2, 1)).toString(), '60000:1001');
    assert.equal(fps.divide(new Fraction(1, 2)).toString(), '60000:1001');
    // std::pair / std::vector / std::map constructor overloads
    assert.equal(new Fraction([FPS, 1]).ToInt(), FPS);
    assert.equal(new Fraction({ num: FPS, den: 1 }).ToInt(), FPS);
    // integers in containers must be whole numbers in range (no overload matches)
    const notWhole = 24.5;
    const tooLarge = 2147483648; // INT_MAX + 1
    assert.throws(() => new Fraction([notWhole, 1]), /Illegal arguments/);
    assert.throws(() => new Fraction({ num: NaN, den: 1 }), /Illegal arguments/);
    assert.throws(() => new Fraction([tooLarge, 1]), /Illegal arguments/);
});

test('reader frames are typed Frame objects with pixel Buffers', () => {
    const r = dummyReader(2);
    r.Open();
    try {
        assert.equal(r.info.width, WIDTH);
        assert.equal(r.info.fps.ToInt(), FPS);
        const f = r.GetFrame(1);
        assert.ok(f instanceof Frame);
        assert.equal(f.number, 1);
        assert.equal(f.GetWidth(), WIDTH);
        assert.equal(f.GetHeight(), HEIGHT);
        const bpl = f.GetBytesPerLine();
        assert.equal(bpl, WIDTH * BYTES_PER_PIXEL);
        const pixels = f.GetPixelsBytes();
        assert.ok(Buffer.isBuffer(pixels));
        assert.equal(pixels.length, bpl * HEIGHT);
        const row = f.GetPixelsRowBytes(HEIGHT - 1);
        assert.ok(Buffer.isBuffer(row));
        assert.equal(row.length, bpl);
        assert.throws(() => f.GetPixelsRowBytes(HEIGHT), RangeError);
    } finally {
        r.Close();
    }
});

test('JS-created frames can be shared with C++ (shared_ptr)', () => {
    const maxBytes = 10;
    const width = 64;
    const height = 48;
    const missingFrame = 99;
    const cache = new CacheMemory(maxBytes);
    for (let i = 1; i <= 3; i++) cache.Add(new Frame(i, width, height, '#ff0000'));
    const back = cache.GetFrame(2);
    assert.ok(back);
    assert.equal(back.GetWidth(), width);
    assert.equal(back.number, 2);
    const frames = cache.GetFrames();
    assert.equal(frames.length, 3);
    assert.ok(frames.every((f) => f instanceof Frame));
    assert.equal(cache.GetFrame(missingFrame), null);

    // Survives the JS wrapper being garbage collected
    const gc = (globalThis as { gc?: () => void }).gc;
    if (gc) {
        gc();
        assert.equal(cache.GetFrame(1)?.GetHeight(), height);
    }
});

test('timeline with clips and effects', () => {
    const t = newTimeline();
    const r = dummyReader(2);
    const c = new Clip(r);
    c.Layer(1);
    const startTime = 0;
    c.Position(startTime);
    const blur = new Blur();
    c.AddEffect(blur);
    t.AddClip(c);
    try {
        const clips = t.Clips();
        assert.ok(Array.isArray(clips));
        assert.equal(clips.length, 1);
        const [clip] = clips;
        assert.ok(clip instanceof Clip);
        assert.equal(clip.Id(), c.Id());
        const effects = c.Effects();
        assert.equal(effects.length, 1);
        const [effect] = effects;
        assert.ok(effect instanceof openshot.EffectBase);

        t.Open();
        const f = t.GetFrame(1);
        assert.ok(f instanceof Frame);
        assert.equal(f.GetWidth(), WIDTH);

        const json = JSON.parse(t.Json());
        assert.equal(json.clips.length, 1);
    } finally {
        // The timeline holds raw pointers to c, r and blur: detach them
        // before they can be garbage collected (see README, Object lifetimes)
        t.Close();
        t.Clear();
    }
});

test('overloads hidden by C++ name hiding still work', () => {
    const blur = new Blur();
    assert.ok(JSON.parse(blur.Json()).type === 'Blur');
    // EffectBase::Json(int64_t) is hidden by Blur::Json() in C++
    assert.equal(blur.Json(1), '');
    blur.SetJson(1, '{}'); // EffectBase::SetJson(int64_t, string)
    blur.SetJson(blur.Json());
});

test('keyframes and iterable SWIG vectors', () => {
    const kf = new Keyframe();
    const lastFrame = 30;
    const middleFrame = 15;
    kf.AddPoint(1, 1);
    kf.AddPoint(lastFrame, 2);
    assert.equal(kf.GetCount(), 2);
    assert.ok(kf.GetValue(middleFrame) > 1 && kf.GetValue(middleFrame) < 2);

    const points = new PointsVector();
    const startValue = 10;
    const endValue = 20;
    points.add(new Point(1, startValue));
    points.add(new Point(lastFrame, endValue));
    assert.deepEqual([...points].map((p) => p.co.Y), [startValue, endValue]);
    assert.equal(new Keyframe(points).GetValue(lastFrame), endValue);
});

test('native C++ exceptions become JS errors', () => {
    assert.throws(() => new FFmpegReader('/nonexistent/file.mp4'), /could not open media file/);
    const t = newTimeline();
    assert.throws(() => t.SetJson('{not json'), Error);
});

test('profiles and comparisons', (t) => {
    const file = path.join(mediaDir, 'example_profile1');
    if (!fs.existsSync(file)) {
        t.skip(`example profiles not found in ${mediaDir}`);
        return;
    }
    const p1 = new Profile(file);
    const p2 = new Profile(path.join(mediaDir, 'example_profile2'));
    assert.ok(p1.info.width >= 1);
    assert.ok(p1.isEqual(p1));
    assert.equal(p1.isLessThan(p2), p2.isGreaterThan(p1));
});

test('Qt text rendering with InitQtApplication', () => {
    assert.equal(typeof openshot.InitQtApplication(), 'boolean');
    assert.equal(openshot.InitQtApplication(), false); // already created

    const offset = 0;
    const brightness = 128;
    const r = new openshot.QtHtmlReader(WIDTH, HEIGHT, offset, offset, openshot.GRAVITY_CENTER,
        '<p>Hello</p>', '* {color:#ffffff; font-size:24pt;}', '#000000');
    r.Open();
    try {
        const pixels = r.GetFrame(1)?.GetPixelsBytes();
        assert.ok(pixels);
        // Some text was drawn: at least one bright pixel on the black background
        assert.ok(pixels.some((v, i) => i % BYTES_PER_PIXEL !== BYTES_PER_PIXEL - 1 && v > brightness));
    } finally {
        r.Close();
    }
});

test('encode with FFmpegWriter and read back (metadata map is iterable)', (t) => {
    const out = path.join(fs.mkdtempSync(path.join(os.tmpdir(), 'openshot-node-')), 'out.mp4');
    const bitRate = 300000;
    const r = dummyReader(1);
    r.Open();
    try {
        const w = new FFmpegWriter(out);
        try {
            w.SetVideoOptions(true, 'libx264', new Fraction(FPS, 1), WIDTH, HEIGHT, new Fraction(1, 1),
                false, false, bitRate);
        } catch {
            t.skip('libx264 not available');
            return;
        }
        w.Open();
        w.WriteFrame(r, 1, FPS); // one second
        w.Close();
    } finally {
        r.Close();
    }

    const rr = new FFmpegReader(out);
    rr.Open();
    try {
        assert.equal(rr.info.width, WIDTH);
        assert.ok(rr.info.video_length >= FPS - 1);
        const entries = [...rr.info.metadata];
        assert.ok(entries.every(([k, v]) => typeof k === 'string' && typeof v === 'string'));
        assert.equal(rr.GetFrame(1)?.GetWidth(), WIDTH);
    } finally {
        rr.Close();
        fs.rmSync(path.dirname(out), { recursive: true, force: true });
    }
});
