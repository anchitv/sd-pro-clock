/* 2-1 Aurora */
const AUR_RIDGE = flash('aurora ridge 240 B', 240, new Uint8Array(240));
const AUR_PROF = flash('aurora profile 256 B', 256, new Uint8Array(256));
(function () {
  const n = fbm1(240, 3, [[120, 1], [40, .45], [12, .2], [4, .08]]);
  for (let x = 0; x < 240; x++) AUR_RIDGE[x] = Math.round(216 + 11 * n[x] - 6 * Math.sin(x / 240 * Math.PI));
  for (let q = 0; q < 256; q++) {   // q = h + 8, h = height above the curtain's lower edge (clamped at 0)
    const h = q - 8; let inten;
    if (h < -6) inten = 0; else if (h < 0) inten = 0.45 * (h + 7) / 7; else inten = 0.45 * Math.exp(-h / 6) + 0.55 * Math.exp(-h / 34);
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
    const e = (i / 15) * (r / 15);
    LA2[i | (r << 4)] = Math.min(255, Math.round(e * 16 * 16));
  }
  const t = tms;
  for (let x = 0; x < 240; x++) {
    const top = 96 + 18 * Math.sin(x * 0.021 + t * 0.00032) + 10 * Math.sin(x * 0.053 - t * 0.00055 + 1.3) + 4 * Math.sin(x * 0.13 + t * 0.0011);
    const fine = T2[37 * T2W + ((Math.floor(x * 1.35 + t * 0.009)) & 127)] / 255, slow = T2[90 * T2W + ((Math.floor(x * 0.37 - t * 0.004)) & 127)] / 255;
    const env = 0.5 + 0.5 * Math.sin(x * 0.017 - t * 0.00025 + 0.6);
    const ray = clamp(Math.round(15 * (0.45 + 0.55 * fine) * clamp(0.25 + slow * 1.1, 0, 1) * (0.25 + 0.75 * env)), 1, 15);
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
