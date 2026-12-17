'use strict';
/* =====================================================================
   Background engine. Integer per-pixel maths, written in the shape of the
   planned C++ (ESP32-C2, 4 strips of 60 rows, RGB565 output).
   Rules used everywhere below:
   - Inner pixel loops use only integer add/sub/shift/and/or/compare,
     one occasional integer multiply, and typed-array lookups.
   - Float is used only per frame or at "build time" (table generation).
     Per-row work is integer, except where a comment says "per row float".
   - Every pixel goes through a per-row palette of NL levels x 4 x-phases,
     which already contains the Bayer 4x4 dither for this row (y&3).
   ===================================================================== */
const W = 240, H = 240, STRIP = 60;
const BAYER4 = new Uint8Array([0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5]);
const OPT = { dither: true };

/* ---------- helpers (build time / per frame only) ---------- */
function mulberry(seed) { let a = seed >>> 0; return function () { a = (a + 0x6D2B79F5) | 0; let t = Math.imul(a ^ (a >>> 15), 1 | a); t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t; return ((t ^ (t >>> 14)) >>> 0) / 4294967296; }; }
function ihash(n) { n = (n ^ 61) ^ (n >>> 16); n = Math.imul(n, 9); n ^= n >>> 4; n = Math.imul(n, 0x27d4eb2d); n ^= n >>> 15; return n >>> 0; }
function clamp(v, a, b) { return v < a ? a : v > b ? b : v; }
function smooth(e0, e1, x) { const t = clamp((x - e0) / (e1 - e0), 0, 1); return t * t * (3 - 2 * t); }
function hex(h) { const n = parseInt(h.slice(1), 16); return [(n >> 16) & 255, (n >> 8) & 255, n & 255]; }
function mix(a, b, t) { return [a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t]; }
function scl(a, f) { return [a[0] * f, a[1] * f, a[2] * f]; }
function lum(c) { return 0.3 * c[0] + 0.59 * c[1] + 0.11 * c[2]; }
function sat(c, s) { const l = lum(c); return mix([l, l, l], c, s); }
function keyInterp(keys, x) { // keys: [[x, value...]] numeric or colour arrays
  if (x <= keys[0][0]) return keys[0].slice(1);
  for (let i = 1; i < keys.length; i++) if (x <= keys[i][0]) {
    const a = keys[i - 1], b = keys[i], t = (x - a[0]) / (b[0] - a[0]);
    return a.slice(1).map((v, j) => Array.isArray(v) ? mix(v, b[j + 1], t) : v + (b[j + 1] - v) * t);
  }
  return keys[keys.length - 1].slice(1);
}

/* ---------- flash tables (generated here = "build time") ---------- */
const FLASH = {};   // name -> bytes as stored on the device
function flash(name, bytes, arr) { FLASH[name] = bytes; return arr; }

function perlinTile(w, h, cell, seed) {
  const gw = Math.max(1, Math.round(w / cell)), gh = Math.max(1, Math.round(h / cell));
  const R = mulberry(seed), GX = new Float32Array(gw * gh), GY = new Float32Array(gw * gh);
  for (let i = 0; i < gw * gh; i++) { const a = R() * Math.PI * 2; GX[i] = Math.cos(a); GY[i] = Math.sin(a); }
  const out = new Float32Array(w * h), cx = w / gw, cy = h / gh;
  for (let y = 0; y < h; y++) {
    const fy = (y + 0.5) / cy, iy = Math.floor(fy), ty = fy - iy, sy = ty * ty * ty * (ty * (ty * 6 - 15) + 10), j0 = (iy % gh) * gw, j1 = ((iy + 1) % gh) * gw;
    for (let x = 0; x < w; x++) {
      const fx = (x + 0.5) / cx, ix = Math.floor(fx), tx = fx - ix, sx = tx * tx * tx * (tx * (tx * 6 - 15) + 10), i0 = ix % gw, i1 = (ix + 1) % gw;
      const a = GX[j0 + i0] * tx + GY[j0 + i0] * ty, b = GX[j0 + i1] * (tx - 1) + GY[j0 + i1] * ty;
      const c = GX[j1 + i0] * tx + GY[j1 + i0] * (ty - 1), d = GX[j1 + i1] * (tx - 1) + GY[j1 + i1] * (ty - 1);
      const ab = a + (b - a) * sx, cd = c + (d - c) * sx; out[y * w + x] = ab + (cd - ab) * sy;
    }
  }
  return out;
}
function equalise(f) {
  const n = f.length, ord = Array.from({ length: n }, (_, i) => i).sort((a, b) => f[a] - f[b]);
  const e = new Float32Array(n); for (let r = 0; r < n; r++) e[ord[r]] = (r + 0.5) / n; return e;
}
function fbm(w, h, octs, seed) { // octs: [cell, amp, billow]
  const f = new Float32Array(w * h);
  octs.forEach(([c, a, b], o) => { const n = perlinTile(w, h, c, seed + o * 17); for (let i = 0; i < f.length; i++) f[i] += a * (b ? 0.3 - Math.abs(n[i]) : n[i]); });
  return f;
}

/* T1: cumulus texture 256x128, byte = density(4 bits) << 4 | sun-light(4 bits).
   Light is baked by marching toward a sun on the right of the screen (+u, -v). */
const T1W = 256, T1H = 128;
const T1 = flash('T1 cloud 256x128 (density4|light4)', T1W * T1H, new Uint8Array(T1W * T1H));
(function () {
  const e = equalise(fbm(T1W, T1H, [[64, 1, 0], [32, .55, 0], [16, .36, 1], [8, .2, 1], [4, .11, 1], [2, .05, 0]], 11));
  const dx = 0.92, dy = -0.40;
  for (let y = 0; y < T1H; y++) for (let x = 0; x < T1W; x++) {
    let s = 0;
    for (let k = 1; k <= 8; k++) {
      const sx = Math.round(x + dx * k * 2.4), sy = Math.round(y + dy * k * 2.4);
      s += Math.max(0, e[((sy % T1H + T1H) % T1H) * T1W + ((sx % T1W + T1W) % T1W)] - 0.5);
    }
    const i = y * T1W + x, L = Math.exp(-s * 1.7);
    const D = clamp(Math.floor(e[i] * 16 + ((ihash(i) & 255) / 256 - 0.5) * 0.3), 0, 15);
    const Lq = clamp(Math.floor(L * 15 + 0.5 + ((ihash(i + 99991) & 255) / 256 - 0.5) * 0.45), 0, 15);
    T1[i] = (D << 4) | Lq;
  }
})();

/* T2: general fBm 128x128, 8-bit (stratus scud, fog, cirrus, nebula, water, aurora rays). */
const T2W = 128, T2H = 128;
const T2 = flash('T2 fBm 128x128 8-bit', T2W * T2H, new Uint8Array(T2W * T2H));
(function () {
  const e = equalise(fbm(T2W, T2H, [[32, 1, 0], [16, .5, 0], [8, .28, 0], [4, .15, 0], [2, .07, 0]], 501));
  for (let i = 0; i < e.length; i++) T2[i] = clamp(Math.floor(e[i] * 256 + ((ihash(i + 7) & 255) / 256 - 0.5) * 0.8), 0, 255);
})();

/* RAIN: 128x64 streak tile. byte = streak id (7 bits, even) | tail bit.
   Density is chosen per condition by an id threshold (RMAP). */
const RW = 128, RH = 64;
const RAIN = flash('RAIN streak tile 128x64', RW * RH, new Uint8Array(RW * RH));
(function () {
  const R = mulberry(77);
  for (let s = 0; s < 230; s++) {
    const id = (2 + Math.floor(R() * 253)) & 0xFE, x0 = Math.floor(R() * RW), y0 = Math.floor(R() * RH), len = 5 + Math.floor(R() * 9);
    for (let k = 0; k < len; k++) {
      const y = (y0 + k) % RH, x = ((x0 - (k >> 2)) % RW + RW) % RW, tail = k < len * 0.45 ? 1 : 0;
      if (RAIN[y * RW + x] === 0) RAIN[y * RW + x] = id | tail;
    }
  }
})();

const SIN = flash('SIN 256 x int8', 256, new Int8Array(256));
for (let i = 0; i < 256; i++) SIN[i] = Math.round(127 * Math.sin(i * Math.PI / 128));

/* Star list: x, y, magnitude, twinkle phase (4 bytes each). */
const NSTAR = 170;
const STX = new Uint8Array(NSTAR), STY = new Uint8Array(NSTAR), STM = new Uint8Array(NSTAR), STP = new Uint8Array(NSTAR);
flash('star list 170 x 4 B', NSTAR * 4, null);
(function () {
  const R = mulberry(4242);
  for (let i = 0; i < NSTAR; i++) { STX[i] = Math.floor(R() * 240); STY[i] = Math.floor(Math.pow(R(), 1.35) * 236); STM[i] = Math.floor(40 + Math.pow(R(), 3.2) * 215); STP[i] = Math.floor(R() * 256); }
})();

/* Sun sprite 31x31 alpha (disc r=5.6 with AA limb + short bloom). */
const SUNA = flash('sun sprite 31x31 alpha', 961, new Uint8Array(961));
for (let y = 0; y < 31; y++) for (let x = 0; x < 31; x++) {
  const r = Math.hypot(x - 15, y - 15);
  const disc = clamp(5.9 - r, 0, 1), bloom = 0.75 * Math.exp(-Math.pow(Math.max(0, r - 5) / 3.2, 2)) + 0.25 * Math.exp(-Math.max(0, r - 5) / 5);
  SUNA[y * 31 + x] = Math.round(255 * clamp(Math.max(disc, bloom * (r > 15 ? 0 : 1) * (1 - r / 16)), 0, 1));
}
/* Moon sprite 19x19: luminance + alpha (waxing gibbous, maria from T2). */
const MOONL = new Uint8Array(361), MOONA = new Uint8Array(361);
flash('moon sprite 19x19 lum+alpha', 722, null);
for (let y = 0; y < 19; y++) for (let x = 0; x < 19; x++) {
  const dx = (x - 9) / 8.2, dy = (y - 9) / 8.2, r = Math.hypot(dx, dy), i = y * 19 + x;
  const a = clamp((1 - r) * 8.2 + 0.5, 0, 1);
  const z = Math.sqrt(Math.max(0, 1 - r * r));
  const mar = T2[(40 + y * 2) * T2W + 30 + x * 2] / 255;
  let l = 0.92 - 0.3 * smooth(0.55, 0.8, mar) - 0.12 * (1 - z);
  const term = smooth(-0.75, -0.45, dx * 1 + (1 - z) * 0.0);   // dark limb on the left
  l = l * (0.12 + 0.88 * term);
  MOONL[i] = Math.round(255 * clamp(l, 0, 1)); MOONA[i] = Math.round(255 * a);
}

