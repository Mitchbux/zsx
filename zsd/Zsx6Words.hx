package zsd;

import zsd.Zsx6.Octets;
import zsd.Zsx6.Ints;
import zsd.Zsx6.Singles;

private class Words {
  public var at:Ints;    // where each word was first met, in any case
  public var len:Ints;
  public var count:Ints;
  public var code:Ints;
  public var slot:Ints;
  public var mask:Int;
  public var room:Int;
  public var total:Int = 0;

  public function new(room:Int) {
    this.room = room;
    var bits = 1;
    while ((1 << bits) < room * 2) bits++;
    mask = (1 << bits) - 1;
    slot = new Ints(mask + 1);
    at = new Ints(room);
    len = new Ints(room);
    count = new Ints(room);
    code = new Ints(room);
  }

  /** Finds a word or makes room for it, -1 if there is none left. */
  public function find(data:Octets, s:Int, n:Int):Int {
    var h = n;
    for (i in 0...n) h = (h + ((data[s + i] : Int) | 32)) * 0x2F0B4C47;
    h = (h ^ (h >>> 15)) & mask;
    var id = slot[h] - 1;
    while (id >= 0) {
      if (len[id] == n) {
        var a = at[id], i = 0;
        while (i < n && (((data[a + i] : Int) ^ (data[s + i] : Int)) & ~32) == 0) i++;
        if (i == n) return id;
      }
      h = (h + 1) & mask;
      id = slot[h] - 1;
    }
    if (total >= room) return -1;
    id = total++;
    at[id] = s;
    len[id] = n;
    slot[h] = id + 1;
    return id;
  }
}

private class Piece {
  public var from:Int;
  public var end:Int;
  public var words:Words;
  public var note:Ints;  // every word met, so it is only looked up once
  public var out:Octets;
  public var length:Int = 0;
  public function new(from:Int, end:Int) {
    this.from = from;
    this.end = end;
  }
}

/**
 * zsx_words and zsx_kin of zsx.c (reference/zsx6.c): frequent words of a text
 * become short codes before the sort sees them, and the dictionary travels in
 * front of the text.
 */
class Zsx6Words {
  static inline var CAP = 1;
  static inline var UP = 2;
  static inline var RAW = 3;
  static inline var ONE = 64;
  static inline var TWO = 48;
  static inline var MAX = 64 + 48 * 128 + 16 * 0x4000;
  static inline var LEN = 31;
  static inline var LEAST = 6;
  static inline var KIN_WORDS = 48 * 128;
  static inline var KIN_DIMS = 384;
  static inline var KIN_ROUNDS = 5;
  static inline var KIN_LOOK = 0x1000000;
  static inline var KIN_PLACES = 64;
  static inline var KIN_LEAST = 0x200000;

  static inline function isUpper(c:Int):Bool return c >= 65 && c <= 90;
  static inline function isLower(c:Int):Bool return c >= 97 && c <= 122;
  static inline function isLetter(c:Int):Bool return (((c | 32) - 97) & 255) <= 25;

  /** Length of the word at s; kind[0] is 0 lower, 1 capital first, 2 all capitals. */
  static function wordAt(d:Octets, s:Int, end:Int, kind:Ints):Int {
    var p = s;
    kind[0] = 0;
    if (isUpper(d[p])) {
      p++;
      if (p < end && isUpper(d[p])) {
        while (p < end && isUpper(d[p])) p++;
        kind[0] = 2;
        return p - s;
      }
      kind[0] = 1;
    }
    while (p < end && isLower(d[p])) p++;
    return p - s;
  }

  static function compareNames(data:Octets, words:Words, a:Int, b:Int):Int {
    var x = words.at[a], y = words.at[b], la = words.len[a], lb = words.len[b];
    var n = la < lb ? la : lb;
    for (i in 0...n) {
      var d = ((data[x + i] : Int) | 32) - ((data[y + i] : Int) | 32);
      if (d != 0) return d;
    }
    return la - lb;
  }

