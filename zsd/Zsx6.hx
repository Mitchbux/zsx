package zsd;

import haxe.io.Bytes;

typedef Octets = cs.NativeArray<cs.types.UInt8>;
typedef Ints = cs.NativeArray<Int>;
typedef Singles = cs.NativeArray<Single>;

/** One stretch of the sorted line, coded or read on its own. */
private class Side {
  public var from:Int;
  public var n:Int;
  public var data:Octets;
  public var at:Int = 0;
  public var len:Int = -1;
  public function new(from:Int, n:Int) {
    this.from = from;
    this.n = n;
  }
}

/** The binary range coder, its mixer and the run model (zsx_run). One side each. */
private class Runs {
  var squash:Ints = new Ints(4096);
  var stretch:Ints = new Ints(4096);
  var speed:Ints = new Ints(1024);
  var a:Ints;
  var b:Ints;
  var c:Ints;
  var w:Ints = new Ints(128 * 4);
  var decoding:Bool;
  var range:Int = -1;
  // coder: low holds 41 bits, exact in a Float
  var low:Float = 0;
  var cache:Int = 0;
  var pending:Int = 1;
  // shared buffer window
  var buffer:Octets;
  public var at:Int;
  var ends:Int;
  var code:Int = 0;
  public var bad:Bool = false;

  public function new(buffer:Octets, start:Int, ends:Int, decoding:Bool) {
    this.buffer = buffer;
    this.decoding = decoding;
    this.ends = ends;
    at = start;
    var curve = [22, 36, 60, 98, 162, 267, 439, 720, 1179, 1921, 3108,
      4971, 7812, 11955, 17625, 24743, 32768, 40793, 47911, 53581, 57724, 60565,
      62428, 63615, 64357, 64816, 65097, 65269, 65374, 65438, 65476, 65500, 65514];
    for (i in 0...4096) {
      var f = i & 127;
      squash[i] = (curve[i >> 7] * (128 - f) + curve[(i >> 7) + 1] * f) >> 7;
    }
    var x = 0;
    for (p in 0...4096) {
      while (x < 4095 && squash[x] < p * 16 + 8) x++;
      stretch[p] = x - 2048;
    }
    for (i in 0...1024) speed[i] = Std.int(16384 / (i + i + 3));
    a = new Ints(2 << 20);
    b = new Ints(2 << 20);
    c = new Ints(2 << 20);
    var half = 1 << 31;
    for (i in 0...(2 << 20)) {
      a[i] = half;
      b[i] = half;
      c[i] = half;
    }
    for (i in 0...128 * 4) w[i] = 0x6000;
    if (decoding) {
      bad = ends - start < 5;
      at++; // the first byte the coder emits is the primed cache
      for (i in 0...4) code = (code << 8) | next();
    }
  }

  inline function next():Int {
    var v = 0;
    if (at < ends) v = buffer[at++];
    else bad = true;
    return v;
  }

  function carry():Void {
    var high = low >= 4294967296.0 ? 1 : 0;
    var rest = low - high * 4294967296.0;
    if (high != 0 || rest < 4278190080.0) {
      var t = cache;
      do {
        buffer[at++] = cast ((t + high) & 255);
        t = 0xFF;
      } while (--pending != 0);
      cache = Std.int(rest / 16777216.0);
    }
    pending++;
    low = (rest % 16777216.0) * 256.0;
  }

  public function flush():Void {
    for (i in 0...5) carry();
  }

