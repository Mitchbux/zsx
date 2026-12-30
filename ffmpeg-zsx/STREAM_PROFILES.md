# Stream profiles

New files use version **3**, described at the end. Versions 1 and 2 stay readable.

# Video entropy profiles, versions 1 and 2

ZSXD video version **1** remains read-only compatible and accepts only production
ZSX1 chunks. New encodes use ZSXD version **2**, in both extradata and every
packet. The decoder requires these versions to agree. Audio is unchanged.
Packet integrity CRC and reconstructed-frame CRC still cover every frame.
Browser playback still validates the entire recording before reporting metadata
or enabling playback; the worker's bounded-buffer protocol is unchanged.

Version 2 accepts either an unchanged ZSX1 baseline chunk or a ZSE1 chunk.
ZSX1 begins with an original length at most 12 MiB, so it cannot collide with
the four-byte ASCII `ZSE1` discriminator. A version-1 decoder never dispatches
to ZSE1. Unknown profiles, flags, versions, lengths and pass counts fail.

## ZSE1 envelope (all integers little-endian uint32)

| Offset | Meaning |
|---|---|
| 0 | ASCII `ZSE1` (entropy envelope version 1) |
| 4 | Profile: 1 byte/16-bit hash; 2 byte/20-bit; 3 two-candidate/16-bit; 4 two-candidate/20-bit |
| 8 | Original byte length, at most 12 MiB |
| 12 | Exact payload length |
| 16 | Literal miss count, or `0xffffffff` for stored bytes |
| 20 | Pass count; must be exactly 1 |
| 24 | Payload |

These profiles preserve the uploaded predictors' probability updates and hash
arithmetic. They do **not** implement uploaded ZSC2 archive framing, recursive
passes, or its 24-bit default hash. Production ZSX1's fourth word remains zero;
it must never be interpreted as the uploaded pass count.

The encoder tries ZSX1, byte/16, and two-candidate/16 sequentially, comparing
complete chunks including envelopes. Ties retain the baseline. Optional-trial
allocation failure retains an already-valid result. Profiles 2 and 4 are
explicit library options with decoding support, not default encoding trials.
No packet grows beyond the baseline's raw length + 16-byte maximum.

## Safety and ownership

The portable streaming library uses checked allocations, no process exits,
no global predictor state, strict range EOF/initial/terminal-code checks and
exact literal counts. Return values are 0, -1 (invalid) and -2 (OOM); error
returns leave caller outputs untouched. Streaming outputs use ordinary `free`.
The bridge's outputs instead use `zsx_ffmpeg_free`.

Compile the legacy core with `-DZSX_LIBRARY`: the FFmpeg bridge supplies a
thread-local allocation scope capped at 112 MiB per call and recovers via
setjmp from legacy unchecked allocations, freeing partially built tables.
This excludes standalone CLI/archive features from the media library.
New models require under 39 MiB of tables; trials run sequentially. Total
playback memory additionally includes compressed input, frames, audio and
FFmpeg state. WASM retains its 128 MiB maximum with non-aborting malloc.



# Version 3: the fast ZSX coder

Video (`ZSXD`) and audio (`ZSXM`) version 3 share `src/zsx_fast_video.c`. It is
the prediction half of the fast ZSX compressor: a range
coder, fast and slow adaptive bit counters, and a small logistic mixer that weighs
three guesses for every bit. The sorting half (BWT) was tried on the same
coefficients and produced larger files, so it is not used here.

For pictures, everything after the source is integer arithmetic. The decoder therefore
rebuilds exactly the pictures the encoder predicted from, on every machine.

## Video

Extradata, 16 bytes: `ZSXD`, version 3, pixel format 0, quality 1-100, gray flag
(1: brightness only, full range, `gray` output), width and height (LE uint32).

Every packet starts with 16 bytes:

| Offset | Meaning |
|---|---|
| 0 | ASCII `ZSXD` |
| 4 | Version, 3 |
| 5 | 1 when predicted from the previous picture, 0 for a key picture |
| 6 | Quality |
| 7 | Zero |
| 8 | Pictures since the key picture (uint32) |
| 12 | CRC-32 of bytes 0-11 and the payload (uint32) |

A missing or out of order picture is refused until the next key picture.
Pictures use 16x16 blocks, copied with half-pixel motion or predicted from their
neighbours, an 8x8 integer transform, and an edge filter. What the coder has
learned is kept from picture to picture and forgotten at each key picture, so a
key picture is a true starting point.

## Audio

Same transform, header, step and CRC as version 2, with 3 in the version byte.
The payload holds the frequency levels coded one by one; the raw length field
counts levels. Packets stay independent of each other.

## Container metadata

`zsv_profile=2` is unchanged. Optional and informative: `zsv_turn` (1: turned a
quarter clockwise for portrait screens), `zsv_key_seconds` (longest time between
key pictures), `zsv_duration_ms` (length announced by the source).

`-zsx_format 2` on either encoder writes files for older players.

# Version 4: pictures that are light to decode

Video only, the default since it exists; sound stays at version 3. Versions 1 to
3 are still read. A player older than version 4 refuses these files, and
`-zsx_format 3` still writes for it. The extradata and the packet header are the
ones of version 3 with 4 in the version byte. The code is `src/zsx_light_video.c`.

The work was moved from the decoder to the encoder, which takes three to six times
as long as for version 3.

- **Symbols.** A block that only follows its neighbours is one symbol. A
  coefficient is one symbol too, for the zeroes before it and its size, plus a
  flat sign bit. Each symbol is one table look-up (rANS, 11-bit frequencies,
  32-bit state, 16 bits read at a time). Version 3 weighs three guesses for each
  bit instead.
- **Tables** follow the symbols seen, on both sides alike, at the end of a row of
  blocks. They start over at each key picture.
- **Motion** by quarters of a pixel through four neighbours, for a 16x16 block or
  each of its 8x8 quarters. Chroma is interpolated from two by two pixels.
- **Transform** is the 8x8 one of H.264: additions and shifts on 16 bits.
- **Edge filter** as in version 3, left out between untouched blocks whose
  vectors are less than one pixel apart.

The decoder uses integers only. The payload is the size of the symbols (LE uint32),
the symbols, then the flat bits. A picture is refused unless both parts are used
up exactly and the rANS state ends on 65536.
