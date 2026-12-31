# ZSX

## Current ZSV browser demo

The new browser player lives in [`artifacts/zsv-browser-player`](artifacts/zsv-browser-player).
It plays the full snowboard recording (about 4 minutes 32 seconds) in 270×480
portrait grayscale at 25 fps with stereo audio. After **Load Sample**, playback
starts automatically once two seconds are buffered. Controls appear over the video,
with a centered play/pause button, a 5 px seek bar, and a two-second auto-hide timer.
Fullscreen, volume, seeking, and local ZSV2 file playback are supported.

Decoding is incremental in a WebAssembly worker, without a whole-file validation
pass. Buffered audio continues independently during video stalls; corruption found
later in a recording can fail after playback has started. Seeking is quick
in files made by the current converter; older ones are decoded again from the start.

[`tools/zsv`](tools/zsv/README.md) converts any video for it: true black and white,
the frame rate of the source, and wide videos turned a quarter instead of cropped.

The full demo is served from App Storage by `artifacts/api-server`, not committed
to GitHub. See the [player setup guide](artifacts/zsv-browser-player/README.md)
for build commands, storage setup, and current limits. The API uses a chunked
response for the large demo; that publishing fix still needs live verification
after republishing.

ZSX is a lossless file compressor with compatible implementations in Haxe/JavaScript and portable C.

- The Haxe build provides the browser application, Web Workers, and the archive API.
- The C build provides a standalone command-line program for creating and extracting stored `.zsx` archives.
- Both implementations read and write the portable `ZSX1` archive format.

## Source components

- **Zsd / ZSX3:** [`zsd/README.md`](zsd/README.md), root `Zsd.hx`, and
  `tools/zsd/`. The public standalone C# source is `outputs/Zsd.cs`.
  Credentials are not included; private key-embedded builds must remain private.
- **Haxe Shrink:** `Shrink.hx`, `BitReader.hx`, `BitWriter.hx`, the other root
  Haxe sources and build configurations.
- **FFmpeg / ZSV2:** [`ffmpeg-zsx/README.md`](ffmpeg-zsx/README.md) documents
  the custom codec sources, FFmpeg 6.1.2 patches and builds.
  See [`ffmpeg-zsx/LINUX_PACKAGE_README.md`](ffmpeg-zsx/LINUX_PACKAGE_README.md)
  for H.264/AAC MP4 conversion and the portable Linux build.

FFmpeg codec binaries and large demo media are generated separately, not
committed here. The source build verifies and downloads the pinned FFmpeg
release before applying the included patches.

## Zsd: compressed upload and download (.NET Framework 4.0)

`Zsd.hx` is the command-line application written in Haxe. Its generated
[`outputs/Zsd.cs`](outputs/Zsd.cs) is one self-contained C# source file:
compile it with the .NET Framework 4.0 C# compiler, without Haxe or third-party
runtime DLLs on the destination machine.

```bat
cd outputs
C:\Windows\Microsoft.NET\Framework\v4.0.30319\csc.exe /target:exe /out:Zsd.exe Zsd.cs
Zsd.exe pack --output backup.zsd "C:\MyFolder"
Zsd.exe unpack backup.zsd --output restored
Zsd.exe upload "C:\MyFolder" "C:\Logs\*.txt"
Zsd.exe get ENTRY_ID
```

[`outputs/Zsd.obf.cs`](outputs/Zsd.obf.cs) is the compact distribution source. It removes comments and Haxe `#line` mappings and minifies whitespace. Keep `outputs/Zsd.NOTICES.txt` with it when distributing.