  /** Codes one decision, or reads it when decoding. */
  function bit(v:Int, ia:Int, ib:Int, ic:Int, iw:Int):Int {
    var va = a[ia], vb = b[ib], vc = c[ic];
    var x = stretch[va >>> 20], y = stretch[vb >>> 20], z = stretch[vc >>> 20];
    var d = Math.floor(((x : Float) * w[iw] + (y : Float) * w[iw + 1] + (z : Float) * w[iw + 2]) / 65536.0);
    if (d > 2047) d = 2047;
    else if (d < -2047) d = -2047;
    var p = squash[d + 2048];
    if (p < 32) p = 32;
    else if (p > 65504) p = 65504;
    var bound = (range >>> 16) * p;
    if (decoding) {
      // unsigned comparison
      if ((code ^ 0x80000000) < (bound ^ 0x80000000)) {
        range = bound;
        v = 1;
      } else {
        code -= bound;
        range -= bound;
        v = 0;
      }
      while ((range >>> 24) == 0) {
        range <<= 8;
        code = (code << 8) | next();
      }
    } else {
      if (v != 0) range = bound;
      else {
        low += bound < 0 ? bound + 4294967296.0 : (bound : Float);
        range -= bound;
      }
      while ((range >>> 24) == 0) {
        range <<= 8;
        carry();
      }
    }
    var err = ((v << 16) - p) >> 1, goal = v << 22, n = 0;
    w[iw] += (x * err + 0x8000) >> 16;
    w[iw + 1] += (y * err + 0x8000) >> 16;
    w[iw + 2] += (z * err + 0x8000) >> 16;
    n = va & 1023;
    a[ia] = va + (n < 60 ? 1 : 0) + ((((goal - (va >>> 10)) >> 3) * speed[n]) & 0xFFFFFC00);
    n = vb & 1023;
    b[ib] = vb + (n < 250 ? 1 : 0) + ((((goal - (vb >>> 10)) >> 3) * speed[n]) & 0xFFFFFC00);
    n = vc & 1023;
    c[ic] = vc + (n < 250 ? 1 : 0) + ((((goal - (vc >>> 10)) >> 3) * speed[n]) & 0xFFFFFC00);
    return v;
  }

  /** A number from 1 up: its size in unary, then the bits under the leading one. */
  function number(v:Int, top:Int, tree:Int, ia:Int, ib:Int, ic:Int, iw:Int):Int {
    var size = 0, e = 0, n = 1, node = 1;
    if (!decoding)
      while ((v >> size) > 1) size++;
    while (e < top && bit(e < size ? 1 : 0, ia + e, ib + e, ic + e, iw + e * 4) != 0) e++;
    var k = e - 1;
    while (k >= 0) {
      var at = e <= tree ? 24 + (1 << e) + node : 24 + (2 << tree) + (e << 3) + (e - 1 - k < 3 ? node : 0);
      var got = bit((v >> k) & 1, ia + at, ib + at, ic + at, iw + (24 + e) * 4);
      n = n * 2 + got;
      if (e <= tree || e - 1 - k < 2) node = node * 2 + got;
      k--;
    }
    return n;
  }

  /** Codes data[from...from+n] with its ranks, or fills it when decoding. */
  public function all(data:Octets, from:Int, n:Int, rank:Octets, list:Octets):Bool {
    var lastLen = new Ints(256), meanLen = new Ints(256), lastRank = new Ints(256), meanRank = new Ints(256);
    var i = 0, ranks = 0, lens = 0, rankAt = 0, half = 1 << 20;
    while (i < n) {
      var ch:Int = list[0], len = 0;
      if (!decoding)
        while (i + len < n && (data[from + i + len] : Int) == ch) len++;
      var ql = meanLen[ch] >> 3, qr = meanRank[ch] >> 3;
      if (ql > 15) ql = 15;
      if (qr > 15) qr = 15;
      len = number(len, 24, 3,
        (ch * 16 + lastLen[ch]) << 8,
        (ql * 64 + (lens & 63)) << 8,
        ((ranks & 15) * 256 + ql * 16 + qr) << 8, 0);
      if (len < 1 || len > n - i || (decoding && bad)) return false;
      if (decoding)
        for (k in 0...len) data[from + i + k] = cast ch;
      i += len;
      var size = 0;
      while ((len >> size) > 1) size++;
      var s3 = size > 3 ? 3 : size;
      if (i < n) {
        var r = decoding ? 0 : (rank[rankAt++] : Int);
        r = number(r, 7, 7,
          half + ((ch * 8 + lastRank[ch]) << 9),
          half + (((ranks & 63) * 16 + qr) << 9),
          half + ((s3 * 256 + qr * 16 + ql) << 9), 64 * 4);
        var away = 0;
        while ((r >> away) > 1) away++;
        lastRank[ch] = away;
        meanRank[ch] += (away * 32 - meanRank[ch]) >> 3;
        ranks = (ranks << 2) | (away > 3 ? 3 : away);
        for (j in 0...r) list[j] = list[j + 1];
        list[r] = cast ch;
      }
      lastLen[ch] = s3;
      meanLen[ch] += (size * 32 - meanLen[ch]) >> 3;
      lens = (lens << 2) | s3;
    }
    return true;
  }
}

/**
 * The compressor of zsx.c (mark "ZSX6", reference/zsx6.c), ported to Haxe:
 * word dictionary, suffix sorting, then a mixed-context range coder over the
 * runs. One block is byte for byte what zsx_encode makes, header included.
 */
