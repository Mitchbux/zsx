# Stream profiles

ZSV is video version **4** (default) or **3**, with sound version **3**, in a
NUT container. These sources write and read nothing else. Versions 1 and 2 are
retired: convert such files again from their source.

## Video (`ZSXD`)

Extradata, 16 bytes: `ZSXD`, version (3 or 4), pixel format 0, quality 1-100,
gray flag (1: brightness only, full range, `gray` output), width and height
(LE uint32). Sizes are even, up to 4096x4096.

Every packet starts with 16 bytes:

| Offset | Meaning |
|---|---|
| 0 | ASCII `ZSXD` |
| 4 | Version, 3 or 4, as in the extradata |
| 5 | 1 when predicted from the previous picture, 0 for a key picture |
| 6 | Quality |
| 7 | Zero |
| 8 | Pictures since the key picture (uint32) |
| 12 | CRC-32 of bytes 0-11 and the payload (uint32) |

A missing or out of order picture is refused until the next key picture. What
the coder has learned is kept from picture to picture and forgotten at each key
picture, so a key picture is a true starting point. Everything after the source
is integer arithmetic: the decoder rebuilds exactly the pictures the encoder
predicted from, on every machine.

## Version 3: the fast ZSX coder

`src/zsx_fast_video.c`, shared with the sound. It is the prediction half of the
fast ZSX compressor: a range coder, fast and slow adaptive bit counters, and a
small logistic mixer that weighs three guesses for every bit. Pictures use 16x16
blocks, copied with half-pixel motion or predicted from their neighbours, an 8x8
integer transform, and an edge filter. `-zsx_format 3` writes it, for players
without version 4.

## Version 4: pictures that are light to decode

`src/zsx_light_video.c`, the default. The work was moved from the decoder to the
encoder, which takes three to six times as long as for version 3.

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

## Sound (`ZSXM`), version 3

MDCT with 1024 frequencies and a sine window, mono or stereo (mid/side by
default), 1 to 16384 samples per packet. Packets are independent of each other.
Extradata, 16 bytes: `ZSXM`, 3, sample format (float), channel order, channel
count, channel mask (LE uint64).

Every packet starts with 44 bytes (integers little-endian): `ZSXM`, version 3,
flags (1: mid/side), channel count, channel order, then sample count (offset 8),
MDCT frame count (12), 1024 (16, uint16), zero (18, uint16), quantisation step
(20, float32), channel mask (24, uint64), number of levels (32), payload length
(36) and the CRC-32 of the whole packet with this field zeroed (40). The payload
holds the frequency levels, coded by the fast ZSX coder.

## Container metadata

`zsv_profile=2` (the number of the container profile, not a stream version).
Optional and informative: `zsv_turn` (1: turned a quarter clockwise for
portrait screens), `zsv_key_seconds` (longest time between key pictures),
`zsv_duration_ms` (length announced by the source).