New packs/uploads write **ZSX3 v2**: all files are concatenated into one
deterministic tar-like ZSDP v1 record stream (not POSIX tar), then compressed
with the current `zsx.c` compressor in blocks up to 48 MiB. ZSX3 v1 and legacy
ZSDC v1 archives remain readable, but older Zsd builds cannot read v2. Native
ZSX2 remains a separate archive format, not a Zsd input format. See [ZSX3 wire bytes](ZSX3_FORMAT.md).
Short.io `originalURL` values are exactly `https://pex.wf/#` plus standard Base64;
the configured shortening domain remains separate, and old carriers remain readable.
Downloads validate and decompress the archive before extraction. Folder structure
and empty directories are preserved. Quoted wildcards are expanded by Zsd.
See [Zsd usage, limits, and protocol](zsd/README.md) for details.

**Defaults (shareable build):** Short.io on **pex.s.gy**, with `SHORT_IO_API_KEY`
supplied securely in the runtime environment (not embedded). `zsd upload file1 folder2`
prints a bare root path, usable as `zsd get SAME_ID`. `get` extracts into the
**current directory**, retaining unrelated files; overwrites require `--force`.
Use `--output DIR` to choose another destination. Domain priority is explicit
`--domain` > `SHORT_IO_DOMAIN` > compiled `pex.s.gy`, so standalone binaries need
no domain environment variable. Custom-domain uploads print full
`zsd-sio-v1:domain:path` references: these use their own domain, ignoring env/default
domain, and reject a conflicting explicit `--domain`. Bare old is.gd IDs need
`--provider legacy`; old full Short.io references and old carriers remain readable.

**Privacy and durability:** URL entries are public, not encrypted, and not
guaranteed storage. Invoking `upload` is consent: there is no blocking prompt or
required public-upload flag (the old flag remains accepted for compatibility).
Do not use this for confidential files or as your only backup.

To regenerate the C# file, install Haxe, `hxcs` (`haxelib install hxcs`), and Mono,
then run `./tools/zsd/build-zsd.sh`. The build validates both C# 4 syntax and the
.NET 4.0 reference assemblies. Source and runtime notices are embedded in the
generated file.

