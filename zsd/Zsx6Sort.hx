package zsd;

import zsd.Zsx6.Octets;
import zsd.Zsx6.Ints;

/**
 * Suffix sorting by induced copying, ported from the zsx_sais routines of zsx.c
 * (reference/zsx6.c), themselves written after sais-lite:
 *   Copyright (c) 2008-2010 Yuta Mori All Rights Reserved. MIT license.
 * As in C the code comes twice, over ints for the recursion then over bytes.
 * The threaded shortcuts of zsx.c give the same order and are not ported.
 */
class Zsx6Sort {
  static function bucket(c:Ints, b:Ints, k:Int, end:Bool):Void {
    var sum = 0;
    for (i in 0...k) {
      var n = c[i];
      sum += n;
      b[i] = end ? sum : sum - n;
    }
  }

  // ---------------------------------------------------------------- over ints, T = sa[at...]

  static function sortInt(sa:Ints, at:Int, c:Ints, b:Ints, n:Int, k:Int):Void {
    bucket(c, b, k, false);
    var j = n - 1;
    var c0 = 0;
    var c1 = sa[at + j];
    var x = b[c1];
    j--;
    sa[x++] = sa[at + j] < c1 ? ~j : j;
    for (i in 0...n) {
      j = sa[i];
      if (j > 0) {
        c0 = sa[at + j];
        if (c0 != c1) { b[c1] = x; c1 = c0; x = b[c1]; }
        j--;
        sa[x++] = sa[at + j] < c1 ? ~j : j;
        sa[i] = 0;
      } else if (j < 0) sa[i] = ~j;
    }
    bucket(c, b, k, true);
    c1 = 0;
    x = b[c1];
    var i = n - 1;
    while (i >= 0) {
      j = sa[i];
      if (j > 0) {
        c0 = sa[at + j];
        if (c0 != c1) { b[c1] = x; c1 = c0; x = b[c1]; }
        j--;
        sa[--x] = sa[at + j] > c1 ? ~(j + 1) : j;
        sa[i] = 0;
      }
      i--;
    }
  }

  static function nameInt(sa:Ints, at:Int, n:Int, m:Int):Int {
    var i = 0, j = 0, p = sa[0], c0 = 0, c1 = 0;
    while (p < 0) { sa[i] = ~p; i++; p = sa[i]; }
    if (i < m) {
      j = i;
      i++;
      while (true) {
        p = sa[i];
        if (p < 0) {
          sa[j++] = ~p;
          sa[i] = 0;
          if (j == m) break;
        }
        i++;
      }
    }
    i = n - 1;
    j = n - 1;
    c0 = sa[at + n - 1];
    do { c1 = c0; if (--i < 0) break; c0 = sa[at + i]; } while (c0 >= c1);
    while (i >= 0) {
      do { c1 = c0; if (--i < 0) break; c0 = sa[at + i]; } while (c0 <= c1);
      if (i >= 0) {
        sa[m + ((i + 1) >> 1)] = j - i;
        j = i + 1;
        do { c1 = c0; if (--i < 0) break; c0 = sa[at + i]; } while (c0 >= c1);
      }
    }
    var name = 0, q = n, qlen = 0;
    for (s in 0...m) {
      p = sa[s];
      var plen = sa[m + (p >> 1)];
      var diff = true;
      if (plen == qlen && q + plen < n) {
        j = 0;
        while (j < plen && sa[at + p + j] == sa[at + q + j]) j++;
        if (j == plen) diff = false;
      }
      if (diff) { name++; q = p; qlen = plen; }
      sa[m + (p >> 1)] = name;
    }
    return name;
  }

