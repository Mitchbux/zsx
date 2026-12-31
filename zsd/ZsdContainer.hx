package zsd;

import haxe.io.Bytes;
import haxe.io.BytesOutput;
import zsd.ZsdBinary.ZsdReader;

/**
 * ZSX3 v2: the zsx.c compressor (Zsx6) over the complete ZSDP v1 record stream.
 * ZSX3 v1 and ZSDC v1 (both ZSL1) remain readable. See ZSX3_FORMAT.md.
 */
class ZsdContainer {
  static inline var VERSION = 1; // ZSDP records, and the ZSL1 containers
  public static inline var ZSX6_VERSION = 2;
  public static inline var HEADER_BYTES = 54;

  public static function pack(archive:Bytes):Bytes {
    if (archive.length > ZsxLatest.MAX_OUTPUT_SIZE)
      ZsdBinary.fail("archive exceeds ZsxLatest's 256 MiB input bound");
    requireArchiveHeader(archive);
    // Files are joined before compression, so they share the zsx blocks.
    var compressed = compress(archive);
    if (compressed.length > ZsdBinary.MAX_BYTES - HEADER_BYTES) ZsdBinary.fail("compressed archive exceeds ZSD bounds");
    var out = new BytesOutput();
    out.writeString("ZSX3");
    ZsdBinary.u16(out, ZSX6_VERSION);
    ZsdBinary.length(out, archive.length);
    ZsdBinary.raw(out, ZsdBinary.digest(archive));
    ZsdBinary.length(out, compressed.length);
    ZsdBinary.raw(out, compressed);
    return out.getBytes();
  }

  public static function unpack(container:Bytes):Bytes {
    if (container.length > ZsdBinary.MAX_BYTES) ZsdBinary.fail("container exceeds ZSD bounds");
    var input = new ZsdReader(container);
    var magic = input.raw(4).toString();
    if (magic != "ZSX3" && magic != "ZSDC")
      ZsdBinary.fail("not a ZSX3 or legacy ZSDC container");
    var version = input.u16();
    var current = magic == "ZSX3" && version == ZSX6_VERSION;
    if (!current && version != VERSION) ZsdBinary.fail("unsupported " + magic + " container version");
    var originalLength = input.length();
    if (originalLength > ZsxLatest.MAX_OUTPUT_SIZE)
      ZsdBinary.fail("archive exceeds ZsxLatest's 256 MiB output bound");
    var originalDigest = input.raw(32);
    var compressedLength = input.length();
    if (compressedLength != container.length - HEADER_BYTES)
      ZsdBinary.fail("compressed length does not match container");
    var compressed = input.raw(compressedLength);
    input.end();
    if (magic == "ZSX3" && !current) {
      // Version 1 fixes the codec to ZSL1, never native size_t framing.
      if (compressed.length < 16 || compressed.sub(0, 4).toString() != "ZSL1")
        ZsdBinary.fail("ZSX3 v1 requires the ZSL1 codec");
      var codecLength = compressed.get(4) | (compressed.get(5) << 8) |
        (compressed.get(6) << 16) | (compressed.get(7) << 24);
      if (codecLength != originalLength)
        ZsdBinary.fail("ZSX3 and ZSL1 output lengths disagree");
    }
    var archive:Bytes = try (current ? decompress(compressed, originalLength) : ZsxLatest.decode(compressed))
    catch (e:Dynamic) throw "ZSD: decompression failed: " + Std.string(e);
    if (archive.length != originalLength) ZsdBinary.fail("decompressed length does not match container");
    if (!ZsdBinary.equals(originalDigest, ZsdBinary.digest(archive)))
      ZsdBinary.fail("decompressed digest does not match container");
    if (magic == "ZSX3") requireArchiveHeader(archive);
    return archive;
  }

  // The v2 stream is what a 64-bit zsx.exe writes for one file: for each block,
  // its u64 little-endian length, then the block. "zsx -d" reads it.
  static function compress(data:Bytes):Bytes {
    var out = new BytesOutput();
    var at = 0;
    while (at < data.length) {
      var n = data.length - at;
      if (n > Zsx6.MAX_BLOCK) n = Zsx6.MAX_BLOCK;
      var block = Zsx6.encodeBlock(n == data.length ? data : data.sub(at, n));
      for (i in 0...8) out.writeByte(i < 4 ? (block.length >>> (i * 8)) & 255 : 0);
      out.writeFullBytes(block, 0, block.length);
      at += n;
    }
    return out.getBytes();
  }

  static function decompress(stream:Bytes, length:Int):Bytes {
    var out = Bytes.alloc(length);
    var at = 0, done = 0;
    while (done < length) {
      if (stream.length - at < 8) ZsdBinary.fail("compressed stream ends short");
      var size = 0;
      for (i in 0...4) size |= stream.get(at + i) << (i * 8);
      for (i in 4...8)
        if (stream.get(at + i) != 0) ZsdBinary.fail("invalid block length");
      at += 8;
      if (size <= 0 || size > stream.length - at) ZsdBinary.fail("invalid block length");
      var n = length - done;
      if (n > Zsx6.MAX_BLOCK) n = Zsx6.MAX_BLOCK;
      out.blit(done, Zsx6.decodeBlock(stream.sub(at, size), n), 0, n);
      at += size;
      done += n;
    }
    if (at != stream.length) ZsdBinary.fail("trailing compressed bytes");
    return out;
  }

  static function requireArchiveHeader(archive:Bytes):Void {
    var input = new ZsdReader(archive);
    if (input.raw(4).toString() != "ZSDP" || input.u16() != VERSION)
      ZsdBinary.fail("ZSX3 v1 requires a ZSDP v1 archive");
    input.require(4); // Entry count; full record/digest validation precedes extraction.
  }
}