/* ---------- per-row palette ---------- */
const MAXL = 32;
function levelSet() { return { n: 16, R: new Int16Array(MAXL), G: new Int16Array(MAXL), B: new Int16Array(MAXL), A: new Int16Array(MAXL), Hw: new Int16Array(MAXL), M: new Uint8Array(MAXL) }; }
function setLevel(L, k, col, alpha, hazeW, mode) { L.R[k] = Math.round(col[0]); L.G[k] = Math.round(col[1]); L.B[k] = Math.round(col[2]); L.A[k] = Math.round(alpha * 256); L.Hw[k] = Math.round((hazeW || 0) * 256); L.M[k] = mode || 0; }
const SKYR = new Int16Array(H), SKYG = new Int16Array(H), SKYB = new Int16Array(H), HZ = new Int16Array(H), ROWA = new Int16Array(H);
const FR = { hc: [0, 0, 0], fla: 0, fc: [255, 255, 255] }; // haze colour, flash amount (0..256), flash colour
const PAL = new Uint16Array(MAXL * 4);
function rowPal(y, L) {   // integer only; ~72 ops per level (4 dithered phases)
  const sr = SKYR[y], sg = SKYG[y], sb = SKYB[y], hz = HZ[y], ra = ROWA[y], bo = (y & 3) << 2;
  const hr = FR.hc[0], hg = FR.hc[1], hb = FR.hc[2], fla = FR.fla, fr = FR.fc[0], fg = FR.fc[1], fb = FR.fc[2], dith = OPT.dither;
  for (let k = 0; k < L.n; k++) {
    let tr = L.R[k], tg = L.G[k], tb = L.B[k];
    const hw = (hz * L.Hw[k]) >> 8;
    if (hw) { tr += ((hr - tr) * hw) >> 8; tg += ((hg - tg) * hw) >> 8; tb += ((hb - tb) * hw) >> 8; }
    let a = L.A[k] + ra; a = a < 0 ? 0 : a > 256 ? 256 : a;
    let r, g, b;
    if (L.M[k] === 0) { r = sr + (((tr - sr) * a) >> 8); g = sg + (((tg - sg) * a) >> 8); b = sb + (((tb - sb) * a) >> 8); }
    else { r = sr + ((tr * a) >> 8); g = sg + ((tg * a) >> 8); b = sb + ((tb * a) >> 8); if (r > 255) r = 255; if (g > 255) g = 255; if (b > 255) b = 255; }
    if (fla) { r += ((fr - r) * fla) >> 8; g += ((fg - g) * fla) >> 8; b += ((fb - b) * fla) >> 8; }
    const o = k << 2;
    for (let p = 0; p < 4; p++) {
      const t = dith ? BAYER4[bo + p] : 8;
      let r5 = (r + (t >> 1)) >> 3, g6 = (g + (t >> 2)) >> 2, b5 = (b + (t >> 1)) >> 3;
      if (r5 > 31) r5 = 31; if (g6 > 63) g6 = 63; if (b5 > 31) b5 = 31;
      PAL[o | p] = (r5 << 11) | (g6 << 5) | b5;
    }
  }
}
function setSkyRows(fn) { for (let y = 0; y < H; y++) { const c = fn(y / (H - 1), y); SKYR[y] = clamp(Math.round(c[0]), 0, 255); SKYG[y] = clamp(Math.round(c[1]), 0, 255); SKYB[y] = clamp(Math.round(c[2]), 0, 255); } }
function setRows(arr, fn) { for (let y = 0; y < H; y++) arr[y] = Math.round(fn(y / (H - 1), y)); }

/* ---------- glow: distance-squared -> level table (built per frame, RAM 2 KB) ---------- */
const GL = new Uint8Array(2048);
/* Ordered jitter for the glow: the distance squared is multiplied by 256 + k*bayer (per row 4-entry table),
   so level boundaries are dithered in the same 4x4 pattern as the colours. 1 lookup + 1 multiply per pixel. */
const MJ = new Int32Array(4);
function rowMJ(y, k) { const bo = (y & 3) << 2; for (let p = 0; p < 4; p++) MJ[p] = 256 + (OPT.dither ? BAYER4[bo + p] : 8) * k; }
const DB = new Int32Array(4);   // per-row additive Bayer offsets (0..15)*k
function rowDB(y, k) { const bo = (y & 3) << 2; for (let p = 0; p < 4; p++) DB[p] = (OPT.dither ? BAYER4[bo + p] : 8) * k; }
function buildGL(shift, NG, base, fn, jk) {  // fn(r) -> 0..1 ; jk = jitter strength used by the kernel
  const m = 1 + 7.5 * (jk || 0) / 256;
  for (let i = 0; i < 2048; i++) {
    const r = Math.sqrt(((i << shift) + (1 << shift) / 2) / m);
    const f = clamp(fn(r), 0, 1);
    GL[i] = (base + clamp(Math.floor(f * (NG - 1) + 0.5), 0, NG - 1)) << 2;
  }
}

/* ---------- perspective cloud plane (per-row setup, integer per pixel) ---------- */
function plane(tw, th, s0, dvTop, yh, ox, oy, shear) { return { tw, th, s0, K: dvTop * yh * yh, yh, ox, oy, sh: shear || 0 }; }
let PR_ROW = 0, PR_U = 0, PR_DU = 0;
function planeRow(P, y) {           // per row float (allowed); pixel loop is u += du
  const dist = P.yh - y, s = P.s0 * P.yh / dist;
  const v = Math.floor(P.K / dist + P.oy);
  PR_ROW = (((v % P.th) + P.th) % P.th) * P.tw;
  PR_U = Math.round((P.ox - 120 * s + P.sh * y) * 256);
  PR_DU = Math.round(s * 256);
}

/* ---------- 565 helpers for sprites (only a few hundred pixels per frame) ---------- */
function blend(buf, y0, x, y, r, g, b, a) {   // a: 0..256, ~20 ops per stamped pixel
  if (a <= 0 || x < 0 || x >= W || y < y0 || y >= y0 + STRIP) return;
  const i = (y - y0) * W + x, c = buf[i];
  let cr = (c >> 11) & 31, cg = (c >> 5) & 63, cb = c & 31;
  if (a > 256) a = 256;
  cr += (((r >> 3) - cr) * a + 128) >> 8; cg += (((g >> 2) - cg) * a + 128) >> 8; cb += (((b >> 3) - cb) * a + 128) >> 8;
  buf[i] = (cr << 11) | (cg << 5) | cb;
}
function stampSun(buf, y0, cx, cy, col, alpha, vis) {
  const x0 = cx - 15, ys = cy - 15;
  for (let j = 0; j < 31; j++) { const y = ys + j; if (y < y0 || y >= y0 + STRIP) continue;
    for (let i = 0; i < 31; i++) { const a = SUNA[j * 31 + i]; if (!a) continue; const v = vis ? vis(x0 + i, y) : 256; if (v) blend(buf, y0, x0 + i, y, col[0], col[1], col[2], (a * alpha * v) >> 16); } }
}
function stampMoon(buf, y0, cx, cy, col, alpha) {
  for (let j = 0; j < 19; j++) { const y = cy - 9 + j; if (y < y0 || y >= y0 + STRIP) continue;
    for (let i = 0; i < 19; i++) { const a = MOONA[j * 19 + i]; if (!a) continue; const l = MOONL[j * 19 + i];
      blend(buf, y0, cx - 9 + i, y, (col[0] * l) >> 8, (col[1] * l) >> 8, (col[2] * l) >> 8, (a * alpha) >> 8); } }
}
function stampStars(buf, y0, tms, vis, filter) {   // vis 0..256 global
  for (let i = 0; i < NSTAR; i++) {
    const y = STY[i]; if (y < y0 - 1 || y > y0 + STRIP) continue;
    const x = STX[i];
    const ph = (STP[i] + ((tms * (24 + (i & 31))) >> 10)) & 255;
    let a = (STM[i] * (176 + ((SIN[ph] * 80) >> 7))) >> 8;
    a = (a * vis) >> 8; a = (a * (256 - ((y * y) >> 8))) >> 8;   // horizon extinction
    if (filter) a = (a * filter(x, y)) >> 8;
    if (a < 8) continue;
    const tint = i % 5, r = tint === 0 ? 200 : 236, b = tint === 1 ? 205 : 255;
    blend(buf, y0, x, y, r, 232, b, a);
    if (STM[i] > 190) { const a2 = a >> 2; blend(buf, y0, x - 1, y, r, 232, b, a2); blend(buf, y0, x + 1, y, r, 232, b, a2); blend(buf, y0, x, y - 1, r, 232, b, a2); blend(buf, y0, x, y + 1, r, 232, b, a2); }
  }
}
function line(buf, y0, xa, ya, xb, yb, fn) { // Bresenham, fn(x,y) per pixel
  let dx = Math.abs(xb - xa), dy = -Math.abs(yb - ya), sx = xa < xb ? 1 : -1, sy = ya < yb ? 1 : -1, e = dx + dy;
  for (;;) { if (ya >= y0 && ya < y0 + STRIP) fn(xa, ya); if (xa === xb && ya === yb) break; const e2 = 2 * e; if (e2 >= dy) { e += dy; xa += sx; } if (e2 <= dx) { e += dx; ya += sy; } }
}

/* =====================================================================
   SKY (choice 1-B)
   ===================================================================== */