  /** Sorts the suffixes of the n names at sa[at] into sa[0...n], which has room for n+fs. */
  static function saisInt(sa:Ints, at:Int, fs:Int, n:Int, k:Int):Void {
    var c = new Ints(k), b = new Ints(k);
    for (i in 0...n) c[sa[at + i]]++;
    bucket(c, b, k, true);
    for (i in 0...n) sa[i] = 0;
    var x = -1, i = n - 1, j = n, m = 0, c0 = sa[at + n - 1], c1 = 0, p = 0, q = 0, name = 0;
    do { c1 = c0; if (--i < 0) break; c0 = sa[at + i]; } while (c0 >= c1);
    while (i >= 0) {
      do { c1 = c0; if (--i < 0) break; c0 = sa[at + i]; } while (c0 <= c1);
      if (i >= 0) {
        if (x >= 0) sa[x] = j;
        x = --b[c1];
        j = i;
        m++;
        do { c1 = c0; if (--i < 0) break; c0 = sa[at + i]; } while (c0 >= c1);
      }
    }
    if (m > 1) {
      sortInt(sa, at, c, b, n, k);
      name = nameInt(sa, at, n, m);
    } else if (m == 1) {
      sa[x] = j + 1;
      name = 1;
    }
    // names that are not all different are sorted by the same means
    if (name < m) {
      var room = n + fs - m * 2;
      var ra = m + room;
      i = m + (n >> 1) - 1;
      j = m - 1;
      while (i >= m) {
        if (sa[i] != 0) sa[ra + j--] = sa[i] - 1;
        i--;
      }
      saisInt(sa, ra, room, m, name);
      i = n - 1;
      j = m - 1;
      c0 = sa[at + n - 1];
      do { c1 = c0; if (--i < 0) break; c0 = sa[at + i]; } while (c0 >= c1);
      while (i >= 0) {
        do { c1 = c0; if (--i < 0) break; c0 = sa[at + i]; } while (c0 <= c1);
        if (i >= 0) {
          sa[ra + j--] = i + 1;
          do { c1 = c0; if (--i < 0) break; c0 = sa[at + i]; } while (c0 >= c1);
        }
      }
      for (s in 0...m) sa[s] = sa[ra + sa[s]];
    }
    // put the sorted ones at the end of their buckets and induce all the others
    if (m > 1) {
      bucket(c, b, k, true);
      i = m - 1;
      j = n;
      p = sa[m - 1];
      c1 = sa[at + p];
      do {
        c0 = c1;
        q = b[c0];
        while (q < j) sa[--j] = 0;
        do {
          sa[--j] = p;
          if (--i < 0) break;
          p = sa[i];
          c1 = sa[at + p];
        } while (c1 == c0);
      } while (i >= 0);
      while (j > 0) sa[--j] = 0;
    }
    bucket(c, b, k, false);
    j = n - 1;
    c1 = sa[at + j];
    x = b[c1];
    sa[x++] = j > 0 && sa[at + j - 1] < c1 ? ~j : j;
    for (s in 0...n) {
      j = sa[s];
      sa[s] = ~j;
      if (j > 0) {
        j--;
        c0 = sa[at + j];
        if (c0 != c1) { b[c1] = x; c1 = c0; x = b[c1]; }
        sa[x++] = j > 0 && sa[at + j - 1] < c1 ? ~j : j;
      }
    }
    bucket(c, b, k, true);
    c1 = 0;
    x = b[c1];
    i = n - 1;
    while (i >= 0) {
      j = sa[i];
      if (j > 0) {
        j--;
        c0 = sa[at + j];
        if (c0 != c1) { b[c1] = x; c1 = c0; x = b[c1]; }
        sa[--x] = j == 0 || sa[at + j - 1] > c1 ? ~j : j;
      } else sa[i] = ~j;
      i--;
    }
  }

  // ---------------------------------------------------------------- over bytes, T = t[at...]

  static function sortByte(t:Octets, at:Int, sa:Ints, c:Ints, b:Ints, n:Int, k:Int):Void {
    bucket(c, b, k, false);
    var j = n - 1;
    var c0 = 0;
    var c1:Int = t[at + j];
    var x = b[c1];
    j--;
    sa[x++] = (t[at + j] : Int) < c1 ? ~j : j;
    for (i in 0...n) {
      j = sa[i];
      if (j > 0) {
        c0 = t[at + j];
        if (c0 != c1) { b[c1] = x; c1 = c0; x = b[c1]; }
        j--;
        sa[x++] = (t[at + j] : Int) < c1 ? ~j : j;
        sa[i] = 0;
      } else if (j < 0) sa[i] = ~j;
    }
    bucket(c, b, k, true);
    c1 = 0;
    x = b[c1];
    var i = n - 1;
    while (i >= 0) {
      j = sa[i];
      if (j > 0) {
        c0 = t[at + j];
        if (c0 != c1) { b[c1] = x; c1 = c0; x = b[c1]; }
        j--;
        sa[--x] = (t[at + j] : Int) > c1 ? ~(j + 1) : j;
        sa[i] = 0;
      }
      i--;
    }
  }

  static function nameByte(t:Octets, at:Int, sa:Ints, n:Int, m:Int):Int {
    var i = 0, j = 0, p = sa[0], c0 = 0, c1 = 0;
    while (p < 0) { sa[i] = ~p; i++; p = sa[i]; }
    if (i < m) {
      j = i;
      i++;
      while (true) {
        p = sa[i];
        if (p < 0) {
          sa[j++] = ~p;
          sa[i] = 0;
          if (j == m) break;
        }
        i++;
      }
    }
    i = n - 1;
    j = n - 1;
    c0 = t[at + n - 1];
    do { c1 = c0; if (--i < 0) break; c0 = t[at + i]; } while (c0 >= c1);
    while (i >= 0) {
      do { c1 = c0; if (--i < 0) break; c0 = t[at + i]; } while (c0 <= c1);
      if (i >= 0) {
        sa[m + ((i + 1) >> 1)] = j - i;
        j = i + 1;
        do { c1 = c0; if (--i < 0) break; c0 = t[at + i]; } while (c0 >= c1);
      }
    }
    var name = 0, q = n, qlen = 0;
    for (s in 0...m) {
      p = sa[s];
      var plen = sa[m + (p >> 1)];
      var diff = true;
      if (plen == qlen && q + plen < n) {
        j = 0;
        while (j < plen && (t[at + p + j] : Int) == (t[at + q + j] : Int)) j++;
        if (j == plen) diff = false;
      }
      if (diff) { name++; q = p; qlen = plen; }
      sa[m + (p >> 1)] = name;
    }
    return name;
  }