class Zsx6 {
  public static inline var MARK = 0x3658535A;
  public static inline var MAX_BLOCK = 0x3000000; // 48 MiB, zsx_chunk
  static inline var HEADER = 16;
  static inline var BUFFER = 0xA000000;
  static inline var TWO_SIDES = 0x100000;
  static inline var SIDES_MAX = 8;
  static inline var ROWS_MAX = 32;
  static inline var WORDS_SURE = 0x100000;

  // ---------------------------------------------------------------- helpers

  /** Shares numbered jobs between up to eight threads, the caller included. */
  public static function crew(work:Int->Void, jobs:Int):Void {
    var threads = cs.system.Environment.ProcessorCount;
    if (threads > 8) threads = 8;
    if (threads > jobs) threads = jobs;
    var failure = new Array<String>();
    var next = new Ints(1);
    next[0] = -1;
    var run = function():Void {
      try {
        while (true) {
          var job = 0;
          cs.Lib.lock(next, {
            job = next[0] + 1;
            next[0] = job;
          });
          if (job >= jobs) break;
          work(job);
        }
      } catch (e:Dynamic) {
        failure.push(Std.string(e));
      }
    };
    var started = new Array<cs.system.threading.Thread>();
    for (i in 1...threads) {
      var thread = new cs.system.threading.Thread(new cs.system.threading.ThreadStart(run));
      thread.Start();
      started.push(thread);
    }
    run();
    for (thread in started) thread.Join();
    if (failure.length != 0) throw "ZSX: " + failure[0];
  }

  /** Merge sort; the orders used here never leave two different words equal. */
  public static function sort(items:Ints, from:Int, count:Int, by:Int->Int->Int):Void {
    if (count < 2) return;
    var half = count >> 1;
    sort(items, from, half, by);
    sort(items, from + half, count - half, by);
    var left = new Ints(half);
    cs.system.Array.Copy(cast items, from, cast left, 0, half);
    var i = 0, j = from + half, o = from, end = from + count;
    while (i < half) {
      if (j < end && by(items[j], left[i]) < 0) items[o++] = items[j++];
      else items[o++] = left[i++];
    }
  }

  public static inline function put32(d:Octets, at:Int, v:Int):Void {
    d[at] = cast (v & 255);
    d[at + 1] = cast ((v >>> 8) & 255);
    d[at + 2] = cast ((v >>> 16) & 255);
    d[at + 3] = cast ((v >>> 24) & 255);
  }

  public static inline function get32(d:Octets, at:Int):Int
    return (d[at] : Int) | ((d[at + 1] : Int) << 8) | ((d[at + 2] : Int) << 16) | ((d[at + 3] : Int) << 24);

  static function crc(d:Octets, n:Int):Int {
    var table = new Ints(256);
    for (i in 0...256) {
      var c = i;
      for (j in 0...8) c = (c & 1) != 0 ? (c >>> 1) ^ 0xEDB88320 : c >>> 1;
      table[i] = c;
    }
    var r = -1;
    for (i in 0...n) r = table[(r ^ (d[i] : Int)) & 255] ^ (r >>> 8);
    return ~r;
  }

  static function sidesOf(n:Int):Int {
    var sides = Std.int(n / 0x600000);
    if (n < TWO_SIDES) return 1;
    return sides < 2 ? 2 : sides > SIDES_MAX ? SIDES_MAX : sides;
  }

  static function rowStep(n:Int):Int {
    var step = 0;
    if (n < TWO_SIDES) return 30;
    while ((n >> step) >= ROWS_MAX) step++;
    return step;
  }

  static inline function share(n:Int, s:Int, sides:Int):Int
    return Std.int((n : Float) * s / sides);

  // ---------------------------------------------------------------- sides

  static function writeSide(line:Octets, s:Side):Void {
    var n = s.n, from = s.from, runs = 0, used = 0;
    var list = new Octets(256), seen = new Octets(256);
    var rank = new Octets(n + 1);
    for (i in 0...256) list[i] = cast i;
    for (i in 0...n) {
      var c:Int = line[from + i];
      if (i == 0 || c != (line[from + i - 1] : Int)) runs++;
      if ((seen[c] : Int) == 0) {
        seen[c] = cast 1;
        used++;
      }
    }
    // walking back tells how far away the next run of the same byte is
    var k = runs - 1, i = n - 1;
    while (i >= 0) {
      var c:Int = line[from + i];
      if (i == 0 || c != (line[from + i - 1] : Int)) {
        var r = 0, held:Int = list[0];
        while (held != c) {
          var after:Int = list[++r];
          list[r] = cast held;
          held = after;
        }
        list[0] = cast c;
        rank[k--] = cast r;
      }
      i--;
    }
    var out = new Octets(n + (n >> 3) + 0x400);
    out[0] = cast (used - 1);
    for (j in 0...used) out[1 + j] = list[j];
    var coder = new Runs(out, 1 + used, out.length, false);
    coder.all(line, from, n, rank, list);
    coder.flush();
    s.data = out;
    s.len = coder.at;
  }