An explicitly requested **private** source/executable build is also available:
`bash tools/zsd/build-private-zsd.sh`. It consumes the already-configured
`SHORT_IO_API_KEY` only at build time and writes `privateZsd.cs`, `Zsd.exe`, and
`zsd-private-net40.zip` beneath the git-ignored `outputs/private-zsd/`.
Both private source and executable deliberately contain the literal credential;
any recipient can extract and use it. Keep them private; never upload them via Zsd.
The private executable does not look up or fall back to a runtime API-key variable.
Changing the environment or rebuilding does not revoke keys in older copies:
revoke/rotate the old key at Short.io, then rebuild and replace private copies.
The script also regenerates the separate, credential-free
`outputs/zsd-net40-source.zip` from an explicit public file list and checks every
entry before replacement. See [private build details](zsd/README.md#private-embedded-credential-build).

### Updated native ZSX compatibility

The latest supplied native C source is preserved verbatim in
[`reference/zsx-latest.c`](reference/zsx-latest.c). Its Haxe port is
[`ZsxLatest.hx`](ZsxLatest.hx), used by Zsd. The newer native format has a
different chunk header, so it is kept separate from existing `ZSX1` and ZSV
formats. New portable byte-stream encodes use `ZSL1`; old readers and media
codecs have not been replaced. See [format details](ZSX_LATEST_FORMAT.md).

## Archive compatibility

### Native high mode: character-frequency word hashes

The portable native CLI supports `zsx -h INPUT [OUTPUT]`. Bare `zsx -h` and
`zsx --help` still show help. This is a reversible word-dictionary transform,
not the supplied Windows sample's repeated compression of already-coded bytes:

1. Count character/byte frequencies across the whole original chunk.
2. Find recurring words and assign compact hashes derived from their characters.
3. Emit hash tokens for dictionary hits. On a hash collision, emit an explicit
   dictionary-reference event that replaces the slot's mapping; the decoder
   performs exactly the same replacement.
4. Pass the **entire** dictionary, hash-token stream, and collision events through
   the unchanged baseline ZSX predictor.
5. Compare full encoded chunk sizes. Keep ordinary ZSX if the hash candidate is
   not strictly smaller.

```sh
make
./zsx -h document.txt document.high.zsx
./zsx -d document.high.zsx restored.txt
```

An archive using any hash-transformed chunk has a distinct `ZSH1` magic. Its
16-byte archive header is otherwise the same as `ZSX1`; bit 31 of each encoded
chunk-length field marks hash-transformed chunks. The stored chunk is still
baseline ZSX compressed data, decoded first and then passed through the inverse
dictionary transform. Unmarked chunks decode normally. When no hash candidate
wins, the result is byte-identical to ordinary `ZSX1`.

This mode currently belongs to the **native CLI**. Older ZSX1-only readers,
the browser codecs, and Zsd do not decode `ZSH1`; their existing formats and
behavior are unchanged.

New archives use fixed-width little-endian fields, so they can be exchanged between 32-bit and 64-bit systems:

```text
4 bytes   "ZSX1"
u32 LE    original file length
u32 LE    chunk count
u32 LE    flags (currently zero)

for each chunk:
  u32 LE  encoded chunk length
  bytes   encoded chunk
```

Each uncompressed chunk is at most 12 MiB. A chunk contains its own 16-byte header:

```text
u32 LE    original chunk length
u32 LE    range-stream or raw-data length
i32 LE    literal count, or -1 for an uncompressed chunk
u32 LE    CRC placeholder (currently zero)
```

The Haxe decoder also accepts archives produced by the older C sample, which placed a native 32-bit or 64-bit `size_t` before each encoded chunk. The portable C program only writes `ZSX1`.

## Building the Haxe/JavaScript programs

### Requirements

- [Haxe](https://haxe.org/) 4.x
- .NET 8 for the legacy `zsxe.js` finalization step in the complete build
- Python 3 only if you want to serve the static browser application locally

No additional Haxelib package is required for the JavaScript codec.

### Complete browser build

On Linux, macOS, or a Unix-like shell:

```sh
chmod +x build.sh
./build.sh
```

The build creates:

| Output | Purpose |
|---|---|
| `public/zsx.js` | Browser interface |
| `public/zsx_worker.js` | Archive decompression worker |
| `public/zsx_chunk_worker.js` | Reusable compression worker for one 12 MiB chunk |
| `public/zsxe.js` | Legacy finalized encoder bundle |

The equivalent core Haxe commands are:

```sh
haxe buildjs.hxml
haxe -m ZsxWorker -js zsx_worker.js
haxe -m ZsxChunkWorker -js zsx_chunk_worker.js
```

`build.sh` additionally builds the .NET finalizer, creates `zsxe.js`, and copies browser files into `public/`.

### Run the browser application

After building:

```sh
python -m http.server 5000 --directory public
```

Open `http://localhost:5000/`. Compression downloads `original-name.zsx`; decompression removes the `.zsx` suffix from the downloaded filename.

Browser compression reads the source through `File.slice()` and transfers independent chunks to reusable workers. The worker count and accepted input size are limited according to reported device memory.

## Building the C program

`zsx.c` is a self-contained C11 program. It does not require Haxe or Node.js.

### Linux and macOS

Using the Makefile:

```sh
make
```

Or directly:

```sh
cc -O2 -Wall -Wextra -Wpedantic -std=c11 zsx.c -o zsx
```

### Windows with MinGW-w64

From a MinGW-w64 shell:

```sh
gcc -O2 -Wall -Wextra -Wpedantic -std=c11 zsx.c -o zsx.exe
```

The Windows implementation uses binary file mode and `MoveFileEx` when replacing a completed destination.

### C command-line usage

Compress a file:

```sh
./zsx input.bin
```

This creates `input.bin.zsx`. An explicit destination may be supplied:

```sh
./zsx input.bin archive.zsx
```

Decompress a stored archive:

```sh
./zsx -d archive.zsx
```

The default output removes the final `.zsx` suffix. If the input has no `.zsx` suffix, `.out` is appended. An explicit destination may also be supplied:

```sh
./zsx -d archive.zsx restored.bin
```

Show command help:

```sh
./zsx --help
```

Compression and decompression are separate operations. The CLI writes a persistent archive and does not immediately decode it as an internal round-trip.

## Compression process

### 1. Split the file into independent chunks

The file is divided into chunks of at most 12 MiB. Independent chunks provide:

- bounded codec memory;
- corruption boundaries;
- browser compression in parallel workers;
- streaming file I/O in the C CLI.

Predictor state is reset at every chunk boundary.

### 2. Build a frequent-pair dictionary

The encoder counts aligned two-byte values and ranks the most frequent pairs. Pairs occurring fewer than the minimum threshold are discarded, and at most 255 ranks are retained.

A retained pair is represented as one token. Other input bytes remain literal tokens. The ranked dictionary is stored at the beginning of the range stream so the decoder can rebuild the same token mapping.

### 3. Predict the next token

ZSX grows its models while processing tokens. Nothing model-specific has to be stored in the archive.

For every token, the encoder records whether it is a pair rank or a literal byte and then tries two deterministic predictions:

1. A hashed order-3 context predicts from the three preceding tokens.
2. If that prediction misses or has no history, an exact order-2 table predicts from the two preceding tokens.

Only the hit or miss decision is range-coded when a prediction exists. A successful prediction therefore does not require the token itself to be written.

### 4. Encode unpredictable tokens

When both predictors miss, the token is encoded one bit at a time through an adaptive binary tree. A deeper tree is selected using recent context, while a shallower byte model supplies initial probabilities for contexts that have not been visited.

All probabilities use 11-bit fixed-point integers. After every decision, the selected probability moves one-sixteenth of the remaining distance toward the observed bit. Encoder and decoder perform the same updates in the same order.

### 5. Range-code the decisions

The adaptive decisions and literal bits are written into one binary range-coded stream:

- a 32-bit range identifies the current interval;
- a 64-bit low value preserves carry information;
- pending `0xFF` bytes are resolved by carry propagation;
- five final carry steps terminate the stream.

The decoder rejects truncated streams, appended data, inconsistent literal counts, invalid pair ranks, and noncanonical terminal states.

### 6. Use raw fallback when compression does not help

If the range-coded payload is not smaller than the original chunk, ZSX stores the chunk verbatim and writes a literal count of `-1`. Incompressible input therefore grows only by archive and chunk framing rather than by a larger coded representation.

### 7. Assemble the portable archive

The encoded chunks are placed in order under the `ZSX1` archive header. The original length and expected chunk count let the decoder validate the archive before allocating or producing the final output.

## Decompression process

For each chunk, the decoder:

1. validates archive and chunk lengths;
2. copies a raw-fallback chunk directly, or initializes the range decoder;
3. restores the frequent-pair dictionary;
4. recreates the same adaptive prediction models from decoded decisions;
5. expands pair-rank tokens back to their original two bytes;
6. verifies the declared output length, literal count, and range-stream termination.

Chunks are concatenated in archive order. The C program writes decoded chunks incrementally. The browser validates the complete archive and enforces its configured output limit before allocating the output buffer.

## Safe output handling

The C CLI writes to a newly created temporary file beside the requested destination. It replaces the destination only after the whole operation, validation, and file close succeed.

This prevents a malformed archive or failed compression from destroying an existing destination. Input/output aliases through hard links or symbolic links are rejected.

## Current limits

- Portable `ZSX1` stores the total original length as a 32-bit unsigned value.
- Browser decoding currently limits restored output to 256 MiB.
- Browser compression applies lower device-dependent safety limits.
- Each individual chunk is at most 12 MiB.
- The CRC field is reserved and must currently be zero.