  /**
   * Leaves the transform of t[at...at+n] in sa and returns the primary index.
   * rows gets where the suffix that starts each 1<<step bytes was sorted.
   */
  public static function transform(t:Octets, at:Int, sa:Ints, n:Int, rows:Ints, step:Int):Int {
    var k = 256, mask = (1 << step) - 1;
    var c = new Ints(k), b = new Ints(k);
    var primary = 0;
    for (i in 0...n) c[(t[at + i] : Int)]++;
    bucket(c, b, k, true);
    for (i in 0...n) sa[i] = 0;
    var x = -1, i = n - 1, j = n, m = 0, c0:Int = t[at + n - 1], c1 = 0, p = 0, q = 0, name = 0;
    do { c1 = c0; if (--i < 0) break; c0 = t[at + i]; } while (c0 >= c1);
    while (i >= 0) {
      do { c1 = c0; if (--i < 0) break; c0 = t[at + i]; } while (c0 <= c1);
      if (i >= 0) {
        if (x >= 0) sa[x] = j;
        x = --b[c1];
        j = i;
        m++;
        do { c1 = c0; if (--i < 0) break; c0 = t[at + i]; } while (c0 >= c1);
      }
    }
    if (m > 1) {
      sortByte(t, at, sa, c, b, n, k);
      name = nameByte(t, at, sa, n, m);
    } else if (m == 1) {
      sa[x] = j + 1;
      name = 1;
    }
    if (name < m) {
      var room = n - m * 2;
      var ra = m + room;
      i = m + (n >> 1) - 1;
      j = m - 1;
      while (i >= m) {
        if (sa[i] != 0) sa[ra + j--] = sa[i] - 1;
        i--;
      }
      saisInt(sa, ra, room, m, name);
      i = n - 1;
      j = m - 1;
      c0 = t[at + n - 1];
      do { c1 = c0; if (--i < 0) break; c0 = t[at + i]; } while (c0 >= c1);
      while (i >= 0) {
        do { c1 = c0; if (--i < 0) break; c0 = t[at + i]; } while (c0 <= c1);
        if (i >= 0) {
          sa[ra + j--] = i + 1;
          do { c1 = c0; if (--i < 0) break; c0 = t[at + i]; } while (c0 >= c1);
        }
      }
      for (s in 0...m) sa[s] = sa[ra + sa[s]];
    }
    if (m > 1) {
      bucket(c, b, k, true);
      i = m - 1;
      j = n;
      p = sa[m - 1];
      c1 = t[at + p];
      do {
        c0 = c1;
        q = b[c0];
        while (q < j) sa[--j] = 0;
        do {
          sa[--j] = p;
          if (--i < 0) break;
          p = sa[i];
          c1 = t[at + p];
        } while (c1 == c0);
      } while (i >= 0);
      while (j > 0) sa[--j] = 0;
    }
    bucket(c, b, k, false);
    j = n - 1;
    c1 = t[at + j];
    x = b[c1];
    sa[x++] = j > 0 && (t[at + j - 1] : Int) < c1 ? ~j : j;
    for (s in 0...n) {
      j = sa[s];
      if (j > 0) {
        if ((j & mask) == 0) rows[j >> step] = s;
        j--;
        c0 = t[at + j];
        sa[s] = ~c0;
        if (c0 != c1) { b[c1] = x; c1 = c0; x = b[c1]; }
        sa[x++] = j > 0 && (t[at + j - 1] : Int) < c1 ? ~j : j;
      } else if (j != 0) sa[s] = ~j;
    }
    bucket(c, b, k, true);
    c1 = 0;
    x = b[c1];
    i = n - 1;
    while (i >= 0) {
      j = sa[i];
      if (j > 0) {
        if ((j & mask) == 0) rows[j >> step] = i;
        j--;
        c0 = t[at + j];
        sa[i] = c0;
        if (c0 != c1) { b[c1] = x; c1 = c0; x = b[c1]; }
        var before = j > 0 ? (t[at + j - 1] : Int) : -1;
        if (j > 0 && before > c1) {
          sa[--x] = ~before;
          if ((j & mask) == 0) rows[j >> step] = x;
        } else sa[--x] = j;
      } else if (j != 0) sa[i] = ~j;
      else primary = i;
      i--;
    }
    return primary;
  }
}
