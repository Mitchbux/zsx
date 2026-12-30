# Sample files

Both fixtures use sound version 3.

## `snowboard-gray-25fps.zsv`

30 seconds (source 00:30–01:00) at 270×480, grayscale, 25 fps, stereo 44.1 kHz,
video **version 4**, quality 70. It was re-encoded from the earlier encode of
the same excerpt, so it is a test fixture, not a quality reference.
`tests/incremental-streaming.mjs` uses it.

## `turned-gray-2997fps.zsv`

A synthetic test pattern (`testsrc2` 320x180, 30000/1001 fps, 9 seconds, `sine`
440 Hz) converted by `tools/zsv`, video **version 3**, turned a quarter.
`tests/fast-format.mjs` uses it.

## Making a file

See [`ffmpeg-zsx/README.md`](../../../../ffmpeg-zsx/README.md) or
[`tools/zsv`](../../../../tools/zsv/README.md).