  static function writeCode(out:Octets, at:Int, code:Int):Int {
    if (code < ONE) {
      out[at] = cast (0x80 + code);
      return 1;
    }
    code -= ONE;
    if (code < TWO * 128) {
      out[at] = cast (0x80 + ONE + (code >> 7));
      out[at + 1] = cast (0x80 + (code & 127));
      return 2;
    }
    code -= TWO * 128;
    out[at] = cast (0x80 + ONE + TWO + (code >> 14));
    out[at + 1] = cast (0x80 + ((code >> 7) & 127));
    out[at + 2] = cast (0x80 + (code & 127));
    return 3;
  }

  /** Skips one item of coded text. */
  static function skip(d:Octets, s:Int, end:Int):Int {
    var c:Int = d[s++];
    if (c >= 0x80) return s + (c >= 0x80 + ONE ? 1 : 0) + (c >= 0x80 + ONE + TWO ? 1 : 0);
    if (c == RAW && s < end && (d[s++] : Int) >= 0x80)
      while (s < end && (d[s] : Int) >= 0x80) s++;
    return s;
  }

  static function sync(d:Octets, s:Int, end:Int):Int {
    while (s < end && ((d[s] : Int) >= 0x80 || (d[s] : Int) <= RAW)) s++;
    return s < end ? s + 1 : end;
  }

  static function learn(data:Octets, p:Piece):Void {
    var len = p.end - p.from;
    p.words = new Words(Std.int(len / 32) + 0x100);
    p.note = new Ints((len >> 1) + 1);
    var kind = new Ints(1), notes = 0, s = p.from;
    while (s < p.end) {
      if (!isLetter(data[s])) {
        s++;
        continue;
      }
      var n = wordAt(data, s, p.end, kind);
      if (n < 2) {
        s += n;
        continue;
      }
      var id = -1;
      if (n <= LEN) {
        id = p.words.find(data, s, n);
        if (id >= 0) p.words.count[id]++;
      }
      p.note[notes++] = id;
      s += n;
    }
    p.words.slot = null;
  }

  static function codePiece(data:Octets, p:Piece):Bool {
    var len = p.end - p.from, room = len + (len >> 1);
    var out = new Octets(room + 0x100);
    var kind = new Ints(1), raw = false, next = 0, o = 0, s = p.from;
    p.out = out;
    while (s < p.end) {
      var c:Int = data[s];
      if (o > room) return false;
      if (!isLetter(c)) {
        if (c >= 0x80) {
          if (!raw) out[o++] = cast RAW;
          raw = true;
        } else {
          if (c >= CAP && c <= RAW) out[o++] = cast RAW;
          raw = false;
        }
        out[o++] = cast c;
        s++;
        continue;
      }
      var size = wordAt(data, s, p.end, kind), code = -1;
      if (size > 1) {
        var id = p.note[next++];
        if (id >= 0) code = p.words.code[id];
      }
      // a code would be taken for more of the run in front of it
      if (raw && kind[0] == 0) code = -1;
      raw = false;
      if (o + size > room) return false;
      if (kind[0] == 2 && code < 0 && s + size < p.end && isLower(data[s + size])) {
        while (size-- > 0) out[o++] = data[s++];
        continue;
      }
      if (kind[0] != 0) out[o++] = cast (kind[0] == 1 ? CAP : UP);
      if (code >= 0) {
        o += writeCode(out, o, code);
        s += size;
      } else
        while (size-- > 0) out[o++] = cast ((data[s++] : Int) | 32);
    }
    p.length = o;
    return true;
  }

  static function swap(p:Piece, newer:Ints):Void {
    var d = p.out, s = 0, end = p.length;
    while (s < end) {
      var c:Int = d[s];
      if (c >= 0x80 + ONE && c < 0x80 + ONE + TWO)
        writeCode(d, s, ONE + newer[((c - 0x80 - ONE) << 7) + ((d[s + 1] : Int) & 127)]);
      s = skip(d, s, end);
    }
  }

