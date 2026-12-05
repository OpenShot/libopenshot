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

const mediaDir = process.env.OPENSHOT_TEST_MEDIA_DIR ?? path.resolve(__dirname, '..', '..', '..', '..', '..', 'examples');

function dummyReader(seconds = 2.0): DummyReader {
    return new DummyReader(new Fraction(30, 1), 320, 240, 44100, 2, seconds);
}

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
    const fps = new Fraction(30000, 1001);
    assert.equal(fps.num, 30000);
    assert.equal(fps.den, 1001);
    assert.equal(fps.toString(), '30000:1001');
    assert.ok(Math.abs(+fps - 29.97) < 0.001);
    assert.ok(Math.abs(fps.valueOf() * 2 - 59.94) < 0.001);
    assert.deepEqual(fps.GetMap(), { num: 30000, den: 1001 });
    assert.equal(JSON.stringify(fps), '{"den":1001,"num":30000}');
    assert.equal(fps.multiply(new Fraction(2, 1)).toString(), '60000:1001');
    assert.equal(fps.divide(new Fraction(1, 2)).toString(), '60000:1001');
    // std::pair / std::vector / std::map constructor overloads
    assert.equal(new Fraction([24, 1]).ToInt(), 24);
    assert.equal(new Fraction({ num: 25, den: 1 }).ToInt(), 25);
    // integers in containers must be whole numbers in range (no overload matches)
    assert.throws(() => new Fraction([24.5, 1]), /Illegal arguments/);
    assert.throws(() => new Fraction({ num: NaN, den: 1 }), /Illegal arguments/);
    assert.throws(() => new Fraction([2 ** 31, 1]), /Illegal arguments/);
});

test('reader frames are typed Frame objects with pixel Buffers', () => {
    const r = dummyReader();
    r.Open();
    try {
        assert.equal(r.info.width, 320);
        assert.equal(r.info.fps.ToInt(), 30);
        const f = r.GetFrame(1);
        assert.ok(f instanceof Frame);
        assert.equal(f.number, 1);
        assert.equal(f.GetWidth(), 320);
        assert.equal(f.GetHeight(), 240);
        const bpl = f.GetBytesPerLine();
        assert.equal(bpl, 320 * 4);
        const pixels = f.GetPixelsBytes();
        assert.ok(Buffer.isBuffer(pixels));
        assert.equal(pixels.length, bpl * 240);
        const row = f.GetPixelsRowBytes(10);
        assert.ok(Buffer.isBuffer(row));
        assert.equal(row.length, bpl);
        assert.throws(() => f.GetPixelsRowBytes(10_000), RangeError);
    } finally {
        r.Close();
    }
});

test('JS-created frames can be shared with C++ (shared_ptr)', () => {
    const cache = new CacheMemory(10);
    for (let i = 1; i <= 3; i++) cache.Add(new Frame(i, 64, 48, '#ff0000'));
    const back = cache.GetFrame(2);
    assert.ok(back);
    assert.equal(back.GetWidth(), 64);
    assert.equal(back.number, 2);
    const frames = cache.GetFrames();
    assert.equal(frames.length, 3);
    assert.ok(frames.every((f) => f instanceof Frame));
    assert.equal(cache.GetFrame(99), null);

    // Survives the JS wrapper being garbage collected
    const gc = (globalThis as { gc?: () => void }).gc;
    if (gc) {
        gc();
        assert.equal(cache.GetFrame(1)?.GetHeight(), 48);
    }
});

test('timeline with clips and effects', () => {
    const t = new Timeline(320, 240, new Fraction(30, 1), 44100, 2, openshot.LAYOUT_STEREO);
    const r = dummyReader();
    const c = new Clip(r);
    c.Layer(1);
    c.Position(0.0);
    const blur = new Blur();
    c.AddEffect(blur);
    t.AddClip(c);
    try {
        const clips = t.Clips();
        assert.ok(Array.isArray(clips));
        assert.equal(clips.length, 1);
        assert.ok(clips[0] instanceof Clip);
        assert.equal(clips[0].Id(), c.Id());
        const effects = c.Effects();
        assert.equal(effects.length, 1);
        assert.ok(effects[0] instanceof openshot.EffectBase);

        t.Open();
        const f = t.GetFrame(1);
        assert.ok(f instanceof Frame);
        assert.equal(f.GetWidth(), 320);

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
    kf.AddPoint(1, 0.0);
    kf.AddPoint(30, 1.0);
    assert.equal(kf.GetCount(), 2);
    assert.ok(kf.GetValue(15) > 0 && kf.GetValue(15) < 1);

    const points = new PointsVector();
    points.add(new Point(1, 10));
    points.add(new Point(10, 20));
    assert.deepEqual([...points].map((p) => p.co.Y), [10, 20]);
    assert.equal(new Keyframe(points).GetValue(10), 20);
});

test('native C++ exceptions become JS errors', () => {
    assert.throws(() => new FFmpegReader('/nonexistent/file.mp4'), /could not open media file/);
    const t = new Timeline(320, 240, new Fraction(30, 1), 44100, 2, openshot.LAYOUT_STEREO);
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
    assert.ok(p1.info.width > 0);
    assert.ok(p1.isEqual(p1));
    assert.equal(p1.isLessThan(p2), p2.isGreaterThan(p1));
});

test('Qt text rendering with InitQtApplication', () => {
    assert.equal(typeof openshot.InitQtApplication(), 'boolean');
    assert.equal(openshot.InitQtApplication(), false); // already created

    const r = new openshot.QtHtmlReader(320, 240, 0, 0, openshot.GRAVITY_CENTER,
        '<p>Hello</p>', '* {color:#ffffff; font-size:24pt;}', '#000000');
    r.Open();
    try {
        const pixels = r.GetFrame(1)?.GetPixelsBytes();
        assert.ok(pixels);
        // Some text was drawn: at least one bright pixel on the black background
        assert.ok(pixels.some((v, i) => i % 4 === 0 && v > 128));
    } finally {
        r.Close();
    }
});

test('encode with FFmpegWriter and read back (metadata map is iterable)', (t) => {
    const out = path.join(fs.mkdtempSync(path.join(os.tmpdir(), 'openshot-node-')), 'out.mp4');
    const r = dummyReader(1.0);
    r.Open();
    try {
        const w = new FFmpegWriter(out);
        try {
            w.SetVideoOptions(true, 'libx264', new Fraction(30, 1), 320, 240, new Fraction(1, 1), false, false, 300000);
        } catch {
            t.skip('libx264 not available');
            return;
        }
        w.Open();
        w.WriteFrame(r, 1, 30);
        w.Close();
    } finally {
        r.Close();
    }

    const rr = new FFmpegReader(out);
    rr.Open();
    try {
        assert.equal(rr.info.width, 320);
        assert.ok(rr.info.video_length >= 29);
        const entries = [...rr.info.metadata];
        assert.ok(entries.every(([k, v]) => typeof k === 'string' && typeof v === 'string'));
        assert.equal(rr.GetFrame(1)?.GetWidth(), 320);
    } finally {
        rr.Close();
        fs.rmSync(path.dirname(out), { recursive: true, force: true });
    }
});