  static function readSide(line:Octets, s:Side):Void {
    var input = s.data, size = s.len;
    var used = size > 0 ? (input[s.at] : Int) + 1 : 0;
    s.len = -1;
    if (size < 1 + used + 5) return;
    var list = new Octets(256), seen = new Octets(256);
    for (i in 0...used) {
      var c:Int = input[s.at + 1 + i];
      if ((seen[c] : Int) != 0) return;
      seen[c] = cast 1;
      list[i] = cast c;
    }
    var k = used;
    for (i in 0...256)
      if ((seen[i] : Int) == 0) list[k++] = cast i;
    var decoder = new Runs(input, s.at + 1 + used, s.at + size, true);
    if (decoder.all(line, s.from, s.n, null, list) && !decoder.bad) s.len = size;
  }

  // ---------------------------------------------------------------- sorted

  /** zsx_sorted: compresses text[at...at+n] into out[to...], returns the size. */
  static function sorted(text:Octets, at:Int, n:Int, out:Octets, to:Int):Int {
    var step = rowStep(n), sides = sidesOf(n);
    var rows = new Ints(ROWS_MAX + 1);
    var line = new Octets(n + 1);
    var primary = 0;
    {
      var sa = new Ints(n + 1);
      primary = Zsx6Sort.transform(text, at, sa, n, rows, step);
      // the end of the data sorts first, and what comes before it is its last byte
      line[0] = text[at + n - 1];
      for (i in 0...primary) line[i + 1] = cast (sa[i] & 255);
      for (i in primary + 1...n) line[i] = cast (sa[i] & 255);
    }
    var p = to;
    put32(out, p, primary + 1);
    p += 4;
    for (i in 1...((n - 1) >> step) + 1) {
      put32(out, p, rows[i] + 1);
      p += 4;
    }
    var list = new Array<Side>();
    for (s in 0...sides) {
      var start = share(n, s, sides);
      list.push(new Side(start, share(n, s + 1, sides) - start));
    }
    crew(function(job) writeSide(line, list[job]), sides);
    for (s in 0...sides - 1) {
      put32(out, p, list[s].len);
      p += 4;
    }
    for (s in list) {
      cs.system.Array.Copy(cast s.data, 0, cast out, p, s.len);
      p += s.len;
    }
    return p - to;
  }

  /** zsx_sorted_read: rebuilds result[to...to+len] from stream[at...at+streamLength]. */
  static function sortedRead(stream:Octets, at:Int, streamLength:Int, result:Octets, to:Int, len:Int):Bool {
    if (len < 1 || len > BUFFER || streamLength < 9) return false;
    var sides = sidesOf(len), step = rowStep(len), last = (len - 1) >> step;
    var primary = get32(stream, at), p = at + 4;
    if (primary < 1 || primary > len) return false;
    if (streamLength < 4 * (last + sides)) return false;
    var row = new Ints(ROWS_MAX + 1), goal = new Ints(ROWS_MAX + 1);
    goal[0] = primary;
    for (i in 1...last + 1) {
      var v = get32(stream, p);
      p += 4;
      if (v < 1 || v > len) return false;
      goal[i] = v;
      row[i - 1] = v;
    }
    row[last] = 0;

    var line = new Octets(len + 1);
    var left = at + streamLength - p - 4 * (sides - 1);
    var from = p + 4 * (sides - 1);
    var list = new Array<Side>();
    for (s in 0...sides) {
      var start = share(len, s, sides);
      var size = s < sides - 1 ? get32(stream, p + 4 * s) : left;
      if (size < 0 || size > left) return false;
      var side = new Side(start, share(len, s + 1, sides) - start);
      side.data = stream;
      side.at = from;
      side.len = size;
      list.push(side);
      from += size;
      left -= size;
    }
    crew(function(job) readSide(line, list[job]), sides);
    for (s in list)
      if (s.len < 0) return false;

    var count = new Ints(256), base = new Ints(256), sum = 1, big = false;
    var high = new cs.NativeArray<Ints>(256), highs = new Ints(256);
    for (i in 0...len) count[(line[i] : Int)]++;
    for (i in 0...256) {
      base[i] = sum;
      sum += count[i];
      if (count[i] > (1 << 24)) {
        big = true;
        high[i] = new Ints(count[i] >> 24);
      }
      count[i] = 0;
    }
    var next = new Ints(len + 1), q = 0;
    for (i in 0...len + 1)
      if (i != primary) {
        var c:Int = line[q++];
        var r = count[c]++;
        next[i] = (r << 8) | c;
        if (r != 0 && (r & 0xFFFFFF) == 0) high[c][highs[c]++] = i;
      }
    var good = new Ints(ROWS_MAX + 1);
    crew(function(k:Int):Void {
      var start = k << step, i = k == last ? len : (k + 1) << step, r = row[k];
      while (i-- > start) {
        var x = next[r], c = x & 255, h = 0;
        result[to + i] = cast c;
        if (big)
          while (h < highs[c] && r >= high[c][h]) h++;
        r = base[c] + (x >>> 8) + (h << 24);
      }
      good[k] = r == goal[k] ? 1 : 0;
    }, last + 1);
    for (k in 0...last + 1)
      if (good[k] == 0) return false;
    return true;
  }