  // ---------------------------------------------------------------- kin

  static function dot(a:Singles, x:Int, b:Singles, y:Int):Single {
    var s:Single = 0;
    var i = 0;
    while (i < KIN_DIMS) {
      s += a[x + i] * b[y + i] + a[x + i + 1] * b[y + i + 1] + a[x + i + 2] * b[y + i + 2] + a[x + i + 3] * b[y + i + 3];
      i += 4;
    }
    return s;
  }

  static function unit(a:Singles, x:Int):Void {
    var s = dot(a, x, a, x);
    if (s > 0) s = cast (1 / Math.sqrt(s));
    for (i in 0...KIN_DIMS) a[x + i] *= s;
  }

  static function near(word:Singles, centre:Singles, group:Ints, job:Int):Void {
    for (i in job * 128...job * 128 + 128) {
      var best:Single = -1;
      for (j in 0...TWO) {
        var s = dot(word, i * KIN_DIMS, centre, j * KIN_DIMS);
        if (s > best) {
          best = s;
          group[i] = j;
        }
      }
    }
  }

  static function chainGroup(word:Singles, order:Ints, start:Int, n:Int):Void {
    for (i in 1...n) {
      var pick = i;
      var best:Single = -1;
      for (j in i...n) {
        var s = dot(word, order[start + i - 1] * KIN_DIMS, word, order[start + j] * KIN_DIMS);
        if (s > best) {
          best = s;
          pick = j;
        }
      }
      var t = order[start + i];
      order[start + i] = order[start + pick];
      order[start + pick] = t;
    }
  }

  /** The words of two bytes, gathered by what stands in front of them. */
  static function kin(text:Octets, len:Int):Ints {
    var word = new Singles(KIN_WORDS * KIN_DIMS), centre = new Singles(TWO * KIN_DIMS);
    var group = new Ints(KIN_WORDS), order = new Ints(KIN_WORDS), from = new Ints(TWO + 1);
    var look = len < KIN_LOOK ? len : KIN_LOOK;
    for (p in 0...KIN_PLACES) {
      var s = Std.int((len : Float) * p / KIN_PLACES);
      var end = s + Std.int(look / KIN_PLACES);
      var a = 10, b = 10;
      s = sync(text, s, end);
      while (s + 3 < end) {
        var c:Int = text[s];
        if (c >= 0x80 + ONE && c < 0x80 + ONE + TWO) {
          var id = ((c - 0x80 - ONE) << 7) + ((text[s + 1] : Int) & 127);
          var d = a != 32 ? (a < 0x80 ? a : 0) : b < 0x80 ? 256 + b : b;
          word[id * KIN_DIMS + d] += 1;
        }
        if (c != CAP && c != UP) {
          b = a;
          a = c;
        }
        s = skip(text, s, end);
      }
    }
    for (i in 0...KIN_WORDS) {
      var w = i * KIN_DIMS;
      for (j in 0...KIN_DIMS)
        if (word[w + j] > 1) word[w + j] = cast Math.sqrt(word[w + j]);
      unit(word, w);
    }
    for (j in 0...TWO)
      cs.system.Array.Copy(cast word, (j * 128 + 64) * KIN_DIMS, cast centre, j * KIN_DIMS, KIN_DIMS);
    for (r in 0...KIN_ROUNDS) {
      Zsx6.crew(function(job) near(word, centre, group, job), TWO);
      cs.system.Array.Clear(cast centre, 0, centre.length);
      for (i in 0...KIN_WORDS) {
        var w = i * KIN_DIMS, c = group[i] * KIN_DIMS;
        for (j in 0...KIN_DIMS) centre[c + j] += word[w + j];
      }
      for (j in 0...TWO) unit(centre, j * KIN_DIMS);
    }
    // the groups follow each other the same way
    var used = new Ints(TWO), chain = new Ints(TWO), g = 0, n = 0;
    for (i in 0...TWO) {
      var best:Single = -1;
      used[g] = 1;
      chain[i] = g;
      from[i] = n;
      for (j in 0...KIN_WORDS)
        if (group[j] == g) order[n++] = j;
      from[i + 1] = n;
      for (j in 0...TWO)
        if (used[j] == 0) {
          var s = dot(centre, chain[i] * KIN_DIMS, centre, j * KIN_DIMS);
          if (s > best) {
            best = s;
            g = j;
          }
        }
    }
    Zsx6.crew(function(job) chainGroup(word, order, from[job], from[job + 1] - from[job]), TWO);
    return order;
  }

