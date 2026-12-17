// Headless check: render frames with the engine and write PNG contact sheets.
const zlib = require('zlib'), fs = require('fs');
const E = require(process.argv[2] || './engine.js');
const outDir = process.argv[3] || '.';
function png(w, h, rgba) {
  const crcT = new Int32Array(256); for (let n = 0; n < 256; n++) { let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; crcT[n] = c; }
  const crc = (b) => { let c = -1; for (const x of b) c = crcT[(c ^ x) & 255] ^ (c >>> 8); return (c ^ -1) >>> 0; };
  const chunk = (t, d) => { const l = Buffer.alloc(4); l.writeUInt32BE(d.length); const td = Buffer.concat([Buffer.from(t), d]); const c = Buffer.alloc(4); c.writeUInt32BE(crc(td)); return Buffer.concat([l, td, c]); };
  const raw = Buffer.alloc((w * 4 + 1) * h); for (let y = 0; y < h; y++) { raw[y * (w * 4 + 1)] = 0; rgba.copy(raw, y * (w * 4 + 1) + 1, y * w * 4, (y + 1) * w * 4); }
  const ih = Buffer.alloc(13); ih.writeUInt32BE(w, 0); ih.writeUInt32BE(h, 4); ih[8] = 8; ih[9] = 6;
  return Buffer.concat([Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]), chunk('IHDR', ih), chunk('IDAT', zlib.deflateSync(raw)), chunk('IEND', Buffer.alloc(0))]);
}
function sheet(name, tiles, cols, scale) {
  scale = scale || 1; const tw = 240 * scale + 6, rows = Math.ceil(tiles.length / cols), Wd = cols * tw, Hd = rows * tw;
  const buf = Buffer.alloc(Wd * Hd * 4, 40);
  tiles.forEach((t, i) => { const ox = (i % cols) * tw + 3, oy = Math.floor(i / cols) * tw + 3;
    for (let y = 0; y < 240 * scale; y++) for (let x = 0; x < 240 * scale; x++) { const v = t[Math.floor(y / scale) * 240 + Math.floor(x / scale)]; const o = ((oy + y) * Wd + ox + x) * 4; buf[o] = v & 255; buf[o + 1] = (v >>> 8) & 255; buf[o + 2] = (v >>> 16) & 255; buf[o + 3] = 255; } });
  fs.writeFileSync(outDir + '/' + name, png(Wd, Hd, buf));
}
const CONDS = ['sunny', 'clear-night', 'partlycloudy', 'cloudy', 'fog', 'rainy', 'pouring', 'snowy', 'snowy-rainy', 'hail', 'lightning', 'lightning-rainy', 'windy', 'exceptional'];
const tms = +(process.argv[4] || 12000);
let t0 = Date.now(), n = 0;
const tiles = CONDS.map(c => { const o = new Uint32Array(57600); E.renderSky(c, c === 'clear-night' ? -14 : 55, tms, 333, o); n++; return o; });
sheet('conds.png', tiles, 5);
const els = [-15, -5, 0, 6, 20, 55];
for (const c of (process.argv[5] || 'partlycloudy').split(',')) {
  sheet('times-' + c + '.png', els.map(e => { const o = new Uint32Array(57600); E.renderSky(c, e, tms, 333, o); n++; return o; }), 6);
}
sheet('fun.png', E.FUN.map((f, i) => { const o = new Uint32Array(57600); E.renderFun(i, tms, o); n++; return o; }), 4);
const dt = Date.now() - t0;
// timing of steady-state frames
t0 = Date.now(); const o = new Uint32Array(57600); let m = 0;
for (let k = 0; k < 60; k++) { E.renderSky(CONDS[k % 14], 30, 1000 + k * 333, 333, o); m++; }
for (let k = 0; k < 40; k++) { E.renderFun(k % 8, 1000 + k * 333, o); m++; }
console.log('rendered', n, 'tiles in', dt, 'ms; steady', ((Date.now() - t0) / m).toFixed(2), 'ms/frame');
for (const c of CONDS) { const F = E.renderSky(c, 55, tms, 333, o); const i = E.skyOpsInfo(F); console.log(c.padEnd(16), F.kind.padEnd(8), 'ops', i.inner, '+', i.row.toFixed(1), '=', i.total, 'lk', i.lk, 'flash', i.flashKB.toFixed(1), 'KB ram', i.ramKB.toFixed(2), i.extra); }
E.FUN.forEach((f, i) => { const k = E.funOpsInfo(i); console.log(f.id, f.name.padEnd(12), 'ops', k.inner, '+', k.row.toFixed(1), '=', k.total, 'lk', k.lk, 'flash', k.flashKB.toFixed(2), 'KB ram', k.ramKB.toFixed(2)); });
let tot = 0; for (const k in E.FLASH) tot += E.FLASH[k]; console.log('flash total', (tot / 1024).toFixed(1), 'KB', E.FLASH);