// sun elevation keyframes: el, zenith, horizon, horizon band, glow colour, glow strength, glow radius, cloud lit, cloud shadow, sun disc, star visibility
const KEYS = [
  [-18, '#02040b', '#070d1c', '#091021', '#0c1426', 0.00, 90, '#141a28', '#080b13', '#000000', 1.0],
  [-12, '#040a1b', '#0d1932', '#141f3c', '#232a4a', 0.16, 110, '#1b2336', '#0b101b', '#000000', 0.9],
  [-8, '#091530', '#21325a', '#3a3c66', '#55436c', 0.34, 125, '#2c3554', '#12182e', '#000000', 0.55],
  [-4, '#12275a', '#475f95', '#9c7484', '#cf8a6c', 0.55, 135, '#6a6488', '#262b4a', '#000000', 0.12],
  [-1, '#1e3e78', '#8a88a2', '#e2976e', '#ff9e5c', 0.80, 140, '#df8f6a', '#4a3c5c', '#ff8a3c', 0],
  [0.5, '#29508e', '#c29e92', '#f3ae72', '#ffae5c', 0.95, 140, '#ffb27a', '#5c4a64', '#ffb060', 0],
  [4, '#3164a4', '#d2bea8', '#f2c894', '#ffc67c', 0.85, 120, '#ffd09a', '#6d6878', '#ffd890', 0],
  [8, '#2e66ac', '#c4cdc8', '#e6d8bc', '#ffe0a8', 0.70, 105, '#ffe4c0', '#7a7e8e', '#fff0c8', 0],
  [15, '#2a64b2', '#b2cce4', '#c8dcec', '#fff2d8', 0.55, 90, '#fff4e6', '#8a94a6', '#fffaf0', 0],
  [30, '#245fb4', '#a6c6e6', '#bcd6ee', '#fff8ec', 0.45, 80, '#ffffff', '#95a1b3', '#ffffff', 0],
  [60, '#1c55ac', '#a0c2e6', '#b6d2ee', '#ffffff', 0.40, 70, '#ffffff', '#9ca8ba', '#ffffff', 0],
].map(k => k.map((v, i) => typeof v === 'string' ? hex(v) : v));
function skyKey(el) { const v = keyInterp(KEYS, el); return { z: v[0], h: v[1], hb: v[2], glow: v[3], gs: v[4], gr: v[5], lit: v[6], sh: v[7], sun: v[8], stars: v[9] }; }
const LIGHTK = [[-18, .07], [-12, .09], [-8, .14], [-4, .26], [-1, .42], [2, .6], [8, .8], [20, .95], [60, 1]];
function lightF(el) { return keyInterp(LIGHTK, el)[0]; }
function sunPos(el) { const y = Math.round(236 - el * 3.6); const x = y < 140 ? Math.round(211 + (y - 20) / 120 * 17) : 229; return [x, y]; }
function moonPos(el) { return [20, Math.round(clamp(30 + (el + 14) * 9, 30, 118))]; }
function skyRowsFrom(K, desat) {
  setSkyRows((t) => { let c = mix(K.z, K.h, Math.pow(t, 1.55)); c = mix(c, K.hb, Math.pow(t, 7) * 0.85); return desat ? sat(c, desat) : c; });
}
function overcastCol(base, el, K) {
  const lf = lightF(el), warm = 0.32 * smooth(-4, 0, el) * (1 - smooth(4, 12, el));
  let c = mix(base, [base[0] * K.lit[0] / 255, base[1] * K.lit[1] / 255, base[2] * K.lit[2] / 255], warm);
  c = mix(c, [base[0] * 1.0, base[1] * 0.85, base[2] * 0.7], warm * 0.6);
  c = scl(c, lf);
  const night = 1 - smooth(-10, 0, el), l = lum(c);
  return mix(c, [l * 0.78, l * 0.92, l * 1.35], night * 0.55);
}
const OVC = {
  cloudy: { L: '#ccd1d8', D: '#7b838e', hz: '#d3d7dc', cov2: .42, v1: 1.3, v2: 3.4 },
  snowy: { L: '#e2e6ea', D: '#a3abb5', hz: '#e6e9ec', cov2: .30, v1: .8, v2: 2 },
  hail: { L: '#a3aca8', D: '#454e4b', hz: '#b0b6b3', cov2: .55, v1: 2.2, v2: 6 },
  lightning: { L: '#4c4f62', D: '#0d0e13', hz: '#5a566c', cov2: .6, v1: 2.6, v2: 7 },
  exceptional: { L: '#94401f', D: '#140503', hz: '#7e2a10', cov2: .55, v1: 2, v2: -5 },
  rainy: { L: '#959da7', D: '#4c535e', hz: '#a6acb3' },
  pouring: { L: '#737a84', D: '#2c323a', hz: '#80868d' },
  'snowy-rainy': { L: '#aeb5be', D: '#666e78', hz: '#bbc1c7' },
  'lightning-rainy': { L: '#4e5264', D: '#0e0f14', hz: '#5c586c' },
};

// shared per-frame LUTs (RAM)
const LC = new Uint8Array(256), LS = new Uint8Array(256), RMAP = new Uint8Array(256);
const LV_A = levelSet(), LV_B = levelSet();

/* --- kernels: each renders rows y0..y1 of one strip --- */
// K_CLEAR: glow from distance-squared table. Inner: d+=dd, dd+=2, shift, min, GL, |x&3, PAL, store
function kClear(F) {
  return function (y0, y1, buf) {
    const L = F.L, sh = F.gsh + 8, sx = F.gx, sy = F.gy, gl = GL, pal = PAL, mj = MJ;
    for (let y = y0; y < y1; y++) {
      rowPal(y, L); rowMJ(y, F.jk);
      const o = (y - y0) * W, dy = y - sy; let d = sx * sx + dy * dy, dd = 1 - 2 * sx;
      for (let x = 0; x < W; x++) { let i = (d * mj[x & 3]) >> sh; if (i > 2047) i = 2047; buf[o + x] = pal[gl[i] | (x & 3)]; d += dd; dd += 2; }
    }
  };
}
// K_CLOUD: glow + one cloud texture through LC; cloud wins when LC != 0
function kCloud(F, tex, mask) {
  return function (y0, y1, buf) {
    const L = F.L, sh = F.gsh + 8, sx = F.gx, sy = F.gy, gl = GL, pal = PAL, lc = LC, P = F.P1, mj = MJ;
    for (let y = y0; y < y1; y++) {
      rowPal(y, L); planeRow(P, y); rowMJ(y, F.jk);
      const o = (y - y0) * W, dy = y - sy, row = PR_ROW, du = PR_DU; let d = sx * sx + dy * dy, dd = 1 - 2 * sx, u = PR_U;
      for (let x = 0; x < W; x++) {
        let i = (d * mj[x & 3]) >> sh; if (i > 2047) i = 2047;
        const k = lc[tex[row + ((u >> 8) & mask)]];
        buf[o + x] = pal[(k ? k : gl[i]) | (x & 3)];
        d += dd; dd += 2; u += du;
      }
    }
  };
}
// K_STRATUS: two layers (T1 coarse, T2 scud) combined through LS
function kStratus(F) {
  return function (y0, y1, buf) {
    const L = F.L, pal = PAL, ls = LS, P1 = F.P1, P2 = F.P2;
    for (let y = y0; y < y1; y++) {
      rowPal(y, L);
      planeRow(P1, y); const r1 = PR_ROW, du1 = PR_DU; let u1 = PR_U;
      planeRow(P2, y); const r2 = PR_ROW, du2 = PR_DU; let u2 = PR_U;
      const o = (y - y0) * W;
      for (let x = 0; x < W; x++) {
        const a = T1[r1 + ((u1 >> 8) & 255)], b = T2[r2 + ((u2 >> 8) & 127)];
        buf[o + x] = pal[ls[(a & 0xF0) | (b >> 4)] | (x & 3)];
        u1 += du1; u2 += du2;
      }
    }
  };
}
// K_RAIN: one cloud layer (LC) + rain streak tile (RMAP adds a level block)
function kRain(F) {
  return function (y0, y1, buf) {
    const L = F.L, pal = PAL, lc = LC, rm = RMAP, P1 = F.P1, oy = F.roy, ox = F.rox;
    for (let y = y0; y < y1; y++) {
      rowPal(y, L); planeRow(P1, y);
      const r1 = PR_ROW, du1 = PR_DU, rr = ((y - oy) & 63) << 7; let u1 = PR_U;
      const o = (y - y0) * W;
      for (let x = 0; x < W; x++) {
        const k = lc[T1[r1 + ((u1 >> 8) & 255)]] + rm[RAIN[rr + ((x + ox) & 127)]];
        buf[o + x] = pal[k | (x & 3)];
        u1 += du1;
      }
    }
  };
}
// K_FOG: two drifting T2 samples summed -> 16 fog levels; per-row fog base in ROWA
function kFog(F) {
  return function (y0, y1, buf) {
    const L = F.L, pal = PAL, P1 = F.P1, P2 = F.P2;
    for (let y = y0; y < y1; y++) {
      rowPal(y, L);
      planeRow(P1, y); const r1 = PR_ROW, du1 = PR_DU; let u1 = PR_U;
      planeRow(P2, y); const r2 = PR_ROW, du2 = PR_DU; let u2 = PR_U;
      const o = (y - y0) * W;
      for (let x = 0; x < W; x++) {
        const s = T2[r1 + ((u1 >> 8) & 127)] + T2[r2 + ((u2 >> 8) & 127)];
        buf[o + x] = pal[((s >> 5) << 2) | (x & 3)];
        u1 += du1; u2 += du2;
      }
    }
  };
}

/* --- sky setup per condition --- */
function cloudVis(F, tex, mask) {    // per sprite pixel: is the sun/star behind a cloud? (same mapping as the kernel)
  return function (x, y) {
    planeRow(F.P1, y);
    const u = PR_U + PR_DU * x, k = LC[tex[PR_ROW + ((u >> 8) & mask)]];
    return k === 0 ? 256 : k === F.edge0 ? 120 : k === F.edge0 + 4 ? 40 : 0;
  };
}
function flashState(tms, frameMs, seed) {   // deterministic lightning schedule
  const WIN = 2700, w = Math.floor(tms / WIN), h = ihash(w * 31 + seed);
  if ((h & 3) === 0) return null;
  const start = w * WIN + 300 + (h >>> 8) % 1700, dur = Math.max(420, frameMs * 1.6), age = tms - start;
  if (age < 0 || age > dur) return null;
  return { amt: age < dur * 0.45 ? 1 : 0.45, seed: h };
}
function makeBolt(seed) {
  const R = mulberry(seed), segs = [];
  function walk(x, y, n, dir, alpha, depth) {
    for (let i = 0; i < n && y < 236; i++) {
      const nx = Math.round(x + (R() - 0.5) * 16 + dir * 3), ny = Math.round(y + 7 + R() * 9);
      segs.push([x, y, nx, ny, alpha]);
      if (depth < 2 && R() < 0.22) walk(nx, ny, 3 + Math.floor(R() * 4), R() < 0.5 ? -2 : 2, alpha * 0.6, depth + 1);
      x = nx; y = ny;
    }
  }
  walk(70 + Math.floor(R() * 100), -2, 40, (R() - 0.5) * 0.8, 1, 0);
  return segs;
}
function stampBolt(buf, y0, segs, amt) {
  for (const [xa, ya, xb, yb, al] of segs) {
    const a = Math.round(256 * al * amt);
    line(buf, y0, xa, ya, xb, yb, (x, y) => { blend(buf, y0, x, y, 246, 242, 255, a); blend(buf, y0, x - 1, y, 190, 175, 255, a >> 1); blend(buf, y0, x + 1, y, 190, 175, 255, a >> 1); });
  }
}
function makeFlakes(n, seed) {
  const R = mulberry(seed), f = [];
  for (let i = 0; i < n; i++) { const r = R(), s = r < 0.55 ? 1 : r < 0.87 ? 2 : 3; f.push({ x: R() * 240, y: R() * 280, s, v: (10 + 13 * s) * (0.8 + 0.4 * R()), amp: 2 + R() * 5, w: 0.0006 + R() * 0.0012, ph: R() * 6.28 }); }
  return f;
}
const FLAKES = makeFlakes(110, 9), PELLETS = makeFlakes(70, 19);
function stampSnow(buf, y0, tms, n, light) {
  const c = light;
  for (let i = 0; i < n; i++) {
    const f = FLAKES[i], y = Math.round((f.y + f.v * tms / 1000) % 280) - 20, x = Math.round(((f.x + f.amp * Math.sin(tms * f.w + f.ph) - tms * 0.004 * f.s) % 240 + 240) % 240);
    if (y < y0 - 2 || y > y0 + STRIP + 1) continue;
    if (f.s === 1) blend(buf, y0, x, y, c[0], c[1], c[2], 150);
    else if (f.s === 2) { blend(buf, y0, x, y, c[0], c[1], c[2], 220); blend(buf, y0, x + 1, y, c[0], c[1], c[2], 150); blend(buf, y0, x, y + 1, c[0], c[1], c[2], 150); blend(buf, y0, x + 1, y + 1, c[0], c[1], c[2], 90); }
    else { blend(buf, y0, x, y, c[0], c[1], c[2], 245); for (const [dx, dy, a] of [[-1, 0, 160], [1, 0, 160], [0, -1, 160], [0, 1, 160], [-1, -1, 70], [1, -1, 70], [-1, 1, 70], [1, 1, 70]]) blend(buf, y0, x + dx, y + dy, c[0], c[1], c[2], a); }
  }
}
function stampHail(buf, y0, tms, c) {
  for (let i = 0; i < 70; i++) {
    const f = PELLETS[i], v = 380 + f.v * 6, y = Math.round((f.y + v * tms / 1000) % 280) - 20, x = Math.round(((f.x - y * 0.12) % 240 + 240) % 240);
    if (y < y0 - 4 || y > y0 + STRIP + 1) continue;
    blend(buf, y0, x, y, c[0], c[1], c[2], 250); blend(buf, y0, x, y - 1, c[0], c[1], c[2], 150); blend(buf, y0, x, y - 2, c[0], c[1], c[2], 70);
    if (f.s > 1) { blend(buf, y0, x + 1, y, c[0], c[1], c[2], 200); blend(buf, y0, x + 1, y - 1, c[0], c[1], c[2], 90); }
  }
}

