# ZSV browser player

The player reads ZSV video versions 4 and 3 with version 3 sound. Versions 1
and 2 are retired: convert such files again from their source. See
[stream profiles](../../ffmpeg-zsx/STREAM_PROFILES.md) and
[the sample files](public/sample/README.md).

The full snowboard demo (about 271.6 seconds, 270×480 grayscale, 25 fps) is
kept in App Storage. If it was encoded with version 1 or 2, convert it again
before rebuilding the decoder.

## Playback

- Click **Load Sample** to begin streaming; playback starts once two seconds
  of decoded audio and video are ready; about six seconds are kept ahead.
- Files made by `tools/zsv` are full-range black and white.
- Wide videos stored a quarter turned fill a portrait phone, and are shown
  upright when the screen is wider than high.
- Controls overlay the video, with centered play/pause and a 5 px seek track.
  They hide after two seconds and reappear on pointer, touch, or keyboard activity.
- Fullscreen, volume, seeking, and local ZSV files are supported.
- Web Audio schedules sound independently of video rendering. Buffered sound
  continues during video stalls; actual audio depletion requires rebuffering.
- There is no whole-file preflight validation. Packet integrity and decoder
  checks remain, but late corruption can fail after partial playback.

## Build and run

From the repository root, use Node.js 24 and pnpm:

```sh
pnpm install --frozen-lockfile
pnpm --filter @workspace/zsv-browser-player typecheck
PORT=18103 BASE_PATH=/ pnpm --filter @workspace/zsv-browser-player build
PORT=18103 BASE_PATH=/ pnpm --filter @workspace/zsv-browser-player dev
```

The generated Haxe JavaScript and WASM decoder are included. To rebuild them,
use Haxe 4.3.6 and Emscripten 4.0.8 respectively:

```sh
pnpm --filter @workspace/zsv-browser-player build:haxe
sh artifacts/zsv-browser-player/decoder/build-wasm.sh
```

The decoder build downloads pinned FFmpeg 6.1.2 and applies the repository's
custom codec patches. Codec license notices are in `decoder/LICENSES.txt`.

For the demo API:

```sh
pnpm --filter @workspace/api-server build
PORT=8080 pnpm --filter @workspace/api-server start
```

Replit artifact manifests route `/` to the player and `/api` to the API.
Outside Replit, configure a same-origin reverse proxy for `/api`; Vite alone
does not proxy that route.

## Demo storage and publishing

The 59,720,317-byte full demo is **not stored in GitHub**. In Replit App Storage,
upload the encoded file under `public/zsv/snowboard-full-gray-25fps.zsv`
and configure `DEFAULT_OBJECT_STORAGE_BUCKET_ID` for the API environment.
The supplied storage client uses Replit's managed sidecar authentication;
it is not a standalone local-cloud credential setup.

`GET /api/demo/snowboard-full.zsv` streams the stored file. Keep this response
chunked, without `Content-Length`, and do not buffer it in a reverse proxy.
The earlier fixed-length response failed on the published endpoint while
working in preview. The chunked-response change passes a full byte-for-byte
download check in preview; live verification requires republishing.

Changing GitHub does not itself republish the Replit site.

## Memory and seeking

Encoded input is limited to 256 MiB; its incremental byte cache supports replay.
WASM memory is capped at 256 MiB. The rolling decoded queue is capped at
192 MiB / 8192 records, with pull batches of at most 4 MiB / 128 outputs.
Grayscale frames transfer luma only. Web Audio buffers and canvas storage are
additional allocations, not part of the decoded-queue budget.

Seeking restarts from the key picture before the target, for files that announce
`zsv_key_seconds`. Files without it are decoded again from the beginning, and
late seeks in them can take tens of seconds. Seek generations discard obsolete
results. File replacement terminates the old worker and audio context.

## Verification

```sh
pnpm --filter @workspace/zsv-browser-player test:streaming
pnpm --filter @workspace/zsv-browser-player test:browser
```

Streaming tests cover early metadata, single-pass startup, the real WASM
decoder, backpressure, queue limits, audio, replacement, seeking, and EOF.
The 30-second grayscale fixture is included for these tests. Browser tests
require a running routed site, its full storage-backed demo, and Chromium;
see the test script for environment options. They exercise automatic playback,
overlay timing, play/pause, seeking, EOF, and malformed/replacement files.