  // ---------------------------------------------------------------- write

  /** The text once its words are coded, null if it is not worth it. */
  public static function write(data:Octets, len:Int):Octets {
    var letters = 0, high = 0;
    for (i in 0...len) {
      var c:Int = data[i];
      if (isLower(c) || isUpper(c)) letters++;
      if (c >= 0x80 || c <= RAW) high++;
    }
    if (len < 0x100 || letters < (len >> 1) || high > (len >> 3)) return null;

    var pieces = Std.int(len / 0x200000) + 1;
    if (pieces > 8) pieces = 8;
    var list = new Array<Piece>();
    var s = 0;
    for (i in 0...pieces) {
      var e = Std.int((len : Float) * (i + 1) / pieces);
      if (e < s) e = s;
      while (e < len && (e == 0 || (data[e - 1] : Int) >= 0x80 || isLetter(data[e - 1]))) e++;
      list.push(new Piece(s, e));
      s = e;
    }
    Zsx6.crew(function(job) learn(data, list[job]), pieces);

    var room = 1;
    for (p in list) room += p.words.total;
    var all = new Words(room);
    for (p in list)
      for (j in 0...p.words.total) {
        var id = all.find(data, p.words.at[j], p.words.len[j]);
        all.count[id] += p.words.count[j];
        p.words.code[j] = id;
      }

    var order = new Ints(all.total), kept = 0, n = 0, edge = ONE + TWO * 128;
    for (i in 0...all.total) {
      all.code[i] = -1;
      if (all.count[i] >= LEAST) order[kept++] = i;
    }
    var byName = function(a:Int, b:Int):Int return compareNames(data, all, a, b);
    Zsx6.sort(order, 0, kept, function(a:Int, b:Int):Int {
      if (all.count[a] != all.count[b]) return all.count[a] < all.count[b] ? 1 : -1;
      return compareNames(data, all, a, b);
    });
    for (i in 0...kept) {
      if (n >= MAX) break;
      if (all.len[order[i]] > (n < ONE ? 1 : n < edge ? 2 : 3)) order[n++] = order[i];
    }
    kept = n;
    var one = kept < ONE ? kept : ONE, two = kept < edge ? kept : edge;
    Zsx6.sort(order, 0, one, byName);
    Zsx6.sort(order, one, two - one, byName);
    Zsx6.sort(order, two, kept - two, byName);
    for (i in 0...kept) all.code[order[i]] = i;
    for (p in list)
      for (j in 0...p.words.total) p.words.code[j] = all.code[p.words.code[j]];
    var fits = new Ints(pieces);
    Zsx6.crew(function(job) fits[job] = codePiece(data, list[job]) ? 1 : 0, pieces);
    for (i in 0...pieces)
      if (fits[i] == 0) return null;

    var total = 0;
    for (p in list) total += p.length;
    if (total >= KIN_LEAST && kept >= edge) {
      var p = list[pieces >> 1];
      var old = kin(p.out, p.length);
      var was = new Ints(KIN_WORDS), newer = new Ints(KIN_WORDS);
      for (i in 0...KIN_WORDS) was[i] = order[ONE + i];
      for (i in 0...KIN_WORDS) {
        order[ONE + i] = was[old[i]];
        newer[old[i]] = i;
      }
      Zsx6.crew(function(job) swap(list[job], newer), pieces);
    }

    var dict = new Octets(kept * (LEN + 1) + 16);
    Zsx6.put32(dict, 0, kept);
    var o = 4;
    for (i in 0...kept) {
      var w = order[i], at = all.at[w], length = all.len[w], same = 0;
      if (i > 0) {
        var last = order[i - 1], lastAt = all.at[last], lastLength = all.len[last];
        while (same < length && same < lastLength && ((data[at + same] : Int) | 32) == ((data[lastAt + same] : Int) | 32)) same++;
      }
      dict[o++] = cast (32 + same);
      for (j in same...length) dict[o++] = cast ((data[at + j] : Int) | 32);
    }
    dict[o++] = cast 10;
    total += o;
    if (total >= len) return null;
    var result = new Octets(total);
    cs.system.Array.Copy(cast dict, 0, cast result, 0, o);
    for (p in list) {
      cs.system.Array.Copy(cast p.out, 0, cast result, o, p.length);
      o += p.length;
    }
    return result;
  }

