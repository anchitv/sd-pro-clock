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
        subTicks(s9, 12, 19.5, 22.2, 3);
        [['JAN', 0], ['APR', 3], ['JUL', 6], ['OCT', 9]].forEach(function (m) {
          var g = m[1] / 12 * TAU, rr = (m[1] % 6 === 0) ? 13 : 11.5;
          text(m[0], s9[0] + rr * Math.sin(g), s9[1] - rr * Math.cos(g), 7, 600, label, 'auto', 'c');
        });
        subHand(s9, (t.mon || 0) / 12 * TAU, 18);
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