const SKY_OPS = {   // hand-counted inner-loop ops (incl. store + loop step), lookups per pixel
  clear: { inner: 12, lk: 3, flash: ['SIN 256 x int8', 'star list 170 x 4 B', 'sun sprite 31x31 alpha', 'moon sprite 19x19 lum+alpha'], ram: 2048 },
  cloud: { inner: 18, lk: 5, flash: ['T1 cloud 256x128 (density4|light4)', 'SIN 256 x int8', 'star list 170 x 4 B', 'sun sprite 31x31 alpha'], ram: 2048 + 256 },
  cirrus: { inner: 18, lk: 5, flash: ['T2 fBm 128x128 8-bit', 'SIN 256 x int8', 'star list 170 x 4 B', 'sun sprite 31x31 alpha'], ram: 2048 + 256 },
  stratus: { inner: 16, lk: 4, flash: ['T1 cloud 256x128 (density4|light4)', 'T2 fBm 128x128 8-bit'], ram: 256 },
  rain: { inner: 14, lk: 5, flash: ['T1 cloud 256x128 (density4|light4)', 'RAIN streak tile 128x64'], ram: 512 },
  fog: { inner: 15, lk: 3, flash: ['T2 fBm 128x128 8-bit', 'sun sprite 31x31 alpha'], ram: 0 },
};

function setupSky(cond, el, tms, frameMs) {
  const K = skyKey(el), F = { L: LV_A, gsh: 6, jk: 12, sprites: [], kind: 'clear', extra: '' };
  const L = F.L; FR.fla = 0; FR.hc = K.h; HZ.fill(0); ROWA.fill(0);
  const [sx, sy] = sunPos(el), [mx, my] = moonPos(el);
  const sunUp = el > -0.8;
  const sunCol = mix(K.sun, [255, 255, 255], 0);
  const glowFn = (r) => K.gs * (0.6 * Math.exp(-(r * r) / (K.gr * K.gr)) + 0.4 * Math.exp(-r / (K.gr * 0.3)));
  const starVis = Math.round(256 * K.stars);
  F.gx = sx; F.gy = sy;
  const isNight = el < -9;
  const ovc = OVC[cond];

  if (cond === 'sunny' || cond === 'clear-night') {
    skyRowsFrom(K);
    L.n = 16;
    const moonGlow = cond === 'clear-night' && el < -9;
    const gcol = moonGlow ? [96, 116, 156] : K.glow;
    for (let k = 0; k < 16; k++) setLevel(L, k, gcol, k / 15, 0, 0);
    if (moonGlow) { F.gx = mx; F.gy = my; buildGL(5, 16, 0, (r) => 0.36 * Math.exp(-(r * r) / 900) + 0.22 * Math.exp(-r / 22), F.jk); F.gsh = 5; }
    else buildGL(6, 16, 0, glowFn, F.jk);
    F.kernel = kClear(F); F.kind = 'clear';
    if (starVis > 4) F.sprites.push((b, y0) => stampStars(b, y0, tms, starVis, moonGlow ? (x, y) => { const d = (x - mx) * (x - mx) + (y - my) * (y - my); return d < 400 ? 0 : d < 2500 ? 120 : 256; } : null));
    if (cond === 'clear-night') { const day = smooth(-6, 4, el); F.sprites.push((b, y0) => stampMoon(b, y0, mx, my, mix([255, 246, 225], [235, 240, 250], day), Math.round(256 * (1 - day * 0.55)))); }
    if (cond === 'sunny' && sunUp) F.sprites.push((b, y0) => stampSun(b, y0, sx, sy, sunCol, 256, null));
  } else if (cond === 'partlycloudy' || cond === 'windy') {
    skyRowsFrom(K);
    const NG = cond === 'windy' ? 8 : 7, edge0 = NG;
    L.n = cond === 'windy' ? 16 : 20;
    for (let k = 0; k < NG; k++) setLevel(L, k, K.glow, k / (NG - 1), 0, 0);
    buildGL(6, NG, 0, glowFn, F.jk);
    setRows(HZ, (t) => 256 * t * t);
    if (cond === 'partlycloudy') {
      const edgeC = mix(K.sh, K.lit, 0.72);
      setLevel(L, NG, edgeC, 0.36, .55, 0); setLevel(L, NG + 1, edgeC, 0.7, .55, 0);
      const ns = L.n - NG - 2;
      for (let k = 0; k < ns; k++) setLevel(L, NG + 2 + k, mix(K.sh, K.lit, Math.pow(k / (ns - 1), 0.9)), 1, .55, 0);
      const cover = 0.40, th = 16 * (1 - cover);
      for (let t = 0; t < 256; t++) {
        const D = t >> 4, Lt = t & 15, a = smooth(th - 0.8, th + 2.8, D + 0.5);
        if (a < 0.2) LC[t] = 0; else if (a < 0.5) LC[t] = edge0 << 2; else if (a < 0.8) LC[t] = (edge0 + 1) << 2;
        else { const dens = clamp((D - th) / (15 - th), 0, 1), s = clamp(Lt / 15 * 0.82 + 0.22 * (1 - dens) - 0.02, 0, 1); LC[t] = (NG + 2 + Math.round(s * (ns - 1))) << 2; }
      }
      F.P1 = plane(T1W, T1H, 0.55, 0.42, 480, (tms * 0.0024) % T1W, 0, 0);
      F.edge0 = edge0 << 2;
      F.kernel = kCloud(F, T1, 255); F.kind = 'cloud';
      const vis = cloudVis(F, T1, 255);
      if (starVis > 4) F.sprites.push((b, y0) => stampStars(b, y0, tms, starVis, vis));
      if (sunUp) F.sprites.push((b, y0) => stampSun(b, y0, sx, sy, sunCol, 256, vis));
    } else {
      const cc = mix(K.lit, [255, 255, 255], 0.35);
      for (let k = 0; k < 8; k++) setLevel(L, NG + k, cc, 0.07 + 0.6 * Math.pow(k / 7, 1.2), .5, 0);
      for (let t = 0; t < 256; t++) { const c = smooth(0.42, 1.0, t / 255); LC[t] = c < 0.05 ? 0 : (NG + Math.min(7, Math.floor(c * 8))) << 2; }
      F.P1 = plane(T2W, T2H, 0.3, 1.5, 520, (tms * 0.0105) % T2W, 0, 0.45);
      F.edge0 = -1;
      F.kernel = kCloud(F, T2, 127); F.kind = 'cirrus';
      const vis = cloudVis(F, T2, 127);
      if (starVis > 4) F.sprites.push((b, y0) => stampStars(b, y0, tms, starVis, vis));
      if (sunUp) F.sprites.push((b, y0) => stampSun(b, y0, sx, sy, sunCol, 256, null));
    }
  } else if (cond === 'fog') {
    const fogC = overcastCol(hex('#d6d9dc'), el, K);
    skyRowsFrom(K, 0.35);
    setSkyRows((t, y) => mix([SKYR[y], SKYG[y], SKYB[y]], fogC, 0.25));
    L.n = 16;
    for (let k = 0; k < 16; k++) setLevel(L, k, fogC, (k - 7.5) * 0.05, 0, 0);
    setRows(ROWA, (t) => 256 * (0.34 + 0.6 * Math.pow(t, 1.25)));
    F.P1 = plane(T2W, T2H, 0.45, 0.30, 520, (tms * 0.0016) % T2W, 0, 0);
    F.P2 = plane(T2W, T2H, 0.7, 0.45, 520, 40 - (tms * 0.0011) % T2W, 17, 0);
    F.kernel = kFog(F); F.kind = 'fog';
    if (sunUp) F.sprites.push((b, y0) => stampSun(b, y0, sx, sy, mix(sunCol, fogC, 0.25), 70, null));
  } else if (ovc && ovc.cov2 !== undefined) {   // two-layer overcast family
    const cl = overcastCol(hex(ovc.L), el, K), cd = overcastCol(hex(ovc.D), el, K), hzc = overcastCol(hex(ovc.hz), el, K);
    setSkyRows(() => cd); FR.hc = hzc;
    setRows(HZ, (t) => 256 * (cond === 'exceptional' ? 0.15 + 0.7 * Math.pow(t, 2.2) * (0.85 + 0.15 * Math.sin(tms * 0.0011)) : 0.55 * t * t));
    L.n = 16;
    for (let k = 0; k < 16; k++) setLevel(L, k, mix(cl, cd, Math.pow(k / 15, 0.95)), 1, cond === 'exceptional' ? 1 : .8, 0);
    const thL = 16 * (1 - ovc.cov2);
    for (let a = 0; a < 16; a++) for (let b = 0; b < 16; b++) {   // a: upper layer density, b: lower scud
      const up = 1 + (a / 15) * 6.5, s = smooth(thL - 4, thL + 6, b + 0.5);
      LS[(a << 4) | b] = clamp(Math.round(up + (10.5 + (b - thL) * 0.3 - up) * s * 0.85), 0, 15) << 2;
    }
    F.P1 = plane(T1W, T1H, 0.42, 0.36, 480, (tms * 0.001 * ovc.v1) % T1W, 0, 0);
    F.P2 = plane(T2W, T2H, 0.5, 0.42, 480, ((tms * 0.001 * ovc.v2) % T2W + T2W) % T2W, 31, 0);
    F.kernel = kStratus(F); F.kind = 'stratus';
    if (cond === 'snowy') { const c = overcastCol(hex('#f6f9fc'), el, K).map(v => Math.min(255, v * 1.12 + 10)); F.sprites.push((b, y0) => stampSnow(b, y0, tms, 110, c)); F.extra = '+ ~110 flakes stamped (~400 px)'; }
    if (cond === 'hail') { const c = overcastCol(hex('#eef4f7'), el, K).map(v => Math.min(255, v * 1.15 + 14)); F.sprites.push((b, y0) => stampHail(b, y0, tms, c)); F.extra = '+ 70 pellets stamped (~300 px)'; }
    if (cond === 'exceptional' && el > -2) F.sprites.push((b, y0) => stampSun(b, y0, sx, sy, [196, 70, 30], 150, null));
    if (cond === 'lightning') {
      const fs = flashState(tms, frameMs, 5);
      if (fs) { FR.fla = Math.round(95 * fs.amt); FR.fc = [212, 214, 240]; const segs = makeBolt(fs.seed); F.sprites.push((b, y0) => stampBolt(b, y0, segs, fs.amt)); }
      F.extra = '+ bolt on flash frames (~300 px)';
    }
  } else if (ovc) {   // rain family: one layer + streak tile
    const cl = overcastCol(hex(ovc.L), el, K), cd = overcastCol(hex(ovc.D), el, K), hzc = overcastCol(hex(ovc.hz), el, K);
    setSkyRows(() => cd); FR.hc = hzc; setRows(HZ, (t) => 256 * 0.5 * t * t);
    const heavy = cond === 'pouring' || cond === 'lightning-rainy';
    const streak = mix(cl, [235, 242, 250], 0.55).map(v => v * (0.45 + 0.55 * lightF(el)));
    L.n = 24;
    for (let k = 0; k < 8; k++) {
      const c = mix(cl, cd, k / 7);
      setLevel(L, k, c, 1, .8, 0);
      setLevel(L, 8 + k, mix(c, streak, heavy ? 0.24 : 0.18), 1, .5, 0);
      setLevel(L, 16 + k, mix(c, streak, heavy ? 0.5 : 0.36), 1, .4, 0);
    }
    for (let t = 0; t < 256; t++) { const D = t >> 4, Lt = t & 15; LC[t] = Math.round(clamp(D / 15 * 0.75 + (1 - Lt / 15) * 0.4 - 0.1, 0, 1) * 7) << 2; }
    const thr = { rainy: 130, pouring: 8, 'snowy-rainy': 196, 'lightning-rainy': 40 }[cond];
    for (let v = 0; v < 256; v++) RMAP[v] = v === 0 || (v & 0xFE) < thr ? 0 : ((v & 1) ? 8 : 16) << 2;
    const frame = Math.floor(tms / 125);   // rain tile phase steps with time, decorrelated per frame
    F.roy = (Math.floor(tms * 0.36) + (frame * 13)) & 63; F.rox = (Math.floor(tms * 0.09)) & 127;
    F.P1 = plane(T1W, T1H, 0.4, 0.34, 480, (tms * 0.0018) % T1W, 0, 0);
    F.kernel = kRain(F); F.kind = 'rain';
    if (cond === 'snowy-rainy') { const c = mix(cl, [255, 255, 255], 0.7); F.sprites.push((b, y0) => stampSnow(b, y0, tms, 40, c)); F.extra = '+ ~40 flakes stamped'; }
    if (cond === 'lightning-rainy') {
      const fs = flashState(tms, frameMs, 9);
      if (fs) { FR.fla = Math.round(95 * fs.amt); FR.fc = [212, 214, 240]; const segs = makeBolt(fs.seed); F.sprites.push((b, y0) => stampBolt(b, y0, segs, fs.amt)); }
      F.extra = '+ bolt on flash frames (~300 px)';
    }
  }
  return F;
}

