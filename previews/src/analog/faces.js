/* Analog faces renderer: mimics the device pipeline.
   - 240x240 framebuffer, colours kept as RGB565 levels.
   - Backgrounds: per-pixel colour, Bayer 4x4 ordered dither into RGB565.
   - Polygons: exact coverage (signed-area accumulation, font-rs style).
   - Discs and rings: coverage from distance to the pixel centre.
   - Hairlines: Xiaolin Wu lines.
   - Text: glyph alpha quantised to 4 bpp and blended against ONE fixed
     background colour, as ESPHome's font print does.
   Every primitive drawn is counted, so the page can show the per-frame budget. */
var CF = (function () {
  'use strict';
  var W = 240, H = 240, C = 120, TAU = Math.PI * 2;
  var fb = new Float32Array(W * H * 3);
  var acc = new Float32Array(260 * 260);
  var stats;
  var textHook = null;
  var glyphCache = {};

  var BAYER = [0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5];

  function clamp01(v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
  function lerp(a, b, t) { return a + (b - a) * t; }
  function mix(c0, c1, t) { return [lerp(c0[0], c1[0], t), lerp(c0[1], c1[1], t), lerp(c0[2], c1[2], t)]; }
  function rgb(h) { return [(h >> 16) & 255, (h >> 8) & 255, h & 255]; }

  /* ---------- background: per-pixel colour, dithered to RGB565 ---------- */
  function fillBackground(fn) {
    var i = 0;
    for (var y = 0; y < H; y++) {
      for (var x = 0; x < W; x++, i += 3) {
        var c = fn(x + 0.5, y + 0.5);
        var d = (BAYER[((y & 3) << 2) | (x & 3)] + 0.5) / 16;
        var r5 = Math.floor(c[0] * 31 / 255 + d), g6 = Math.floor(c[1] * 63 / 255 + d), b5 = Math.floor(c[2] * 31 / 255 + d);
        fb[i] = (r5 < 0 ? 0 : r5 > 31 ? 31 : r5) * 255 / 31;
        fb[i + 1] = (g6 < 0 ? 0 : g6 > 63 ? 63 : g6) * 255 / 63;
        fb[i + 2] = (b5 < 0 ? 0 : b5 > 31 ? 31 : b5) * 255 / 31;
      }
    }
  }

  function blendPx(x, y, col, a) {
    var i = (y * W + x) * 3;
    fb[i] += (col[0] - fb[i]) * a;
    fb[i + 1] += (col[1] - fb[i + 1]) * a;
    fb[i + 2] += (col[2] - fb[i + 2]) * a;
  }

  /* ---------- polygon: exact area coverage ---------- */
  var bw, bh;
  function accLine(x0, y0, x1, y1) {
    if (Math.abs(y0 - y1) <= 1e-9) return;
    var dir = 1, t;
    if (y0 > y1) { dir = -1; t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
    var dxdy = (x1 - x0) / (y1 - y0);
    var x = x0;
    var ys = Math.floor(y0), ye = Math.min(bh, Math.ceil(y1));
    for (var y = ys; y < ye; y++) {
      var ls = y * bw;
      var dy = Math.min(y + 1, y1) - Math.max(y, y0);
      var xn = x + dxdy * dy;
      var d = dy * dir;
      var xa = x < xn ? x : xn, xb = x < xn ? xn : x;
      var xai = Math.floor(xa), xbi = Math.ceil(xb);
      if (xbi <= xai + 1) {
        var xmf = 0.5 * (x + xn) - xai;
        acc[ls + xai] += d - d * xmf;
        acc[ls + xai + 1] += d * xmf;
      } else {
        var s = 1 / (xb - xa);
        var xf = xa - xai;
        var a0 = 0.5 * s * (1 - xf) * (1 - xf);
        var xbf = xb - xbi + 1;
        var am = 0.5 * s * xbf * xbf;
        acc[ls + xai] += d * a0;
        if (xbi === xai + 2) {
          acc[ls + xai + 1] += d * (1 - a0 - am);
        } else {
          var a1 = s * (1.5 - xf);
          acc[ls + xai + 1] += d * (a1 - a0);
          for (var xi = xai + 2; xi < xbi - 1; xi++) acc[ls + xi] += d * s;
          var a2 = a1 + (xbi - xai - 3) * s;
          acc[ls + xbi - 1] += d * (1 - a2 - am);
        }
        acc[ls + xbi] += d * am;
      }
      x = xn;
    }
  }

  function poly(p, col, alpha) {
    if (alpha === undefined) alpha = 1;
    stats.poly++;
    var n = p.length, minx = 1e9, miny = 1e9, maxx = -1e9, maxy = -1e9, k;
    for (k = 0; k < n; k += 2) {
      if (p[k] < minx) minx = p[k]; if (p[k] > maxx) maxx = p[k];
      if (p[k + 1] < miny) miny = p[k + 1]; if (p[k + 1] > maxy) maxy = p[k + 1];
    }
    var ox = Math.floor(minx), oy = Math.floor(miny);
    bw = Math.ceil(maxx) - ox + 3; bh = Math.ceil(maxy) - oy + 1;
    if (bw * bh > acc.length) return;
    acc.fill(0, 0, bw * bh);
    for (k = 0; k < n; k += 2) {
      var j = (k + 2) % n;
      accLine(p[k] - ox, p[k + 1] - oy, p[j] - ox, p[j + 1] - oy);
    }
    for (var y = 0; y < bh; y++) {
      var sy = y + oy; if (sy < 0 || sy >= H) continue;
      var sum = 0, ls = y * bw;
      for (var x = 0; x < bw; x++) {
        sum += acc[ls + x];
        var cov = Math.abs(sum); if (cov > 1) cov = 1;
        if (cov < 0.002) continue;
        var sx = x + ox; if (sx < 0 || sx >= W) continue;
        blendPx(sx, sy, col, cov * alpha);
      }
    }
  }

  /* ---------- discs, rings ---------- */
  function ring(cx, cy, r0, r1, col, alpha) {
    if (alpha === undefined) alpha = 1;
    stats.disc++;
    var x0 = Math.max(0, Math.floor(cx - r1 - 1)), x1 = Math.min(W - 1, Math.ceil(cx + r1 + 1));
    var y0 = Math.max(0, Math.floor(cy - r1 - 1)), y1 = Math.min(H - 1, Math.ceil(cy + r1 + 1));
    for (var y = y0; y <= y1; y++) for (var x = x0; x <= x1; x++) {
      var dx = x + 0.5 - cx, dy = y + 0.5 - cy, d = Math.sqrt(dx * dx + dy * dy);
      var c = clamp01(r1 - d + 0.5);
      if (r0 > 0) c = Math.min(c, clamp01(d - r0 + 0.5));
      if (c > 0.002) blendPx(x, y, col, c * alpha);
    }
  }
  function disc(cx, cy, r, col, alpha) { ring(cx, cy, 0, r, col, alpha); }

  /* ---------- Wu hairline ---------- */
  function wu(x0, y0, x1, y1, col, alpha) {
    if (alpha === undefined) alpha = 1;
    stats.line++;
    x0 -= 0.5; y0 -= 0.5; x1 -= 0.5; y1 -= 0.5;
    var steep = Math.abs(y1 - y0) > Math.abs(x1 - x0), t;
    if (steep) { t = x0; x0 = y0; y0 = t; t = x1; x1 = y1; y1 = t; }
    if (x0 > x1) { t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
    var dx = x1 - x0, dy = y1 - y0, g = dx === 0 ? 1 : dy / dx;
    function plot(x, y, c) {
      var px = steep ? y : x, py = steep ? x : y;
      if (px >= 0 && px < W && py >= 0 && py < H && c > 0.002) blendPx(px, py, col, c * alpha);
    }
    function fpart(v) { return v - Math.floor(v); }
    var xend = Math.round(x0), yend = y0 + g * (xend - x0), xgap = 1 - fpart(x0 + 0.5);
    var xp1 = xend, yp1 = Math.floor(yend);
    plot(xp1, yp1, (1 - fpart(yend)) * xgap); plot(xp1, yp1 + 1, fpart(yend) * xgap);
    var inter = yend + g;
    xend = Math.round(x1); yend = y1 + g * (xend - x1); xgap = fpart(x1 + 0.5);
    var xp2 = xend, yp2 = Math.floor(yend);
    plot(xp2, yp2, (1 - fpart(yend)) * xgap); plot(xp2, yp2 + 1, fpart(yend) * xgap);
    for (var x = xp1 + 1; x < xp2; x++) {
      var iy = Math.floor(inter);
      plot(x, iy, 1 - fpart(inter)); plot(x, iy + 1, fpart(inter));
      inter += g;
    }
  }

  /* ---------- text: 4 bpp glyph alpha, blended against a fixed colour ---------- */
  function glyphs(str, px, weight) {
    var key = str + '|' + px + '|' + weight;
    if (!glyphCache[key]) glyphCache[key] = textHook(str, px, weight);
    return glyphCache[key];
  }
  function meanColour(x0, y0, w, h) {
    var s = [0, 0, 0], n = 0;
    for (var y = Math.max(0, y0); y < Math.min(H, y0 + h); y++)
      for (var x = Math.max(0, x0); x < Math.min(W, x0 + w); x++) {
        var i = (y * W + x) * 3; s[0] += fb[i]; s[1] += fb[i + 1]; s[2] += fb[i + 2]; n++;
      }
    return n ? [s[0] / n, s[1] / n, s[2] / n] : [0, 0, 0];
  }
  // align: 'c' centre of ink box on (x,y); 'l' ink left edge at x, vertically centred on y
  function text(str, x, y, px, weight, col, bg, align) {
    if (!textHook) return 0;
    stats.text++;
    var g = glyphs(str, px, weight);
    var ox = Math.round(align === 'l' ? x - g.inkL : align === 'r' ? x - (g.inkL + g.inkW) : x - (g.inkL + g.inkW / 2));
    var oy = Math.round(y - (g.inkT + g.inkH / 2));
    if (bg === 'auto') bg = meanColour(ox + g.inkL, oy + g.inkT, g.inkW, g.inkH);
    for (var j = 0; j < g.h; j++) for (var i = 0; i < g.w; i++) {
      var q = Math.round(g.a[j * g.w + i] * 15 / 255);
      if (!q) continue;
      var sx = ox + i, sy = oy + j;
      if (sx < 0 || sx >= W || sy < 0 || sy >= H) continue;
      var on = q / 15, k = (sy * W + sx) * 3;
      fb[k] = col[0] * on + bg[0] * (1 - on);
      fb[k + 1] = col[1] * on + bg[1] * (1 - on);
      fb[k + 2] = col[2] * on + bg[2] * (1 - on);
    }
    return g.inkW;
  }
  function textWidth(str, px, weight) { return textHook ? glyphs(str, px, weight).inkW : 0; }

  /* ---------- geometry helpers (angle: radians clockwise from 12) ---------- */
  function shape(ang, pts, cx, cy, dx, dy) {
    var s = Math.sin(ang), c = Math.cos(ang), out = [];
    cx = (cx === undefined ? C : cx) + (dx || 0); cy = (cy === undefined ? C : cy) + (dy || 0);
    for (var k = 0; k < pts.length; k++) {
      var l = pts[k][0], w = pts[k][1];
      out.push(cx + l * s + w * c, cy - l * c + w * s);
    }
    return out;
  }
  function hand(ang, pts, col, alpha, cx, cy, dx, dy) { poly(shape(ang, pts, cx, cy, dx, dy), col, alpha); }
  function bar(r0, r1, w0, w1) { return [[r0, -w0 / 2], [r1, -w1 / 2], [r1, w1 / 2], [r0, w0 / 2]]; }
  function radial(ang, r0, r1, w, col, alpha, cx, cy) { hand(ang, bar(r0, r1, w, w), col, alpha, cx, cy); }
  // grow a hand outline by e px (for halos): scale across by e, extend ends by e
  function grow(pts, e) {
    return pts.map(function (p) {
      var l = p[0], w = p[1];
      return [l + (l >= 0 ? e : -e) * (Math.abs(w) < 0.01 ? 1.2 : 0.7), w === 0 ? 0 : w + (w > 0 ? e : -e)];
    });
  }
  function onePx(ang, r0, r1, col, alpha, cx, cy) {
    var s = Math.sin(ang), c = Math.cos(ang);
    cx = cx === undefined ? C : cx; cy = cy === undefined ? C : cy;
    wu(cx + r0 * s, cy - r0 * c, cx + r1 * s, cy - r1 * c, col, alpha);
  }

  function angles(t, sweep) {
    var s = t.s + (sweep ? Math.floor(t.ms / 250) / 4 : 0);
    return {
      h: ((t.h % 12) + t.m / 60 + s / 3600) / 12 * TAU,
      m: (t.m + s / 60) / 60 * TAU,
      s: s / 60 * TAU
    };
  }

  /* ---------- shared backgrounds ---------- */
  var SKY_CLOUDS = [
    // [cx, cy, r] puffs; each cloud has a flat-ish base at `base`
    { base: 214, puffs: [[22, 200, 17], [48, 186, 24], [80, 180, 27], [110, 194, 18], [132, 204, 13]] },
    { base: 62, puffs: [[150, 54, 12], [170, 42, 18], [195, 36, 20], [218, 48, 15], [236, 56, 11]] },
    { base: 82, puffs: [[46, 74, 8], [60, 68, 11], [75, 74, 8]] }
  ];
  function smooth(e0, e1, v) { var t = clamp01((v - e0) / (e1 - e0)); return t * t * (3 - 2 * t); }
  function sky(x, y) {
    var t = y / 240;
    var c = mix([38, 104, 206], [132, 186, 238], t * t * 0.4 + t * 0.6);
    for (var k = 0; k < SKY_CLOUDS.length; k++) {
      var cl = SKY_CLOUDS[k], dens = 0, top = 1e9;
      for (var j = 0; j < cl.puffs.length; j++) {
        var p = cl.puffs[j], dx = x - p[0], dy = y - p[1], d = Math.sqrt(dx * dx + dy * dy);
        dens = Math.max(dens, smooth(p[2] + 5, p[2] - 4, d));
        top = Math.min(top, p[1] - p[2]);
      }
      if (dens <= 0) continue;
      dens *= smooth(cl.base + 3, cl.base - 6, y);
      var shade = clamp01((y - top) / (cl.base - top));
      var cc = mix([252, 253, 255], [206, 218, 236], shade * shade);
      c = mix(c, cc, dens * 0.96);
    }
    return c;
  }
  var BLACK = [0, 0, 0];
  function outerBg(mode) { return mode === 'sky' ? sky : function () { return BLACK; }; }

  function hash(n) { var s = Math.sin(n * 127.1 + 311.7) * 43758.5453; return (s - Math.floor(s)) * 2 - 1; }

  var DAYS = ['SUN', 'MON', 'TUE', 'WED', 'THU', 'FRI', 'SAT'];

  /* =================== the six faces =================== */
  var faces = [], before36;

  /* 3-1 Bauhaus minimal */
  (function () {
    var paper0 = [246, 242, 235], paper1 = [228, 222, 211], ink = [26, 26, 28], minor = [70, 68, 64];
    var orange = [236, 96, 28], dateC = [112, 106, 98];
    faces.push({
      id: '3-1', name: 'Bauhaus minimal', round: false,
      bg: function () {
        return function (x, y) {
          var dx = x - C, dy = y - C, t = clamp01(Math.sqrt(dx * dx + dy * dy) / 170);
          return mix(paper0, paper1, t * t);
        };
      },
      draw: function (t, opt) {
        var a = angles(t, opt.sweep), i;
        for (i = 0; i < 60; i++) {
          var ang = i / 60 * TAU;
          if (i % 5) radial(ang, 104, 109, 1.0, minor, 0.9);
          else radial(ang, 92, 109, 2.6, ink);
        }
        text(DAYS[t.dow] + ' ' + t.date, C, 172, 11, 500, dateC, 'auto', 'c');
        hand(a.h, [[-12, -2.5], [58, -1.9], [58, 1.9], [-12, 2.5]], ink);
        hand(a.m, [[-14, -2.0], [97, -1.35], [97, 1.35], [-14, 2.0]], ink);
        disc(C, C, 4.2, ink);
        disc(C, C, 2.4, orange);
      }
    });
  })();

  /* 3-2 Station */
  (function () {
    var dial = [250, 250, 248], ink = [14, 14, 14];
    faces.push({
      id: '3-2', name: 'Station', round: true,
      bg: function (mode) {
        var outer = outerBg(mode);
        return function (x, y) {
          var dx = x - C, dy = y - C, d = Math.sqrt(dx * dx + dy * dy);
          var cOut = clamp01(119.5 - d + 0.5);
          if (cOut <= 0) return outer(x, y);
          var ty = clamp01((y - 2) / 236);
          var bez = mix([84, 86, 90], [22, 23, 25], ty);
          // thin polished lip on the inner edge of the case
          var lip = clamp01(1 - Math.abs(d - 109.2) / 1.2);
          bez = mix(bez, mix([170, 172, 176], [70, 72, 76], ty), lip);
          var cIn = clamp01(108 - d + 0.5);
          var c = mix(bez, dial, cIn);
          // faint shade on the dial edge (glass depth)
          c = mix(c, [214, 214, 212], cIn * smooth(96, 108, d) * 0.5);
          return cOut >= 1 ? c : mix(outer(x, y), c, cOut);
        };
      },
      draw: function (t, opt) {
        var a = angles(t, opt.sweep), i;
        for (i = 0; i < 60; i++) {
          var ang = i / 60 * TAU;
          if (i % 5) radial(ang, 96, 104, 2.0, ink);
          else radial(ang, 76, 104, 6.6, ink);
        }
        var sh = [0, 0, 0];
        var hp = [[-16, -4.7], [60, -4.1], [60, 4.1], [-16, 4.7]];
        var mp = [[-19, -3.7], [98, -3.0], [98, 3.0], [-19, 3.7]];
        hand(a.h, hp, sh, 0.18, C, C, 1.5, 2.5);
        hand(a.m, mp, sh, 0.18, C, C, 1.5, 2.5);
        hand(a.h, hp, ink);
        hand(a.m, mp, ink);
        disc(C, C, 5.5, ink);
        disc(C, C, 1.6, [120, 120, 120]);
      }
    });
  })();

  /* 3-3 Dress: navy sunburst, gold applied indices, dauphine hands */
  (function () {
    var navy = [16, 37, 86];
    var goldD = [118, 86, 34], goldL = [250, 226, 158], goldM = [200, 162, 88];
    var LX = -0.5, LY = -0.866; // light from upper left
    function lit(nx, ny, bias) { return mix(goldD, goldL, clamp01(0.5 + 0.5 * (nx * LX + ny * LY) + (bias || 0))); }
    function faceted(ang, l0, l1, w, cx, cy) {
      // a ridge-shaped applied baton: two facets lit by a fixed light
      var s = Math.sin(ang), c = Math.cos(ang); // across unit vector v = (c, s)
      hand(ang, bar(l0, l1, w, w), [0, 0, 0], 0.5, cx, cy, 0.9, 1.4);
      hand(ang, [[l0, -w / 2], [l1, -w / 2], [l1, 0], [l0, 0]], lit(-c, -s, 0.06), 1, cx, cy);
      hand(ang, [[l0, 0], [l1, 0], [l1, w / 2], [l0, w / 2]], lit(c, s, -0.06), 1, cx, cy);
    }
    function dauphine(ang, L, w, tail) {
      var s = Math.sin(ang), c = Math.cos(ang);
      var sh = 0.12 * L;
      hand(ang, [[L, 0], [sh, w], [-tail, 0], [sh, -w]], [0, 0, 0], 0.45, C, C, 1.6, 2.4);
      hand(ang, [[L, 0], [sh, w], [-tail, 0]], lit(c, s, -0.04));
      hand(ang, [[L, 0], [-tail, 0], [sh, -w]], lit(-c, -s, 0.04));
    }
    faces.push({
      id: '3-3', name: 'Dress', round: false,
      bg: function () {
        var ta = Math.atan2(LY, LX);
        return function (x, y) {
          var dx = x - C, dy = y - C, d = Math.sqrt(dx * dx + dy * dy);
          var th = Math.atan2(dy, dx);
          var l = 0.5 + 0.5 * Math.cos(2 * (th - ta - Math.PI / 2));
          var b = 0.66 + 0.62 * l * l;
          var bin = Math.floor((th + Math.PI) / TAU * 720);
          b += 0.07 * hash(bin) * Math.min(1, d / 50);
          b *= 1 - 0.28 * Math.pow(clamp01((d - 70) / 100), 2);
          var c = [navy[0] * b, navy[1] * b, navy[2] * b];
          // thin gold chapter ring
          var rc = clamp01(1 - Math.abs(d - 113.5) / 0.9);
          if (rc > 0) c = mix(c, goldM, rc * 0.85);
          return c;
        };
      },
      draw: function (t, opt) {
        var a = angles(t, opt.sweep), i;
        for (i = 0; i < 60; i++) if (i % 5) radial(i / 60 * TAU, 107, 110.5, 1.0, goldM, 0.75);
        for (i = 0; i < 12; i++) {
          var ang = i / 12 * TAU;
          if (i === 3) continue;
          if (i === 0) {
            faceted(ang, 82, 106, 4.4, C - 3.6, C);
            faceted(ang, 82, 106, 4.4, C + 3.6, C);
          } else faceted(ang, 84, 106, 5.6);
        }
        // date window at 3
        var wx0 = 197, wx1 = 223, wy0 = 111, wy1 = 129;
        poly([wx0 - 1.6, wy0 - 1.6, wx1 + 1.6, wy0 - 1.6, wx1 + 1.6, wy1 + 1.6, wx0 - 1.6, wy1 + 1.6], goldM);
        var cream = [244, 240, 228];
        poly([wx0, wy0, wx1, wy0, wx1, wy1, wx0, wy1], cream);
        poly([wx0, wy0, wx1, wy0, wx1, wy0 + 1.4, wx0, wy0 + 1.4], [0, 0, 0], 0.22);
        text(String(t.date), (wx0 + wx1) / 2, (wy0 + wy1) / 2 + 0.5, 13, 500, [18, 30, 62], cream, 'c');
        dauphine(a.h, 60, 5.2, 11);
        dauphine(a.m, 99, 4.4, 13);
        disc(C, C, 4.2, goldM);
        disc(C, C, 1.6, [60, 44, 18]);
      }
    });
  })();

  /* 3-4 Field: matte black, cream numerals, sword hands */
  (function () {
    var cream = [236, 226, 196], lume = [226, 218, 180], steel = [176, 176, 170], orange = [244, 112, 32];
    function dialAt(d) { return mix([25, 25, 24], [12, 12, 12], clamp01(d / 160)); }
    faces.push({
      id: '3-4', name: 'Field', round: false,
      bg: function () {
        return function (x, y) {
          var dx = x - C, dy = y - C, d = Math.sqrt(dx * dx + dy * dy);
          var c = dialAt(d);
          // railroad minute track: two thin rings
          var r = Math.max(clamp01(1 - Math.abs(d - 105.5) / 0.75), clamp01(1 - Math.abs(d - 113.5) / 0.75));
          return r > 0 ? mix(c, cream, r * 0.8) : c;
        };
      },
      draw: function (t, opt) {
        var a = angles(t, opt.sweep), i;
        for (i = 1; i < 60; i++) {
          var ang = i / 60 * TAU;
          if (i % 5) radial(ang, 105.5, 113.5, 1.2, cream, 0.85);
          else radial(ang, 103, 113.5, 2.8, cream);
        }
        poly(shape(0, [[115, -6.5], [115, 6.5], [101, 0]]), cream);
        for (i = 1; i <= 12; i++) {
          var ang2 = i / 12 * TAU, r = (i === 12 ? 82 : 84);
          var x = C + r * Math.sin(ang2), y = C - r * Math.cos(ang2);
          if (i >= 10) x += (i === 10 ? 2 : 0);
          text(String(i), x, y, 23, 600, cream, dialAt(r), 'c');
        }
        var hOut = [[-15, -2.4], [4, -4.9], [44, -4.2], [58, 0], [44, 4.2], [4, 4.9], [-15, 2.4]];
        var hLum = [[8, -3.5], [43, -3.0], [53, 0], [43, 3.0], [8, 3.5]];
        var mOut = [[-19, -2.1], [4, -4.0], [80, -3.3], [97, 0], [80, 3.3], [4, 4.0], [-19, 2.1]];
        var mLum = [[9, -2.7], [79, -2.1], [91, 0], [79, 2.1], [9, 2.7]];
        hand(a.h, hOut, steel); hand(a.h, hLum, lume);
        hand(a.m, mOut, steel); hand(a.m, mLum, lume);
        hand(a.m, [[79.5, -2.08], [91, 0], [79.5, 2.08]], orange);
        disc(C, C, 4.6, steel);
        disc(C, C, 2.2, orange);
      }
    });
  })();

  /* 3-5 Sky dial */
  (function () {
    var white = [255, 255, 255], edge = [8, 26, 56];
    function haloHand(ang, pts) {
      hand(ang, grow(pts, 2.0), edge, 0.20);
      hand(ang, grow(pts, 0.9), edge, 0.40);
      hand(ang, pts, white);
    }
    function weatherIcon(cx, cy) {
      // stand-in for the device's partly-cloudy icon (sun behind a cloud)
      disc(cx + 5, cy - 5, 7.5, edge, 0.18);
      disc(cx + 5, cy - 5, 6.5, [255, 202, 60]);
      var cloud = [[cx - 6, cy + 3, 5.2], [cx - 1, cy - 0.5, 6.2], [cx + 6, cy + 3, 4.6]];
      cloud.forEach(function (p) { disc(p[0], p[1] + 1, p[2] + 1, edge, 0.16); });
      poly([cx - 6, cy + 3.4, cx + 6, cy + 3.4, cx + 6, cy + 7.6, cx - 6, cy + 7.6], white);
      cloud.forEach(function (p) { disc(p[0], p[1], p[2], white); });
    }
    faces.push({
      id: '3-5', name: 'Sky dial', round: false,
      bg: function () { return sky; },
      draw: function (t, opt) {
        var a = angles(t, opt.sweep), i;
        for (i = 0; i < 12; i++) {
          var ang = i / 12 * TAU, card = i % 3 === 0;
          var pts = card ? bar(97, 113, 3.4, 3.4) : bar(102, 113, 2.2, 2.2);
          hand(ang, grow(pts, 1.0), edge, 0.26);
          hand(ang, pts, white);
        }
        // complications: weather at 9, date at 3
        var tw = textWidth('24°', 18, 500), gw = 22 + 4 + tw, gx = 64 - gw / 2;
        weatherIcon(gx + 9, 121);
        text('24°', gx + 26, 120, 18, 500, white, 'auto', 'l');
        text(DAYS[t.dow] + ' ' + t.date, 176, 120, 18, 500, white, 'auto', 'c');
        haloHand(a.h, [[-12, -2.9], [55, -2.3], [59, 0], [55, 2.3], [-12, 2.9]]);
        haloHand(a.m, [[-15, -2.3], [90, -1.75], [94, 0], [90, 1.75], [-15, 2.3]]);
        disc(C, C, 5.6, edge, 0.3);
        disc(C, C, 4.2, white);
        disc(C, C, 1.4, [90, 140, 210]);
      }
    });
  })();

  /* 3-6 Chronograph-inspired */
  (function () {
    var sub6 = [120, 171], sub9 = [69, 120], SR = 24;
    var black = [24, 26, 30], white = [246, 246, 242], accent = [224, 82, 40], label = [150, 156, 164];
    function silver(x, y) {
      var ty = clamp01(y / 240);
      return mix([232, 234, 236], [188, 192, 198], ty);
    }
    function subdial(x, y, s) {
      var dx = x - s[0], dy = y - s[1], d = Math.sqrt(dx * dx + dy * dy);
      return d;
    }
    before36 = ({
      id: '3-6-before', name: 'Chronograph-inspired (before)', round: true,
      bg: function (mode) {
        var outer = outerBg(mode);
        return function (x, y) {
          var dx = x - C, dy = y - C, d = Math.sqrt(dx * dx + dy * dy);
          var cOut = clamp01(119.5 - d + 0.5);
          if (cOut <= 0) return outer(x, y);
          var ty = clamp01(y / 240);
          // polished case rim
          var rim = mix([226, 228, 232], [92, 96, 102], smooth(0, 1, ty));
          // dark outer scale
          var c = mix(rim, [32, 35, 40], clamp01(114.5 - d + 0.5));
          // silver main dial
          var dl = silver(x, y);
          c = mix(c, dl, clamp01(103 - d + 0.5));
          // dark sub-dials with concentric (azurage) grooves and a bright bevel
          [sub6, sub9].forEach(function (s) {
            var sd = subdial(x, y, s);
            if (sd > SR + 2) return;
            var g = 1 + 0.09 * Math.sin(sd * 2.4);
            var dark = [30 * g, 34 * g, 40 * g];
            var bevel = clamp01(1 - Math.abs(sd - SR - 0.6) / 1.0);
            var inner = clamp01(SR - sd + 0.5);
            var cc = mix(c, mix([120, 124, 130], [250, 250, 252], clamp01(0.5 - (y - s[1]) / SR)), bevel);
            c = mix(cc, dark, inner);
          });
          return cOut >= 1 ? c : mix(outer(x, y), c, cOut);
        };
      },
      draw: function (t, opt) {
        var a = angles(t, opt.sweep), i, ang;
        // outer scale: 1 px minute lines, 5-minute bars
        for (i = 0; i < 60; i++) {
          ang = i / 60 * TAU;
          if (i % 5) onePx(ang, 107.5, 112, white, 0.85);
          else radial(ang, 105.5, 113, 1.7, white);
        }
        // applied batons: dark lacquer with a polished highlight edge
        for (i = 0; i < 12; i++) {
          ang = i / 12 * TAU;
          var offs = i === 0 ? [-3.4, 3.4] : [0];
          offs.forEach(function (o) {
            var cx = C + o * Math.cos(ang), cy = C + o * Math.sin(ang), w = i === 0 ? 3.6 : 4.8;
            hand(ang, bar(82, 99, w, w), [0, 0, 0], 0.28, cx, cy, 0.8, 1.3);
            hand(ang, bar(82, 99, w, w), black, 1, cx, cy);
            hand(ang, [[82.6, -w / 2 + 0.4], [98.4, -w / 2 + 0.4], [98.4, -w / 2 + 1.5], [82.6, -w / 2 + 1.5]], [236, 238, 242], 0.9, cx, cy);
          });
        }
        // running seconds at 6
        var sx = sub6[0], sy = sub6[1];
        for (i = 0; i < 12; i++) {
          ang = i / 12 * TAU;
          if (i % 3) onePx(ang, 19.5, 23, white, 0.8, sx, sy);
          else radial(ang, 18, 23, 1.6, white, 1, sx, sy);
        }
        // day of week at 9
        var dx0 = sub9[0], dy0 = sub9[1], D1 = ['S', 'M', 'T', 'W', 'T', 'F', 'S'];
        for (i = 0; i < 7; i++) {
          ang = i / 7 * TAU;
          var cur = i === t.dow;
          text(D1[i], dx0 + 16 * Math.sin(ang), dy0 - 16 * Math.cos(ang), 9, 700, cur ? accent : label, [32, 36, 42], 'c');
        }
        var dang = t.dow / 7 * TAU;
        hand(dang, [[-4, -1.1], [9, -0.8], [11.5, 0], [9, 0.8], [-4, 1.1]], white, 1, dx0, dy0);
        disc(dx0, dy0, 2.4, white);
        // small seconds hand
        hand(a.s, [[-6, -0.9], [21.5, -0.6], [21.5, 0.6], [-6, 0.9]], accent, 1, sx, sy);
        disc(sx, sy, 2.4, accent);
        // main hands: dark batons with a white lume insert
        var hp = [[-12, -3.5], [52, -3.0], [57, 0], [52, 3.0], [-12, 3.5]];
        var mp = [[-14, -2.8], [88, -2.3], [94, 0], [88, 2.3], [-14, 2.8]];
        hand(a.h, hp, [0, 0, 0], 0.3, C, C, 1.2, 2.0);
        hand(a.m, mp, [0, 0, 0], 0.3, C, C, 1.2, 2.0);
        hand(a.h, hp, black); hand(a.h, [[12, -1.5], [50, -1.25], [50, 1.25], [12, 1.5]], white);
        hand(a.m, mp, black); hand(a.m, [[14, -1.15], [86, -0.95], [86, 0.95], [14, 1.15]], white);
        disc(C, C, 4.8, black);
        disc(C, C, 2.0, accent);
      }
    });
  })();

  /* 3-6 Chronograph-inspired, tri-compax (no running seconds) */
  (function () {
    var subs = { d9: [70, 120], d3: [170, 120], d6: [120, 170] }, SR = 23;
    var black = [22, 24, 28], white = [244, 245, 246], accent = [226, 78, 36];
    var label = [168, 174, 182], subBg = [34, 38, 44], ringBg = [28, 31, 36], trackC = [46, 50, 56];
    var LX = -0.5, LY = -0.866, TL = Math.atan2(LY, LX);
    var steelD = [96, 100, 108], steelL = [250, 251, 253];
    function lit(nx, ny, bias) { return mix(steelD, steelL, clamp01(0.5 + 0.5 * (nx * LX + ny * LY) + (bias || 0))); }
    var TACHY = [500, 400, 300, 250, 200, 180, 160, 140, 120, 110, 100, 90, 80, 70];
    var TMINOR = [];
    (function () {
      var v;
      for (v = 65; v < 200; v += 5) if (TACHY.indexOf(v) < 0) TMINOR.push(v);
      for (v = 210; v < 300; v += 10) if (TACHY.indexOf(v) < 0) TMINOR.push(v);
      for (v = 325; v < 500; v += 25) if (TACHY.indexOf(v) < 0) TMINOR.push(v);
    })();
    function tachyAng(v) { return (3600 / v) / 60 * TAU; }
    function subdialBg(c, x, y, s) {
      var dx = x - s[0], dy = y - s[1], d = Math.sqrt(dx * dx + dy * dy);
      if (d > SR + 2.5) return c;
      // recessed bevel: lower inner wall catches the light, upper wall in shade
      var bev = mix([70, 74, 80], [226, 228, 232], clamp01(0.5 + 0.6 * dy / SR));
      var cb = mix(c, bev, clamp01(SR + 1.8 - d + 0.5));
      // stepped concentric rings (two colour steps every 1.6 px)
      var k = Math.floor(d / 1.6) & 1;
      var g = k ? 1.08 : 0.97;
      var face = [subBg[0] * g, subBg[1] * g, subBg[2] * g];
      face = mix(face, [16, 18, 21], clamp01(1 - Math.abs(d - SR + 0.3) / 0.9) * 0.8); // shadow line at the rim
      return mix(cb, face, clamp01(SR - d + 0.5));
    }
    function hairRing(d, r, w) { return clamp01(1 - Math.abs(d - r) / w); }
    function subTicks(s, n, r0, r1, every, colMinor) {
      for (var i = 0; i < n; i++) {
        var ang = i / n * TAU;
        if (every && i % every === 0) radial(ang, r0 - 1.5, r1, 1.5, white, 1, s[0], s[1]);
        else onePx(ang, r0, r1, colMinor || white, 0.85, s[0], s[1]);
      }
    }
    function subHand(s, ang, L) {
      hand(ang, [[-5, -1.0], [L - 3, -0.75], [L, 0], [L - 3, 0.75], [-5, 1.0]], accent, 1, s[0], s[1]);
      disc(s[0], s[1], 2.5, accent);
      disc(s[0], s[1], 1.0, [60, 20, 10]);
    }
    faces.push({
      id: '3-6', name: 'Chronograph-inspired', round: true,
      bg: function (mode) {
        var outer = outerBg(mode);
        return function (x, y) {
          var dx = x - C, dy = y - C, d = Math.sqrt(dx * dx + dy * dy);
          var cOut = clamp01(119.5 - d + 0.5);
          if (cOut <= 0) return outer(x, y);
          var th = Math.atan2(dy, dx), cl = Math.cos(th - TL);
          // polished case: outer chamfer lit towards the light, inner step reversed, bright line between
          var cham = mix([74, 78, 86], [246, 247, 250], clamp01(0.5 + 0.5 * cl));
          var step = mix([72, 76, 84], [214, 217, 222], clamp01(0.5 - 0.42 * cl));
          var c = d > 116.5 ? cham : step;
          c = mix(c, [255, 255, 255], hairRing(d, 116.5, 0.8) * 0.7);
          // dark tachymeter ring
          c = mix(c, ringBg, clamp01(113.5 - d + 0.5));
          c = mix(c, [10, 11, 13], hairRing(d, 113.2, 0.7) * 0.6);
          // silver dial, faint brushed sunray
          var ty = clamp01(y / 240);
          var sv = mix([234, 236, 238], [194, 198, 204], ty);
          var sb = 1 + 0.025 * Math.cos(2 * (th - TL - Math.PI / 2));
          sv = [sv[0] * sb, sv[1] * sb, sv[2] * sb];
          c = mix(c, sv, clamp01(101.5 - d + 0.5));
          // track boundary hairlines
          c = mix(c, trackC, Math.max(hairRing(d, 101.2, 0.6), hairRing(d, 94.5, 0.6)) * 0.85);
          c = subdialBg(c, x, y, subs.d9);
          c = subdialBg(c, x, y, subs.d3);
          c = subdialBg(c, x, y, subs.d6);
          return cOut >= 1 ? c : mix(outer(x, y), c, cOut);
        };
      },
      draw: function (t, opt) {
        var a = angles(t, false), i, ang;
        // tachymeter-style ring: numerals, major and minor hashes
        TACHY.forEach(function (v) {
          var g = tachyAng(v);
          onePx(g, 101.6, 104.2, white, 1);
          text(String(v), C + 108.2 * Math.sin(g), C - 108.2 * Math.cos(g), 8, 600, [226, 228, 232], ringBg, 'c');
        });
        poly(shape(0, [[101.6, -3], [101.6, 3], [106.5, 0]]), white);
        TMINOR.forEach(function (v) { onePx(tachyAng(v), 101.6, 103.2, [150, 154, 160], 1); });
        // minute / seconds track with half-second hashes
        for (i = 0; i < 120; i++) {
          ang = i / 120 * TAU;
          if (i % 10 === 0) radial(ang, 94.5, 101.2, 1.6, black);
          else if (i % 2 === 0) onePx(ang, 96.3, 101.2, trackC, 1);
          else onePx(ang, 98.6, 101.2, trackC, 0.75);
        }
        // applied faceted batons with a black lacquer insert, Arabic 12
        for (i = 1; i < 12; i++) {
          ang = i / 12 * TAU;
          var s = Math.sin(ang), co = Math.cos(ang), w = 5.2;
          hand(ang, bar(79, 92.5, w, w), [0, 0, 0], 0.3, C, C, 0.8, 1.3);
          hand(ang, [[79, -w / 2], [92.5, -w / 2], [92.5, 0], [79, 0]], lit(-co, -s, 0.05));
          hand(ang, [[79, 0], [92.5, 0], [92.5, w / 2], [79, w / 2]], lit(co, s, -0.05));
          hand(ang, bar(80.4, 91.1, 2.0, 2.0), black);
        }
        text('12', C, 35, 18, 700, black, 'auto', 'c');
        text('AUTOMATIC', C, 66, 8, 500, [84, 88, 96], 'auto', 'c');
        // sub-dial at 9: month
        var s9 = subs.d9;
        subTicks(s9, 12, 19.8, 22.2, 0);
        var M1 = ['J', 'F', 'M', 'A', 'M', 'J', 'J', 'A', 'S', 'O', 'N', 'D'], mon = t.mon || 0;
        for (i = 0; i < 12; i++) {
          ang = i / 12 * TAU;
          text(M1[i], s9[0] + 14.6 * Math.sin(ang), s9[1] - 14.6 * Math.cos(ang), 7, 700, i === mon ? accent : label, 'auto', 'c');
        }
        subHand(s9, mon / 12 * TAU, 10);
        // sub-dial at 3: weekday, Monday at the top
        var s3 = subs.d3, D1 = ['M', 'T', 'W', 'T', 'F', 'S', 'S'], today = (t.dow + 6) % 7;
        for (i = 0; i < 7; i++) {
          ang = i / 7 * TAU;
          onePx(ang, 19.8, 22.2, white, 0.9, s3[0], s3[1]);
          text(D1[i], s3[0] + 14.5 * Math.sin(ang), s3[1] - 14.5 * Math.cos(ang), 8, 700, i === today ? accent : label, 'auto', 'c');
        }
        subHand(s3, today / 7 * TAU, 10);
        // sub-dial at 6: 24-hour indicator
        var s6 = subs.d6;
        subTicks(s6, 24, 19.5, 22.2, 6);
        [['24', 0], ['6', 6], ['12', 12], ['18', 18]].forEach(function (m) {
          var g = m[1] / 24 * TAU;
          text(m[0], s6[0] + 12.5 * Math.sin(g), s6[1] - 12.5 * Math.cos(g), 7, 600, label, 'auto', 'c');
        });
        subHand(s6, (t.h + t.m / 60) / 24 * TAU, 18);
        // main hands: black batons with lume inserts
        var hp = [[-14, -3.8], [70, -3.1], [76, 0], [70, 3.1], [-14, 3.8]];
        var mp = [[-16, -3.0], [92, -2.3], [99, 0], [92, 2.3], [-16, 3.0]];
        hand(a.h, hp, [0, 0, 0], 0.3, C, C, 1.3, 2.1);
        hand(a.m, mp, [0, 0, 0], 0.3, C, C, 1.3, 2.1);
        hand(a.h, hp, black); hand(a.h, [[14, -1.6], [68, -1.3], [68, 1.3], [14, 1.6]], white);
        hand(a.m, mp, black); hand(a.m, [[16, -1.25], [90, -1.0], [90, 1.0], [16, 1.25]], white);
        disc(C, C, 5.2, black);
        disc(C, C, 3.0, [200, 204, 210]);
        disc(C, C, 1.5, accent);
      }
    });
  })();

  /* ---------- frame ---------- */
  function render(face, t, opt) {
    stats = { poly: 0, disc: 0, line: 0, text: 0 };
    fillBackground(face.bg(opt.bg || 'black'));
    face.draw(t, opt);
    return stats;
  }
  // final RGB565 -> RGBA8888 (as the panel shows it)
  function toRGBA(out) {
    for (var i = 0, j = 0; i < W * H * 3; i += 3, j += 4) {
      var r5 = Math.round(fb[i] * 31 / 255), g6 = Math.round(fb[i + 1] * 63 / 255), b5 = Math.round(fb[i + 2] * 31 / 255);
      out[j] = (r5 << 3) | (r5 >> 2); out[j + 1] = (g6 << 2) | (g6 >> 4); out[j + 2] = (b5 << 3) | (b5 >> 2); out[j + 3] = 255;
    }
    return out;
  }
  function timeOf(d) {
    return { h: d.getHours(), m: d.getMinutes(), s: d.getSeconds(), ms: d.getMilliseconds(), dow: d.getDay(), date: d.getDate(), mon: d.getMonth() };
  }

  return {
    W: W, H: H, faces: faces, before36: before36, render: render, toRGBA: toRGBA, timeOf: timeOf,
    setTextHook: function (f) { textHook = f; glyphCache = {}; }
  };
})();
if (typeof module !== 'undefined') module.exports = CF;
