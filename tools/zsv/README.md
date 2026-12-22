# zsv.exe: black and white converter for phones

Standalone Windows x64 C command-line application. No Python, external
ffmpeg.exe, or FFmpeg DLL installation is required. The program links the
patched FFmpeg libraries directly.

```bat
zsv.exe "input.mp4" "output.zsv"
zsv.exe --quality 70 "input.mp4" "output.zsv"
```

| Option | Effect |
| --- | --- |
| `--quality N` | 1 to 100, default 60. Higher is larger and closer to the source. |
| `--size WxH` | Portrait box to fit in, default 480x854. |
| `--landscape` | Do not turn wide videos. |
| `--red` | Black and white, but keep vivid reds (the former look). |
| `--color` | Keep every color. |

This is lossy encoding, not lossless compression.

## What is done to the picture

- **Black and white.** Only brightness is stored, over the full 0-255 range.
  No color plane exists in the file, not even an empty one.
- **Frame rate of the source.** Every picture keeps its own time. Nothing is
  resampled to 25 fps any more, and variable frame rates stay variable.
- **Turned, never cropped.** A picture wider than high is turned a quarter
  clockwise to fill a portrait phone. Rotation metadata written by phones is
  applied first. The whole picture is fitted in the box, at its own shape, and
  is never enlarged. The browser player turns it back on a wide screen.
- **Key pictures every two seconds**, so the player can seek quickly.

Audio is stereo 44.1 kHz ZSX MDCT (step 0.016). Silent videos receive a silent
stereo track for browser compatibility.

With `--red`, hue distance from red is fully retained within 10 degrees and
feathered to gray by 15 degrees; saturation is feathered from 0.35 to 0.50.

## Inputs and safeguards

Common local MP4/MOV, MKV/WebM, AVI, MPEG, FLV, Ogg and NUT inputs.
Included video decoders: H.264, HEVC, MPEG-4, MPEG-2, MJPEG, VP8, VP9, ZSV.
Audio: AAC, MP3, Opus, Vorbis, FLAC, ALAC and common PCM formats.
AV1, encrypted/DRM content and network URLs are not supported by this build.
Download online videos separately before conversion.

The converter does not overwrite an existing destination or `.part` file.
Failed conversions remove their temporary output and exit nonzero.
Input timestamps are preserved relative to the container start; malformed
timestamp-less input is rejected. HDR tone mapping, subtitles and additional audio/video tracks are not processed. First/best
video and audio tracks only. Output may exceed the browser's 256 MiB limit
for long or complex recordings; split long recordings before conversion.

## Rebuild / relink

Run `sh tools/zsv/build-windows.sh` from a checkout of this repository on
Linux or in Git Bash on Windows, with Zig 0.14.1, curl, tar, patch, sed and
sha256sum. Without `make`, the recipe uses Python 3 and `tools/build/ffmake.py`,
which reads FFmpeg's own Makefiles.
The recipe downloads and checksum-verifies FFmpeg 6.1.2, applies the
repository codec sources and patch, then links the Windows executable.
No repository secrets or private outputs are needed.
`ZSV_CORE_SOURCE` can select a clean canonical `zsx.c` if a development
workspace's root source has unrelated experimental command-line additions.

Outputs live under `generated-artifacts/zsv-windows/`. `zsv.o` is supplied
in the release package to permit relinking against modified FFmpeg libraries.
The rebuild script's final link command can also be rerun using your own
compatible libraries. Use a new `ZSV_BUILD_ROOT` after changing codec sources
or FFmpeg configuration; existing configured build trees are reused.

## Licensing

This wrapper is LGPL-2.1-or-later. FFmpeg is built without GPL/nonfree options.
FFmpeg's LGPL v2.1 text and the application object file accompany the binary.
Corresponding wrapper, codec source, patch and reproducible build recipe are
in this repository; upstream FFmpeg source is available at
https://ffmpeg.org/releases/ffmpeg-6.1.2.tar.xz (hash pinned in the recipe).
See the repository's existing codec licensing notices as well.

## Verification

Run on Windows 11 x64 with H.264 and MPEG-4 sources: 29.97, 30, 50 fps and
variable frame rate, wide, portrait, and with phone rotation metadata. Results
were decoded with the browser's WebAssembly decoder and played in Edge.

Same pictures, black and white, previous stream version against this one:

| Clip | Version 2, quality 70 | Version 3, quality 70 | Version 3, quality 60 (default) |
| --- | --- | --- | --- |
| Animation, 404x720, 60 pictures | 1275 KB, 34.9 dB | 426 KB, 36.1 dB | 284 KB, 34.2 dB |
| Jellyfish, 360x640, 66 pictures | 1236 KB, 41.1 dB | 450 KB, 40.4 dB | 349 KB, 38.8 dB |
| Crowd, 480x854, 102 pictures | 7526 KB, 31.3 dB | 4014 KB, 33.3 dB | 2986 KB, 31.6 dB |

Sizes include sound. PSNR is measured on brightness, each version against its own
input. These are short clips; other material will differ. No phone was tested.