/* =====================================================================
   FUN BACKGROUNDS (choice 2)
   ===================================================================== */
function fbm1(n, seed, octs) { const R = mulberry(seed), out = new Float32Array(n); for (const [per, amp] of octs) { const k = Math.max(1, Math.round(n / per)), g = Array.from({ length: k }, () => R() * 2 - 1); for (let i = 0; i < n; i++) { const f = i / per, j = Math.floor(f), t = f - j, s = t * t * (3 - 2 * t); out[i] += amp * (g[j % k] + (g[(j + 1) % k] - g[j % k]) * s); } } return out; }

/* 2-1 Aurora */
const AUR_RIDGE = flash('aurora ridge 240 B', 240, new Uint8Array(240));
const AUR_PROF = flash('aurora profile 256 B', 256, new Uint8Array(256));
(function () {
  const n = fbm1(240, 3, [[120, 1], [40, .45], [12, .2], [4, .08]]);
  for (let x = 0; x < 240; x++) AUR_RIDGE[x] = Math.round(216 + 11 * n[x] - 6 * Math.sin(x / 240 * Math.PI));
  for (let q = 0; q < 256; q++) {   // q = h + 8, h = height above the curtain's lower edge (clamped at 0)
    const h = q - 8; let inten;
    if (h < -6) inten = 0; else if (h < 0) inten = 0.45 * (h + 7) / 7; else inten = 0.4 * Math.exp(-h / 5) + 0.6 * Math.exp(-h / 52);
    AUR_PROF[q] = clamp(Math.round(inten * 15), 0, 15);
  }
})();
const COLW = new Uint32Array(240), LA2 = new Uint8Array(256), AURH = [];
function setupAurora(tms) {
  const F = { L: LV_A, sprites: [] }, L = F.L; FR.fla = 0; HZ.fill(0); ROWA.fill(0);
  setSkyRows((t) => mix(mix(hex('#01030a'), hex('#04101d'), Math.pow(t, 1.3)), hex('#0a2430'), Math.pow(t, 5) * 0.8));
  L.n = 18;
  setLevel(L, 0, [0, 0, 0], 0, 0, 1);
  setLevel(L, 17, hex('#020407'), 1, 0, 0);
  // hue by screen row (per-row palette): green low, teal, violet, magenta fringe at the top
  const hk = [[0, '#c0408e'], [0.12, '#8a52e0'], [0.26, '#3f8fd8'], [0.36, '#2ee6a0'], [0.5, '#46ff9e'], [1, '#46ff9e']].map(([a, c]) => [a, hex(c)]);
  for (let y = 0; y < 240; y++) AURH[y] = keyInterp(hk, y / 239)[0];
  for (let i = 0; i < 16; i++) for (let r = 0; r < 16; r++) {   // fine level (level*16 + fraction), dithered in the kernel
    const e = Math.pow((i / 15) * (r / 15), 0.75);
    LA2[i | (r << 4)] = Math.min(255, Math.round(e * 16 * 16));
  }
  const t = tms;
  for (let x = 0; x < 240; x++) {
    const top = 96 + 18 * Math.sin(x * 0.021 + t * 0.00032) + 10 * Math.sin(x * 0.053 - t * 0.00055 + 1.3) + 4 * Math.sin(x * 0.13 + t * 0.0011);
    const fine = T2[37 * T2W + ((Math.floor(x * 1.35 + t * 0.009)) & 127)] / 255, slow = T2[90 * T2W + ((Math.floor(x * 0.37 - t * 0.004)) & 127)] / 255;
    const env = 0.5 + 0.5 * Math.sin(x * 0.017 - t * 0.00025 + 0.6);
    const ray = clamp(Math.round(15 * (0.4 + 0.6 * fine) * clamp(0.45 + slow * 0.9, 0, 1) * (0.4 + 0.6 * env)), 1, 15);
    COLW[x] = (Math.round(top) & 255) | (ray << 8) | (AUR_RIDGE[x] << 16);
  }
  F.kernel = function (y0, y1, buf) {
    const pal = PAL, col = COLW, prof = AUR_PROF, la = LA2;
    for (let y = y0; y < y1; y++) {
      const hc = AURH[y];
      for (let k = 1; k <= 16; k++) { const a = k / 16, wt = Math.max(0, a - 0.7) * 1.4; setLevel(L, k, mix(hc, [215, 255, 235], wt), a * 0.92, 0, 1); }
      rowPal(y, L); rowDB(y, 1); const db = DB;
      const o = (y - y0) * W, yq = y - 8;
      for (let x = 0; x < W; x++) {
        const c = col[x];
        let q = (c & 255) - yq; if (q < 0) q = 0;
        let lv = ((la[prof[q] | ((c >> 4) & 0xF0)] + db[x & 3]) >> 4) << 2;
        if (y >= (c >>> 16)) lv = 68;
        buf[o + x] = pal[lv | (x & 3)];
      }
    }
  };
  F.sprites.push((b, y0) => stampStars(b, y0, tms, 230, (x, y) => { const c = COLW[x]; if (y >= (c >>> 16) - 1) return 0; let q = (c & 255) - (y - 8); if (q < 0) q = 0; const lv = LA2[AUR_PROF[q] | ((c >> 4) & 0xF0)]; return lv > 60 ? 30 : 256 - lv * 3; }));
  return F;
}
// note: PROF stores intensity 0..15; LA2 index = intensity | ray << 4; hue comes from the row palette