  // ---------------------------------------------------------------- read

  /** The way back: fills result (its whole length), false if the stream is bad. */
  public static function read(input:Octets, inLength:Int, result:Octets):Bool {
    var len = result.length, end = inLength, p = 4;
    if (inLength < 5) return false;
    var count = Zsx6.get32(input, 0);
    if (count < 0 || count > MAX) return false;
    var word = new Octets(count * 32 + 32);
    for (i in 0...count) {
      var w = i * 32;
      var same = p < end ? (input[p++] : Int) - 32 : -1;
      if (same < 0 || same > LEN || same > (i > 0 ? (word[w - 32] : Int) : 0)) return false;
      if (same != 0) cs.system.Array.Copy(cast word, w - 31, cast word, w + 1, same);
      while (p < end && isLower(input[p])) {
        if (same >= LEN) return false;
        word[w + (++same)] = input[p++];
      }
      word[w] = cast same;
      if (same == 0) return false;
    }
    if (p >= end || (input[p++] : Int) != 10) return false;

    var at = 0, cap = false, up = false;
    while (p < end) {
      var c:Int = input[p++];
      if (c >= 0x80) {
        var code = c - 0x80;
        if (code >= ONE) {
          var more = code < ONE + TWO ? 1 : 2;
          if (end - p < more || (input[p] : Int) < 0x80 || (input[p + more - 1] : Int) < 0x80) return false;
          if (more == 1) code = ONE + ((code - ONE) << 7) + ((input[p] : Int) & 127);
          else code = ONE + TWO * 128 + ((code - ONE - TWO) << 14) + (((input[p] : Int) & 127) << 7) + ((input[p + 1] : Int) & 127);
          p += more;
        }
        if (code >= count) return false;
        var w = code * 32, n:Int = word[w];
        if (n > len - at) return false;
        for (i in 0...n)
          result[at + i] = up || (cap && i == 0) ? cast ((word[w + i + 1] : Int) - 32) : word[w + i + 1];
        at += n;
        cap = false;
        up = false;
        continue;
      }
      if (c == CAP) {
        cap = true;
        continue;
      }
      if (c == UP) {
        up = true;
        continue;
      }
      if (at >= len) return false;
      if (c == RAW) {
        if (p >= end) return false;
        c = input[p++];
        result[at++] = cast c;
        if (c >= 0x80)
          while (p < end && (input[p] : Int) >= 0x80 && at < len) result[at++] = input[p++];
        cap = false;
        up = false;
        continue;
      }
      if (isLower(c)) {
        result[at++] = cast (cap || up ? c - 32 : c);
        cap = false;
        continue;
      }
      cap = false;
      up = false;
      result[at++] = cast c;
    }
    return at == len;
  }
}
