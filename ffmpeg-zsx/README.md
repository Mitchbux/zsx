# Native ZSX codecs for FFmpeg 6.1.2

Two libavcodec codecs for ZSV files:

* `zsx_dct_video`: video version 4 (default, light to decode) or 3
  (`-zsx_format 3`). `yuv420p` or `gray`, even sizes up to 4096x4096.
* `zsx_mdct_audio`: lossy MDCT sound, version 3, mono or stereo.

Versions 1 and 2, and the lossless `zsx_video` / `zsx_audio` codecs, are no
longer part of the build. The codecs do not use the repository-root `zsx.c`.
The stream layout is in [`STREAM_PROFILES.md`](STREAM_PROFILES.md).

## Build

Requirements: a C compiler (GCC or Clang), `make`, `tar`, `patch`, and `curl`
for the first source download. `nasm` is not required.

```sh
make -C ffmpeg-zsx
# or, from this directory:
JOBS=2 ./scripts/build.sh
```

The programs are `ffmpeg-zsx/bin/ffmpeg` and `ffmpeg-zsx/bin/ffprobe`.
`FFMPEG_ARCHIVE`, `FFMPEG_SOURCE_DIR`, `FFMPEG_BUILD_DIR` and `FFMPEG_BIN_DIR`
override the paths. `ZSX_STATIC_LINUX=1` (with Zig 0.14.1) links musl
statically too. The official `ffmpeg-6.1.2.tar.xz` archive is checked against
SHA-256 `3b624649725ecdc565c903ca6643d41f33bd49239922e45c9b1442c63dca4e38`
before it is patched. See `LINUX_PACKAGE_README.md` for the portable package and
[`../tools/zsv`](../tools/zsv/README.md) for the converter for phones.

## Use

A `.zsv` file is NUT with one `zsx_dct_video` and one `zsx_mdct_audio` stream
and the metadata `zsv_profile=2`:

```sh
ffmpeg-zsx/bin/ffmpeg -i input.mp4 -map 0:v:0 -map 0:a:0 -pix_fmt yuv420p \
  -c:v zsx_dct_video -zsx_quality 60 \
  -c:a zsx_mdct_audio -zsx_step 0.016 -ar 44100 -ac 2 \
  -metadata zsv_profile=2 -f nut output.zsv
```

| Option | Meaning |
|---|---|
| `-zsx_format 4\|3` | video version, default 4 |
| `-zsx_quality 1-100` | video quality, default 70 |
| `-g N` | pictures between key pictures, default 60 |
| `-zsx_step X` | audio quantisation step, default 0.016 (not a bitrate) |
| `-zsx_ms 0\|1` | mid/side stereo, default 1 |

Use `.nut`/`.zsv` only; these streams are not registered for MP4.

## Licenses

FFmpeg 6.1.2 is licensed under the GNU LGPL (see its `LICENSE.md`). The patch
and codec sources are project integration code.