/* 2-2 Synthwave */
const SW_RIDGE = flash('synthwave ridge 240 B', 240, new Uint8Array(240));
const SW_VL = flash('synthwave line AA 4x64 B', 256, new Uint8Array(256));
(function () {
  const n = fbm1(240, 21, [[80, 1], [26, .5], [9, .22]]);
  for (let x = 0; x < 240; x++) { const side = Math.pow(Math.abs(x - 120) / 120, 1.6); SW_RIDGE[x] = Math.round(140 - (3 + side * (24 + 14 * n[x]))); }
  for (let c = 0; c < 4; c++) { const wpx = [0.05, 0.1, 0.2, 0.4][c]; for (let i = 0; i < 64; i++) { const f = i / 64, d = Math.min(f, 1 - f); const cov = clamp((0.025 + wpx / 2 - d) / wpx, 0, 1) * Math.min(1, 0.05 / wpx * 2.2); SW_VL[c * 64 + i] = Math.round(cov * 7) << 2; } }
})();
const GL2 = new Uint8Array(2048);
function setupSynth(tms) {
  const F = { L: LV_A, sprites: [] }, LA = LV_A, LB = LV_B; FR.fla = 0; HZ.fill(0); ROWA.fill(0);
  const HY = 140, CX = 120, CY = 102, R = 46;
  const sky = (t) => { const y = t * 239; const u = clamp(y / HY, 0, 1); return mix(mix(hex('#0c0624'), hex('#3a1150'), Math.pow(u, 1.4)), hex('#a1306e'), Math.pow(u, 5)); };
  setSkyRows((t, y) => y < HY ? sky(t) : mix(hex('#0b0418'), hex('#4c1448'), Math.pow(clamp(1 - (y - HY) / 60, 0, 1), 2.2)));
  // sky levels
  LA.n = 14; setLevel(LA, 0, [0, 0, 0], 0, 0, 1);
  for (let k = 1; k <= 9; k++) setLevel(LA, k, mix(hex('#ff3d9a'), hex('#ff9a5a'), k / 9), 0.08 + 0.55 * k / 9, 0, 1);
  setLevel(LA, 12, hex('#12072a'), 1, 0, 0); setLevel(LA, 13, hex('#ff5fd2'), 0.85, 0, 0);
  for (let i = 0; i < 2048; i++) {   // index d >> 4
    const r = Math.sqrt((i * 16 + 8) / (1 + 30 / 256)), n = 0;
    let lv;
    if (r < R - 0.5) lv = 10; else if (r < R + 0.6) lv = 11;
    else { const f = 0.8 * Math.exp(-(r - R) / 14) + 0.28 * Math.exp(-(r - R) / 55); lv = clamp(Math.floor(f * 9 + 0.5 + n * 0.95), 0, 9); }
    GL[i] = lv << 2; GL2[i] = (lv >= 10 ? 9 : lv) << 2;
  }
  // ground levels
  LB.n = 8; setLevel(LB, 0, [0, 0, 0], 0, 0, 1);
  for (let k = 1; k < 8; k++) setLevel(LB, k, hex('#ff4fd8'), 0.12 + 0.88 * k / 7, 0, 0);
  FR.hc = hex('#6a1c5a');
  const scroll = tms * 0.0045, zph = tms * 0.0011;
  F.kernel = function (y0, y1, buf) {
    const pal = PAL;
    for (let y = y0; y < y1; y++) {
      const o = (y - y0) * W;
      if (y < HY) {
        const top = (y - (CY - R)) / (2 * R);  // per row: disc colour + band gap
        setLevel(LA, 10, mix(mix(hex('#ffe27a'), hex('#ff9a52'), clamp(top * 1.6, 0, 1)), hex('#ff3d8a'), clamp(top * 1.6 - 0.6, 0, 1)), 1, 0, 0);
        setLevel(LA, 11, mix(LA.R[10] !== undefined ? [LA.R[10], LA.G[10], LA.B[10]] : [0, 0, 0], hex('#ff5aa0'), 0.5), 1, 0, 0);
        rowPal(y, LA);
        const yy = y - CY + 6, per = 11; let gap = false;
        if (yy > 0) { const w = clamp(0.6 + yy * 0.085, 0, 7); gap = (((yy + scroll) % per) + per) % per < w; }
        const gl = gap ? GL2 : GL, dy = y - CY, mj = MJ; let d = CX * CX + dy * dy, dd = 1 - 2 * CX;
        rowMJ(y, 4);
        for (let x = 0; x < W; x++) {
          let i = (d * mj[x & 3]) >> 12; if (i > 2047) i = 2047;
          const m = SW_RIDGE[x];
          const lv = y > m ? 48 : y === m ? 52 : gl[i];
          buf[o + x] = pal[lv | (x & 3)];
          d += dd; dd += 2;
        }
      } else {
        const dist = y - HY + 0.6, Z = 30 / dist, dZ = 30 / (dist * dist);
        const ph = Z + zph, f = ph - Math.floor(ph), dz = Math.min(f, 1 - f);
        const wline = 0.05, cov = dZ > 1 ? wline * 2 : clamp((wline / 2 + dZ / 2 - dz) / dZ, 0, 1) * Math.min(1, wline / dZ * 3 + 0.35);
        const hl = Math.round(clamp(cov, 0, 1) * 7) << 2;
        HZ[y] = Math.round(256 * Math.pow(clamp(1 - dist / 70, 0, 1), 2));
        for (let k = 1; k < 8; k++) LB.Hw[k] = 256;
        rowPal(y, LB);
        const du = Z / 22, cls = du > 0.4 ? 3 : du > 0.2 ? 2 : du > 0.1 ? 1 : 0, vl = cls * 64;
        let u = Math.round(((-120 * du) + 0.5 + 64) * 65536), duf = Math.round(du * 65536);
        // u in 16.16 line-spacing units; table index = top 6 fractional bits
        for (let x = 0; x < W; x++) {
          let lv = SW_VL[vl + ((u >> 10) & 63)]; if (lv < hl) lv = hl;
          buf[o + x] = pal[lv | (x & 3)];
          u += duf;
        }
      }
    }
  };
  F.sprites.push((b, y0) => stampStars(b, y0, tms, 150, (x, y) => (y < 70 ? 256 : 0)));
  return F;
}