  // ---------------------------------------------------------------- blocks

  static function parts(text:Octets, n:Int, out:Octets):Int {
    put32(out, 0, n);
    var len = sorted(text, 0, n, out, 8);
    put32(out, 4, len);
    return 8 + len;
  }

  /** zsx_encode of 1 to MAX_BLOCK bytes. */
  public static function encodeBlock(source:Bytes):Bytes {
    var length = source.length;
    if (length < 1 || length > MAX_BLOCK) throw "ZSX: block size out of range";
    var data:Octets = source.getData();
    var words = Zsx6Words.write(data, length);
    var best:Octets = null, size = -1, coded = 0;
    if (words != null) {
      var n = words.length;
      best = new Octets(n + (n >> 3) + 0x4000);
      size = parts(words, n, best);
      coded = 1;
    }
    // a dictionary weighs on small data, so there both ways are tried
    if (size < 0 || length < WORDS_SURE) {
      var x = new Octets(length + (length >> 3) + 0x4000);
      var n = parts(data, length, x);
      if (size < 0 || n < size) {
        best = x;
        size = n;
        coded = 0;
      }
    }
    var out = Bytes.alloc(HEADER + 4 + size);
    var o:Octets = out.getData();
    put32(o, 0, length);
    put32(o, 4, size + 4);
    put32(o, 8, MARK);
    put32(o, 12, coded);
    put32(o, HEADER, crc(data, length));
    cs.system.Array.Copy(cast best, 0, cast o, HEADER + 4, size);
    return out;
  }

  static function partsRead(input:Octets, at:Int, inLength:Int, out:Octets):Int {
    var done = 0;
    while (inLength > 0) {
      if (inLength < 8) return 0;
      var part = get32(input, at), len = get32(input, at + 4);
      at += 8;
      inLength -= 8;
      if (part < 0 || len < 0 || part > out.length - done || len > inLength) return 0;
      if (!sortedRead(input, at, len, out, done, part)) return 0;
      done += part;
      at += len;
      inLength -= len;
    }
    return done;
  }

  /** zsx_decode of one block that must give exactly expected bytes. */
  public static function decodeBlock(block:Bytes, expected:Int):Bytes {
    var bad = "ZSX: damaged or unsupported block";
    if (block.length < HEADER + 5) throw bad;
    var data:Octets = block.getData();
    var length = get32(data, 0), streamLength = block.length - HEADER;
    var words = get32(data, 12);
    if (get32(data, 8) != MARK || length != expected || length < 1 || length > MAX_BLOCK ||
        get32(data, 4) != streamLength || (words != 0 && words != 1)) throw bad;
    var plain = Bytes.alloc(length);
    var target:Octets = plain.getData();
    var ok = false;
    if (words == 0)
      ok = partsRead(data, HEADER + 4, streamLength - 4, target) == length;
    else {
      // coded words are only kept when they are shorter than the data
      var text = new Octets(length + 1);
      var n = partsRead(data, HEADER + 4, streamLength - 4, text);
      ok = n > 0 && Zsx6Words.read(text, n, target);
    }
    if (!ok || crc(target, length) != get32(data, HEADER)) throw bad;
    return plain;
  }
}
