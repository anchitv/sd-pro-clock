(function () {
  'use strict';
  var INFO = {
    '3-1': {
      arch: 'Archetype: the mid-century Bauhaus-school wall and kitchen clock. It works because almost nothing is there: hairline minute ticks, thin batons and straight hands on warm paper, and one small orange centre cap as the only colour.',
      shape: 'Fills the square: the warm paper runs to the corners, the marks sit on a circle.',
      ram: '~1 KB row accumulator; dial gradient computed per pixel (no buffer); one 11 px font (flash).'
    },
    '3-2': {
      arch: 'Archetype: the railway-platform and schoolroom wall clock. It works because every mark is a bold black bar on white, readable from across the room; the 60-minute track gives the exact minute; thick flat-ended hands keep it plain and functional.',
      shape: 'A round clock with a dark case on a background (black or the weather sky).',
      ram: '~1 KB row accumulator; case shading and dial computed per pixel; no font.'
    },
    '3-3': {
      arch: 'Archetype: the gold-on-sunburst dress watch. It works because the navy dial brightens and darkens with angle like brushed metal, while the faceted gold batons and dauphine hands are lit from one fixed direction, so one facet of each is always bright, even as the hands turn.',
      shape: 'Fills the square: the sunburst runs to the corners inside and outside a thin gold chapter ring.',
      ram: '~1 KB row accumulator; sunburst needs atan2 per pixel (polynomial approximation or a 512-entry LUT, ~1 KB); one 13 px font, digits only (flash).'
    },
    '3-4': {
      arch: 'Archetype: the military field watch. It works because big cream numerals on matte black and a railroad minute track give the highest legibility; lume-filled sword hands with a thin steel outline and an orange tip on the minute hand add just enough character.',
      shape: 'Fills the square: matte black to the edges, so it also matches a black screen bezel.',
      ram: '~1 KB row accumulator; one 23 px weight-600 font, digits only (~3 KB flash at 4 bpp).'
    },
    '3-5': {
      arch: 'Archetype: the minimal dial laid over a picture, as on many modern desk clocks and phone lock screens. It works because the live sky does the decorating; the face adds only thin white marks and hands with a soft dark edge so they stay readable over blue and over cloud.',
      shape: 'Fills the square: the weather sky is the dial.',
      ram: '~1 KB row accumulator; sky is the existing weather background; one 18 px font (flash); weather icon from the existing icon set.'
    },
    '3-6': {
      arch: 'Archetype: the 1960s-70s two-tone ("panda") tri-compax racing chronograph. It works because three dark recessed sub-dials in a balanced triangle, a fine track and a numbered tachymeter-style ring give the silver dial structure, and every sub-dial carries real information (month at 9, weekday at 3, 24-hour at 6), so nothing is fake chronograph clutter.',
      shape: 'A round watch with a polished case on a background (black or the weather sky).',
      ram: '~1 KB row accumulator; case, ring, dial and stepped sub-dial grooves computed per pixel (3 sub-dial distance tests per pixel); fonts in flash: 8 px weight 600 digits, 7-8 px weight 700 letters, 18 px weight 700 digits, 8 px "AUTOMATIC".'
    }
  };

  // Text: canvas fillText (ESPHome glyphs are pre-rasterised the same way), alpha handed to the renderer.
  function hook(str, px, weight) {
    var font = weight + ' ' + px + 'px RobotoLocal';
    var c = document.createElement('canvas'), x = c.getContext('2d');
    x.font = font;
    var w = Math.ceil(x.measureText(str).width) + 6, h = Math.ceil(px * 1.5) + 4;
    c.width = w; c.height = h; x = c.getContext('2d');
    x.font = font; x.fillStyle = '#fff'; x.fillText(str, 3, Math.ceil(px * 1.15) + 2);
    var d = x.getImageData(0, 0, w, h).data, a = new Uint8Array(w * h), L = w, T = h, R = -1, B = -1;
    for (var j = 0; j < h; j++) for (var i = 0; i < w; i++) {
      var v = d[(j * w + i) * 4 + 3]; a[j * w + i] = v;
      if (v > 24) { if (i < L) L = i; if (i > R) R = i; if (j < T) T = j; if (j > B) B = j; }
    }
    return { w: w, h: h, a: a, inkL: L, inkT: T, inkW: R - L + 1, inkH: B - T + 1 };
  }

  function paint(canvas, face, t, opt) {
    var st = CF.render(face, t, opt);
    var ctx = canvas.getContext('2d');
    var img = ctx.createImageData(240, 240);
    CF.toRGBA(img.data);
    ctx.putImageData(img, 0, 0);
    return st;
  }
  function statLine(st) {
    return st.poly + ' polygons, ' + st.disc + ' discs/rings, ' + st.line + ' Wu hairlines, ' + st.text + ' text strings per frame';
  }
  function el(tag, cls, html) { var e = document.createElement(tag); if (cls) e.className = cls; if (html !== undefined) e.innerHTML = html; return e; }
  function radios(name, opts, onChange) {
    var box = el('div', 'ctl');
    opts.forEach(function (o, k) {
      var lab = el('label'), inp = document.createElement('input');
      inp.type = 'radio'; inp.name = name; inp.value = o[0]; if (!k) inp.checked = true;
      inp.addEventListener('change', function () { onChange(o[0]); });
      lab.appendChild(inp); lab.appendChild(document.createTextNode(' ' + o[1]));
      box.appendChild(lab);
    });
    return box;
  }

  var STATIC_T = { h: 10, m: 8, s: 0, ms: 0, dow: 6, date: 12, mon: 11 };
  var live = [];

  function build() {
    var root = document.getElementById('faces');
    CF.faces.forEach(function (f) {
      var info = INFO[f.id];
      var card = el('section', 'card');
      card.id = 'face-' + f.id;
      card.appendChild(el('h2', null, '<span class="num">' + f.id + '</span> ' + f.name));
      card.appendChild(el('p', 'arch', info.arch));
      var state = { sweep: false, bg: 'black', key: '' };
      var ctl = el('div', 'ctls');
      if (f.round) {
        ctl.appendChild(el('span', 'ctlname', 'Background:'));
        ctl.appendChild(radios('bg-' + f.id, [['black', 'black'], ['sky', 'sky']], function (v) { state.bg = v; state.key = ''; }));
      }
      if (f.round) card.appendChild(ctl);
      var row = el('div', 'row');
      var fig = el('figure');
      var cv = document.createElement('canvas'); cv.width = 240; cv.height = 240;
      fig.appendChild(cv);
      var cap = el('figcaption', null, 'Live, current local time, updated each minute (2&times;)');
      fig.appendChild(cap);
      row.appendChild(fig);
      var bgs = f.round ? ['black', 'sky'] : ['black'];
      var st;
      bgs.forEach(function (b) {
        var fs = el('figure'), c2 = document.createElement('canvas'); c2.width = 240; c2.height = 240;
        st = paint(c2, f, STATIC_T, { sweep: false, bg: b });
        fs.appendChild(c2);
        fs.appendChild(el('figcaption', null, '10:08, Sat 12 Dec' + (f.round ? ', on ' + b : '') + ' (2&times;)'));
        row.appendChild(fs);
      });
      if (f.id === '3-6' && CF.before36) {
        var fb4 = el('figure', 'before'), c4 = document.createElement('canvas'); c4.width = 240; c4.height = 240;
        paint(c4, CF.before36, { h: 10, m: 8, s: 42, ms: 0, dow: 6, date: 12, mon: 11 }, { sweep: false, bg: 'black' });
        fb4.appendChild(c4);
        fb4.appendChild(el('figcaption', null, '<b>before</b>: the previous 3-6, as shown last round at 10:08:42 (2&times;)'));
        row.appendChild(fb4);
      }
      card.appendChild(row);
      card.appendChild(el('p', 'meta', '<b>Shape:</b> ' + info.shape));
      var stats = el('p', 'meta', '<b>Budget at 10:08:</b> ' + statLine(st) + ', redrawn once per minute (no seconds hand).');
      card.appendChild(stats);
      card.appendChild(el('p', 'meta', '<b>Working RAM (estimate):</b> ' + info.ram));
      root.appendChild(card);
      live.push({ face: f, canvas: cv, state: state });
    });
  }

  function tick() {
    var now = new Date(), t = CF.timeOf(now);
    t.s = 0; t.ms = 0; // hands move once per minute
    live.forEach(function (L) {
      var key = t.h + ':' + t.m + ':' + t.dow + L.state.bg;
      if (key === L.state.key) return;
      L.state.key = key;
      paint(L.canvas, L.face, t, L.state);
    });
    requestAnimationFrame(tick);
  }

  function start() {
    CF.setTextHook(hook);
    build();
    tick();
  }
  var loads = ['400 11px RobotoLocal', '500 13px RobotoLocal', '600 23px RobotoLocal', '700 9px RobotoLocal'];
  // one variable font file covers every weight
  if (document.fonts && document.fonts.load) {
    Promise.all(loads.map(function (f) { return document.fonts.load(f, '0123456789SATMONWDFHRUJLPCIBG°'); }))
      .then(start, start);
  } else start();
})();