/* 2-3 Starfield (nebula + parallax stars + ringed planet sprite) */
const PLW = 76, PLH = 50;
const PLANET = flash('planet sprite 76x50 4-bit + 16 colours', PLW * PLH / 2 + 32, new Uint8Array(PLW * PLH));
const PLPAL = [];
(function () {
  const cx = 38, cy = 25, R = 17, bg = [5, 6, 14], img = [], tilt = -0.2, ca = Math.cos(tilt), sa = Math.sin(tilt);
  const ld = [-0.75, -0.45, 0.48], ll = Math.hypot(...ld); ld[0] /= ll; ld[1] /= ll; ld[2] /= ll;
  const bands = fbm1(256, 8, [[40, 1], [12, .5], [5, .25]]);
  for (let y = 0; y < PLH; y++) for (let x = 0; x < PLW; x++) {
    let acc = [0, 0, 0], cov = 0;
    for (let sy = 0; sy < 3; sy++) for (let sx = 0; sx < 3; sx++) {   // 3x3 supersampling (build time)
      const px = x + (sx + 0.5) / 3 - cx, py = y + (sy + 0.5) / 3 - cy;
      const rx = px * ca + py * sa, ry = -px * sa + py * ca;           // ring plane coords
      const rr = Math.hypot(rx, ry / 0.27);
      const inRing = rr > 22 && rr < 35 && !(rr > 28.2 && rr < 29.4);
      const ringA = inRing ? 0.75 * (0.7 + 0.3 * Math.sin(rr * 2.1)) : 0;
      const ringC = mix(hex('#d9c7a0'), hex('#8f7a5c'), clamp((rr - 22) / 13, 0, 1));
      const front = ry > 0;
      const d2 = px * px + py * py;
      let c = null, a = 0;
      if (d2 < R * R) {
        const nz = Math.sqrt(R * R - d2) / R, nx = px / R, ny = py / R;
        const lam = Math.max(0, nx * ld[0] + ny * ld[1] + nz * ld[2]);
        const lat = (py * ca - px * sa) / R, b = bands[Math.floor((lat * 0.5 + 0.5) * 255) & 255];
        let base = mix(hex('#e3cfa4'), hex('#a86f45'), clamp(0.5 + b * 0.9, 0, 1));
        // ring shadow on the planet
        const sh = Math.abs(lat + 0.18) < 0.07 ? 0.45 : 1;
        c = scl(base, (0.08 + 0.95 * Math.pow(lam, 0.85)) * sh); a = 1;
      }
      if (ringA && (front || a === 0)) { const lit = front ? 1 : 0.8; c = c ? mix(c, scl(ringC, lit), ringA) : scl(ringC, lit); a = Math.max(a, ringA); }
      if (c) { acc = [acc[0] + c[0] * a, acc[1] + c[1] * a, acc[2] + c[2] * a]; cov += a; }
    }
    cov /= 9; const col = cov > 0 ? mix(bg, scl(acc, 1 / (cov * 9)), cov) : null;
    img.push(cov > 0.06 ? col : null);
  }
  // 15-colour k-means (build time)
  const pts = img.filter(Boolean); let cent = []; for (let i = 0; i < 15; i++) cent.push(pts[Math.floor(i / 15 * pts.length)].slice());
  for (let it = 0; it < 12; it++) {
    const sum = cent.map(() => [0, 0, 0, 0]);
    for (const p of pts) { let bi = 0, bd = 1e9; cent.forEach((c, i) => { const d = (c[0] - p[0]) ** 2 + (c[1] - p[1]) ** 2 + (c[2] - p[2]) ** 2; if (d < bd) { bd = d; bi = i; } }); const s = sum[bi]; s[0] += p[0]; s[1] += p[1]; s[2] += p[2]; s[3]++; }
    cent = cent.map((c, i) => sum[i][3] ? [sum[i][0] / sum[i][3], sum[i][1] / sum[i][3], sum[i][2] / sum[i][3]] : c);
  }
  PLPAL.push(null); cent.forEach(c => PLPAL.push(c.map(Math.round)));
  img.forEach((p, i) => { if (!p) { PLANET[i] = 0; return; } let bi = 0, bd = 1e9; cent.forEach((c, j) => { const d = (c[0] - p[0]) ** 2 + (c[1] - p[1]) ** 2 + (c[2] - p[2]) ** 2; if (d < bd) { bd = d; bi = j; } }); PLANET[i] = bi + 1; });
})();
const PL565 = new Uint16Array(16);
for (let i = 1; i < 16; i++) { const c = PLPAL[i]; PL565[i] = ((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3); }
function setupStarfield(tms) {
  const F = { L: LV_A, sprites: [] }, L = F.L; FR.fla = 0; ROWA.fill(0);
  setSkyRows((t) => mix(hex('#020309'), hex('#080a1c'), t));
  FR.hc = hex('#1d5a74'); setRows(HZ, (t) => 256 * t);
  L.n = 16;
  for (let k = 0; k < 16; k++) { const e = clamp((k - 5) / 10, 0, 1); setLevel(L, k, hex('#4a2a74'), e * e * 0.42, 0.9, 0); }
  const P = plane(T2W, T2H, 0.42, 0.42, 100000, (tms * 0.0009) % T2W, 9, 0);
  F.kernel = function (y0, y1, buf) {
    const pal = PAL;
    for (let y = y0; y < y1; y++) {
      rowPal(y, L);
      const o = (y - y0) * W, row = (((Math.floor(y * 0.42) + 9) & 127) << 7), du = 108; let u = Math.round(P.ox * 256);
      for (let x = 0; x < W; x++) { buf[o + x] = pal[((T2[row + ((u >> 8) & 127)] >> 4) << 2) | (x & 3)]; u += du; }
    }
  };
  F.sprites.push(function (buf, y0) {   // 3 parallax layers drifting left
    for (let i = 0; i < NSTAR; i++) {
      const layer = i % 3, sp = [1.3, 3.2, 7][layer], x = Math.round(((STX[i] - tms * sp / 1000) % 256 + 256) % 256);
      const y = STY[i]; if (x >= 240 || y < y0 - 1 || y > y0 + STRIP) continue;
      const ph = (STP[i] + ((tms * (20 + (i & 31))) >> 10)) & 255;
      let a = (STM[i] * (170 + ((SIN[ph] * 86) >> 7))) >> 8; a = (a * [150, 210, 256][layer]) >> 8;
      const r = i % 4 === 0 ? 200 : 240, bl = i % 7 === 1 ? 200 : 255;
      blend(buf, y0, x, y, r, 236, bl, a);
      if (layer === 2 && STM[i] > 150) { const a2 = a >> 2; blend(buf, y0, x - 1, y, r, 236, bl, a2); blend(buf, y0, x + 1, y, r, 236, bl, a2); blend(buf, y0, x, y - 1, r, 236, bl, a2); blend(buf, y0, x, y + 1, r, 236, bl, a2); }
    }
    const px = 166, py = 4;   // planet sprite (opaque palette indices)
    for (let j = 0; j < PLH; j++) { const y = py + j; if (y < y0 || y >= y0 + STRIP) continue; const o = (y - y0) * W;
      for (let i = 0; i < PLW; i++) { const v = PLANET[j * PLW + i], x = px + i; if (v && x < 240) buf[o + x] = PL565[v]; } }
  });
  return F;
}

/* 2-4 Candy (soft diagonal ribbons) */
const CANDY_STR = flash('candy stripe table 256 B', 256, new Uint8Array(256));
for (let p = 0; p < 256; p++) {
  const h = p >> 6, q = p & 63, n = (ihash(p * 5 + 2) & 255) / 256 - 0.5; let s;
  if (q < 40) s = clamp(Math.floor(3.99 * (1 - Math.sin(q / 40 * Math.PI)) + 0.5 + n * 0.8), 0, 3);   // ribbon shading 0..3
  else s = 4 + clamp(Math.floor((q - 40) / 24 * 4 + n * 0.9), 0, 3);   // blend toward next hue 4..7
  CANDY_STR[p] = (h * 8 + s);
}
const PALF = new Uint16Array(1024);
function buildFramePal(n, colFn) {   // per frame: n levels x 16 dither phases (y&3, x&3)
  for (let k = 0; k < n; k++) { const c = colFn(k); for (let yp = 0; yp < 4; yp++) for (let p = 0; p < 4; p++) {
    const t = OPT.dither ? BAYER4[(yp << 2) + p] : 8;
    const r5 = Math.min(31, (Math.round(c[0]) + (t >> 1)) >> 3), g6 = Math.min(63, (Math.round(c[1]) + (t >> 2)) >> 2), b5 = Math.min(31, (Math.round(c[2]) + (t >> 1)) >> 3);
    PALF[(yp * n + k) * 4 + p] = (r5 << 11) | (g6 << 5) | b5; } }
}
function setupCandy(tms) {
  const F = { sprites: [] };
  const hues = ['#c25b78', '#d58b5c', '#5b9a88', '#5c6fb2'].map(hex);
  buildFramePal(32, (k) => {
    const h = k >> 3, s = k & 7, c = hues[h], nx = hues[(h + 1) & 3];
    if (s < 4) return mix(scl(c, 1.08), scl(c, 0.8), s / 3);
    return mix(scl(c, 0.8), scl(nx, 0.8), (s - 3) / 5);
  });
  const off = Math.floor(tms * 0.007);
  F.kernel = function (y0, y1, buf) {
    for (let y = y0; y < y1; y++) {
      const o = (y - y0) * W, base = (y & 3) * 128, s0 = y + ((SIN[(y + (tms >> 6)) & 255] * 7) >> 7) + off;
      for (let x = 0; x < W; x++) buf[o + x] = PALF[base + ((CANDY_STR[(s0 + x) & 255] << 2) | (x & 3))];
    }
  };
  return F;
}

/* 2-5 Plasma */
function setupPlasma(tms) {
  const F = { sprites: [] };
  const keys = ['#141a46', '#1d5e86', '#3e9f98', '#e4c07a', '#d4655a', '#6a2c6e'].map(hex);
  buildFramePal(64, (k) => { const f = k / 64 * 6, i = Math.floor(f), t = f - i, s = t * t * (3 - 2 * t); return scl(mix(keys[i % 6], keys[(i + 1) % 6], s), 0.9); });
  const t1 = (tms >> 5) & 255, t2 = (tms >> 6) & 255, t3 = (tms * 3 >> 7) & 255, off = (tms >> 4);
  F.kernel = function (y0, y1, buf) {
    for (let y = y0; y < y1; y++) {
      const o = (y - y0) * W, base = (y & 3) * 256;
      const rowT = SIN[(y * 2 + t3) & 255] + SIN[((y >> 1) + (SIN[(y + t2) & 255] >> 2) + t1) & 255] + 512 + off;
      let a = t1, b = y * 2 + t2;
      for (let x = 0; x < W; x++) {
        const v = SIN[a & 255] + SIN[b & 255] + rowT;
        buf[o + x] = PALF[base + ((((v >> 3) & 63) << 2) | (x & 3))];
        a += 2; b += 3;
      }
    }
  };
  return F;
}

/* 2-6 Lava lamp (separable Gaussian metaballs) */
const LAVA_LV = flash('lava field->level 1 KB', 1024, new Uint8Array(1024));
for (let f = 0; f < 1024; f++) {
  const n = 0, iso = 150;
  let lv;
  if (f < iso - 8) lv = clamp(Math.floor(Math.pow(f / (iso - 8), 2.6) * 5 + 0.5), 0, 5);
  else if (f < iso) lv = 6; else if (f < iso + 8) lv = 7;
  else lv = 8 + clamp(Math.floor(Math.pow((f - iso - 8) / 260, 0.8) * 8), 0, 7);
  LAVA_LV[f] = lv << 2;
}
const BLOBS = [[70, 0.9, 30, 38, 0.2], [150, 2.1, 34, 46, 1.1], [112, 3.9, 24, 31, 2.3], [178, 5.0, 38, 54, 0.7], [52, 1.7, 26, 42, 3.1], [124, 4.4, 20, 27, 4.2]];
const GXB = new Uint8Array(6 * 240), ACC = new Uint32Array(240);
function setupLava(tms) {
  const F = { L: LV_A, sprites: [] }, L = F.L; FR.fla = 0; ROWA.fill(0);
  setSkyRows((t) => mix(hex('#1c0513'), hex('#4c0f22'), Math.pow(t, 1.3)));
  FR.hc = hex('#ffd890'); setRows(HZ, (t) => 256 * 0.35 * t);
  L.n = 16; setLevel(L, 0, [0, 0, 0], 0, 0, 1);
  for (let k = 1; k <= 5; k++) setLevel(L, k, hex('#ff4a1e'), 0.04 * k, 0, 1);
  const edge = hex('#c0301c');
  setLevel(L, 6, mix(hex('#5a1020'), edge, 0.5), 1, 0, 0); setLevel(L, 7, mix(hex('#8a1c1c'), hex('#e0461e'), 0.75), 1, 0, 0);
  const ramp = ['#e0461e', '#ec5a22', '#f67028', '#fc8a32', '#ffa03e', '#ffb54e', '#ffc864', '#ffd884'].map(hex);
  for (let k = 0; k < 8; k++) setLevel(L, 8 + k, ramp[k], 1, 0.45, 0);
  const cy = [], sg = [];
  BLOBS.forEach(([bx, ph, s, per, ph2], i) => {
    const cx = bx + 16 * Math.sin(tms / 1000 / per * 2.7 + ph2);
    cy[i] = 120 + 92 * Math.sin(tms / 1000 / per * 2 * Math.PI / 3 + ph); sg[i] = s;
    for (let x = 0; x < 240; x++) GXB[i * 240 + x] = Math.round(255 * Math.exp(-Math.pow((x - cx) / s, 2)));
  });
  F.kernel = function (y0, y1, buf) {
    const pal = PAL;
    for (let y = y0; y < y1; y++) {
      rowPal(y, L);
      for (let i = 0; i < 6; i++) {   // per row: gy (device: small exp table), skip blobs that do not reach this row
        const gy = Math.round(256 * Math.exp(-Math.pow((y - cy[i]) / (sg[i] * 1.3), 2))); if (gy < 3) continue;
        const g = GXB.subarray(i * 240, i * 240 + 240);
        for (let x = 0; x < W; x++) { const v = g[x]; if (v) ACC[x] += v * gy; }
      }
      const o = (y - y0) * W; rowDB(y, 1); const db = DB;
      for (let x = 0; x < W; x++) { let f = (ACC[x] >> 8) + db[x & 3]; ACC[x] = 0; if (f > 1023) f = 1023; buf[o + x] = pal[LAVA_LV[f] | (x & 3)]; }
    }
  };
  return F;
}

/* 2-7 Ocean dusk */
const OC_PW = flash('ocean glitter path 256 B', 256, new Uint8Array(256));
for (let i = 0; i < 256; i++) OC_PW[i] = clamp(Math.round(3.4 * Math.exp(-Math.pow((i - 128) / 64, 2) * 1.6)), 0, 3) << 4;
const LW = new Uint8Array(64);
function setupOcean(tms) {
  const F = { sprites: [] }, LA = LV_A, LB = LV_B; FR.fla = 0; ROWA.fill(0);
  const HY = 150, SX = 196, SY = 153;
  const skyc = [[0, '#18204e'], [0.42, '#4b437e'], [0.72, '#b8698a'], [0.9, '#ec9a7c'], [1, '#f8bc80']].map(([a, c]) => [a, hex(c)]);
  setSkyRows((t, y) => {
    if (y < HY) return keyInterp(skyc, y / HY)[0];
    const d = (y - HY) / 90; return mix(hex('#d99078'), mix(hex('#3a2c5a'), hex('#141433'), clamp(d * 1.2, 0, 1)), clamp(Math.pow(d, 0.55), 0, 1));
  });
  FR.hc = hex('#ffb38a');
  setRows(HZ, (t, y) => y < HY ? 256 * Math.pow(y / HY, 3) : 256 * Math.pow(clamp(1 - (y - HY) / 50, 0, 1), 2));
  // sky levels: 0..7 glow, 8..15 cloud bands
  LA.n = 16;
  for (let k = 0; k < 8; k++) setLevel(LA, k, hex('#ffcf8e'), k / 7, 0, 0);
  for (let k = 0; k < 8; k++) setLevel(LA, 8 + k, mix(hex('#6a4a7c'), hex('#8a5a86'), k / 7), 0.12 + 0.5 * k / 7, 1, 0);
  buildGL(3, 8, 0, (r) => r < 12.5 ? 1 : r < 13.5 ? 0.93 : 0.62 * Math.exp(-(r - 13) / 16) + 0.3 * Math.exp(-(r - 13) / 70), 0);
  for (let t = 0; t < 256; t++) { const c = smooth(0.62, 0.95, t / 255); LC[t] = c < 0.08 ? 0 : (8 + Math.min(7, Math.floor(c * 8))) << 2; }
  // sea levels
  LB.n = 16;
  for (let k = 0; k < 8; k++) setLevel(LB, k, mix(hex('#0e0c24'), hex('#584676'), Math.pow(k / 7, 1.3)), 1, 0.85, 0);
  for (let k = 0; k < 4; k++) setLevel(LB, 8 + k, mix(hex('#e7875e'), hex('#ffc78a'), k / 3), 0.55 + 0.15 * k, 0.2, 0);
  for (let k = 0; k < 4; k++) setLevel(LB, 12 + k, mix(hex('#ffd9a0'), hex('#fff4dc'), k / 3), 0.8 + 0.06 * k, 0, 0);
  for (let w = 0; w < 16; w++) for (let p = 0; p < 4; p++) {
    let lv = clamp(Math.round(Math.pow(w / 15, 1.2) * 7), 0, 7);
    if (p > 0 && w >= 15 - p) lv = (w === 15 && p === 3) ? 14 : 8 + Math.min(3, p + w - 13);
    LW[w | (p << 4)] = lv << 2;
  }
  const Pc = plane(T2W, T2H, 0.34, 0.5, 400, (tms * 0.0012) % T2W, 0, 0.15);
  const wox = (tms * 0.0016) % T2W, woy = -(tms * 0.0032);
  F.kernel = function (y0, y1, buf) {
    const pal = PAL;
    for (let y = y0; y < y1; y++) {
      const o = (y - y0) * W;
      if (y < HY) {
        rowPal(y, LA); planeRow(Pc, y);
        rowMJ(y, 3);
        const row = PR_ROW, du = PR_DU, dy = y - SY, mj = MJ; let u = PR_U, d = SX * SX + dy * dy, dd = 1 - 2 * SX;
        for (let x = 0; x < W; x++) {
          let i = (d * mj[x & 3]) >> 11; if (i > 2047) i = 2047;
          const k = LC[T2[row + ((u >> 8) & 127)]];
          const g = GL[i];
          buf[o + x] = pal[(g > 20 || !k ? g : k) | (x & 3)];
          d += dd; dd += 2; u += du;
        }
      } else {
        rowPal(y, LB);
        const dist = y - HY + 0.7, z = 28 / dist;           // per row float
        const du = Math.round(Math.min(1.5 * z, 9) * 256), v = Math.floor(z * 420 + woy), row = ((v & 127) << 7);
        let u = Math.round((wox - 120 * du / 256) * 256);
        const w = 4 + 0.75 * (y - HY), inv = Math.round(64 / w * 256); let pxs = (128 << 8) - SX * inv;
        for (let x = 0; x < W; x++) {
          const t = T2[row + ((u >> 8) & 127)];
          let pi = pxs >> 8; if (pi < 0) pi = 0; else if (pi > 255) pi = 255;
          const lv = LW[(t >> 4) | OC_PW[pi]];
          buf[o + x] = pal[lv | (x & 3)];
          u += du; pxs += inv;
        }
      }
    }
  };
  return F;
}

/* 2-8 Bokeh */
const BOK_P = flash('bokeh profiles 3x256 B', 768, new Uint8Array(768));
for (let c = 0; c < 3; c++) for (let i = 0; i < 256; i++) {
  const r = Math.sqrt(i / 255), n = 0;
  let v = r < 0.86 ? 0.78 : r < 0.95 ? 0.78 + 0.22 * (r - 0.86) / 0.09 : clamp(1 - (r - 0.95) / 0.05, 0, 1);
  v *= [0.5, 0.75, 1][c];
  BOK_P[c * 256 + i] = clamp(Math.floor(v * 4 + 0.5 + n * 0.9), 0, 4);
}
const CMB = new Uint8Array(256), ROWI = new Uint8Array(240);
for (let o = 0; o < 16; o++) for (let n = 0; n < 16; n++) {
  let r;
  if (o === 0) r = n; else if (n === 0) r = o;
  else { const ho = o > 12 ? 3 : (o - 1) >> 2, io = o > 12 ? o - 10 : ((o - 1) & 3) + 1, hn = (n - 1) >> 2, inn = ((n - 1) & 3) + 1;
    if (ho === hn && ho < 3) r = ho * 4 + Math.min(4, io + inn); else r = 13 + clamp(((io + inn) >> 1) - 1, 0, 2); }
  CMB[(o << 4) | n] = r;
}
const DISCS = Array.from({ length: 15 }, (_, i) => { const R = mulberry(300 + i); return { bx: R() * 240, by: R() * 300, r: 8 + Math.floor(Math.pow(R(), 0.8) * 26), hue: i % 3, cls: Math.floor(R() * 3), vy: 2.5 + R() * 4, ph: R() * 6.28, w: 0.00012 + R() * 0.0002 }; });
function setupBokeh(tms) {
  const F = { L: LV_A, sprites: [] }, L = F.L; FR.fla = 0; HZ.fill(0); ROWA.fill(0);
  setSkyRows((t) => keyInterp([[0, hex('#0a0e1d')], [0.55, hex('#1b1330')], [1, hex('#2b1427')]], t)[0]);
  L.n = 16; setLevel(L, 0, [0, 0, 0], 0, 0, 1);
  const hc = ['#ffc46b', '#ff7a8f', '#5cc8d6'].map(hex);
  for (let h = 0; h < 3; h++) for (let i = 1; i <= 4; i++) setLevel(L, h * 4 + i, hc[h], 0.1 + 0.1 * i, 0, 1);
  for (let i = 0; i < 3; i++) setLevel(L, 13 + i, hex('#ffe9cc'), 0.45 + 0.12 * i, 0, 1);
  const ds = DISCS.map(d => { const span = 240 + 2 * d.r; const y = ((d.by - tms * d.vy / 1000) % span + span) % span - d.r; return { x: Math.round(d.bx + 14 * Math.sin(tms * d.w + d.ph)), y: Math.round(y), r: d.r, base: d.hue * 4 + 1, p: d.cls * 256, inv: Math.round(65536 / (d.r * d.r)) }; });
  F.kernel = function (y0, y1, buf) {
    const pal = PAL;
    for (let y = y0; y < y1; y++) {
      rowPal(y, L);
      for (const d of ds) {
        const dy = y - d.y; if (dy <= -d.r || dy >= d.r) continue;
        const hw = Math.floor(Math.sqrt(d.r * d.r - dy * dy));   // per row per disc (device: isqrt or table)
        let xa = d.x - hw, xb = d.x + hw; if (xa < 0) xa = 0; if (xb > 239) xb = 239;
        let dd2 = (xa - d.x) * (xa - d.x) + dy * dy, inc = 2 * (xa - d.x) + 1;
        for (let x = xa; x <= xb; x++) {
          let q = (dd2 * d.inv) >> 8; if (q > 255) q = 255;
          const v = BOK_P[d.p + q];
          if (v) ROWI[x] = CMB[(ROWI[x] << 4) | (d.base + v - 1)];
          dd2 += inc; inc += 2;
        }
      }
      const o = (y - y0) * W;
      for (let x = 0; x < W; x++) { buf[o + x] = pal[(ROWI[x] << 2) | (x & 3)]; ROWI[x] = 0; }
    }
  };
  return F;
}

const FUN = [
  { id: '2-1', name: 'Aurora', setup: setupAurora, ops: { inner: 17, lk: 5, row: 18, flash: ['T2 fBm 128x128 8-bit', 'aurora ridge 240 B', 'aurora profile 256 B', 'SIN 256 x int8', 'star list 170 x 4 B'], ram: 960 + 256 + 720 }, note: 'curtains from a per-frame column table (edge height, ray brightness, ridge) + height profile; stars stamped' },
  { id: '2-2', name: 'Synthwave', setup: setupSynth, ops: { inner: 14, lk: 4, row: 14, flash: ['synthwave ridge 240 B', 'synthwave line AA 4x64 B', 'SIN 256 x int8', 'star list 170 x 4 B'], ram: 4096 }, note: 'sky: distance-squared sun table with band gaps per row; ground: per-row line coverage + vertical-line AA table' },
  { id: '2-3', name: 'Starfield', setup: setupStarfield, ops: { inner: 10, lk: 2, row: 16, flash: ['T2 fBm 128x128 8-bit', 'SIN 256 x int8', 'star list 170 x 4 B', 'planet sprite 76x50 4-bit + 16 colours'], ram: 0 }, note: 'nebula from T2; 170 stars in 3 parallax layers; planet is a 4-bit sprite' },
  { id: '2-4', name: 'Candy', setup: setupCandy, ops: { inner: 7, lk: 2, row: 0, frame: true, flash: ['candy stripe table 256 B', 'SIN 256 x int8'], ram: 1024 }, note: 'one stripe-table lookup per pixel; palette built once per frame (no row work)' },
  { id: '2-5', name: 'Plasma', setup: setupPlasma, ops: { inner: 13, lk: 3, row: 0, frame: true, flash: ['SIN 256 x int8'], ram: 2048 }, note: 'two sine lookups per pixel + one per row; 64-colour cycling palette built per frame' },
  { id: '2-6', name: 'Lava lamp', setup: setupLava, ops: { inner: 14, lk: 5, row: 16, flash: ['lava field->level 1 KB'], ram: 1440 + 960 }, note: 'separable Gaussian metaballs: per active blob 1 lookup + 1 multiply + add (about 2.5 blobs active on average)' },
  { id: '2-7', name: 'Ocean dusk', setup: setupOcean, ops: { inner: 16, lk: 5, row: 16, flash: ['T2 fBm 128x128 8-bit', 'ocean glitter path 256 B'], ram: 2048 + 256 + 64 }, note: 'sky: glow + T2 cloud bands; sea: perspective T2 waves + glitter-path table' },
  { id: '2-8', name: 'Bokeh', setup: setupBokeh, ops: { inner: 11, lk: 3, row: 16, flash: ['bokeh profiles 3x256 B'], ram: 240 + 256 }, note: '15 discs filled per row span into an index buffer (combine table for overlaps), then one palette pass' },
];

/* ---------- rendering ---------- */
const STRIPBUF = new Uint16Array(W * STRIP);
const RGBA565 = new Uint32Array(65536);
for (let c = 0; c < 65536; c++) { const r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31; RGBA565[c] = (0xFF000000 | (((b << 3) | (b >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((r << 3) | (r >> 2))) >>> 0; }
function renderSetup(F, out32) {
  for (let s = 0; s < 4; s++) {
    const y0 = s * STRIP, y1 = y0 + STRIP;
    F.kernel(y0, y1, STRIPBUF);
    for (const sp of F.sprites) sp(STRIPBUF, y0, y1);
    const base = y0 * W; for (let i = 0; i < W * STRIP; i++) out32[base + i] = RGBA565[STRIPBUF[i]];
  }
}
function renderSky(cond, el, tms, frameMs, out32) { const F = setupSky(cond, el, tms, frameMs); renderSetup(F, out32); return F; }
function renderFun(idx, tms, out32) { const F = FUN[idx].setup(tms); renderSetup(F, out32); return F; }

function kb(names) { let s = 0; for (const n of names) s += FLASH[n] || 0; return s / 1024; }
function rowAmort(n) { return n * 72 / 240; }
function skyOpsInfo(F) {
  const o = SKY_OPS[F.kind], row = rowAmort(F.L.n);
  return { inner: o.inner, row, total: Math.round(o.inner + row), lk: o.lk, flashKB: kb(o.flash), ramKB: (o.ram + F.L.n * 8) / 1024, extra: F.extra || '', NL: F.L.n };
}
function funOpsInfo(i) { const o = FUN[i].ops, row = o.frame ? 0.2 : rowAmort(o.row); return { inner: o.inner, row, total: Math.round(o.inner + row), lk: o.lk, flashKB: kb(o.flash), ramKB: o.ram / 1024 }; }

const ENGINE = { W, H, OPT, FLASH, FUN, renderSky, renderFun, skyOpsInfo, funOpsInfo, kb, SKY_OPS, rowAmort };
if (typeof module !== 'undefined') module.exports = ENGINE;
