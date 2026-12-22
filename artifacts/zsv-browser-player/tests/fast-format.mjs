import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { readFileSync } from "node:fs";
import factory from "../public/decoder/zsv_decoder.js";

// Stream version 3 : gray only, source frame rate, turned, quick seeking.
const read = (path) => readFileSync(new URL(path, import.meta.url));
const m = await factory({ wasmBinary: read("../public/decoder/zsv_decoder.wasm") });
const sample = read("../public/sample/turned-gray-2997fps.zsv");

function decode(bytes, skip = 0) {
  const input = m._malloc(bytes.length);
  m.HEAPU8.set(bytes, input);
  const handle = m._zsv_open(input, bytes.length);
  const out = Array.from({ length: 9 }, () => m._malloc(4));
  const result = { frames: [], samples: 0, failed: !handle };
  if (handle) {
    result.turn = m._zsv_info(handle, 0);
    result.duration = m._zsv_info(handle, 1);
    if (skip) m._zsv_skip(handle, skip);
    for (;;) {
      const status = m._zsv_next(handle, ...out);
      if (status < 0) result.failed = true;
      if (status <= 0) break;
      const [kind, width, height, , , count, pts, data, size] = out.map((p) => m.HEAP32[p >> 2]);
      if (kind === 1) {
        assert.equal(size, width * height, "gray pictures hold no color plane");
        result.frames.push({ width, height, pts,
          hash: createHash("sha256").update(m.HEAPU8.subarray(data, data + size)).digest("hex") });
      } else result.samples += count;
      m._zsv_free(data);
    }
    m._zsv_close(handle);
  }
  out.forEach((p) => m._free(p));
  return result;
}

const all = decode(sample);
assert.equal(all.failed, false);
assert.equal(all.turn, 1);
assert.ok(Math.abs(all.duration - 9000) < 50);
assert.deepEqual([all.frames[0].width, all.frames[0].height], [180, 320], "turned, not cropped");
assert.equal(all.frames.length, 270);
const fps = (all.frames.length - 1) * 1000 / (all.frames.at(-1).pts - all.frames[0].pts);
assert.ok(Math.abs(fps - 30000 / 1001) < 0.01, `source frame rate, got ${fps}`);

// Starting late must give the very same pictures, for less work.
const target = 7000, late = decode(sample, target);
const wanted = all.frames.filter((f) => f.pts >= target);
assert.equal(late.failed, false);
assert.ok(late.frames.length < 140, `only the end is decoded, got ${late.frames.length}`);
assert.deepEqual(late.frames.filter((f) => f.pts >= target), wanted);
assert.ok(late.samples < all.samples / 2);

// Damage is reported, never shown.
const good = new Set(all.frames.map((f) => f.hash));
for (let i = 1; i <= 20; i++) {
  const bad = Uint8Array.from(sample);
  bad[Math.floor(sample.length * i / 21)] ^= 0x55;
  const result = decode(bad);
  assert.ok(result.frames.every((f) => good.has(f.hash)), `damage ${i} must not reach the screen`);
}
console.log("Fast format passed: gray only, 29.97 fps, quarter turn, exact late start, damage refused.");
