'use strict';
/* ---------- page UI: views, overlay, scheduler ---------- */
const FONT_B64 = '/*FONT*/';
const ICONS = /*ICONS*/{};
const E = ENGINE;
const CONDS = ['sunny', 'clear-night', 'partlycloudy', 'cloudy', 'fog', 'rainy', 'pouring', 'snowy', 'snowy-rainy', 'hail', 'lightning', 'lightning-rainy', 'windy', 'exceptional'];
const COND_TEXT = { sunny: 'Sunny', 'clear-night': 'Clear', partlycloudy: 'Partly cloudy', cloudy: 'Cloudy', fog: 'Fog', rainy: 'Rain', pouring: 'Pouring', snowy: 'Snow', 'snowy-rainy': 'Sleet', hail: 'Hail', lightning: 'Lightning', 'lightning-rainy': 'Storms', windy: 'Windy', exceptional: 'Extreme' };
const COND_ICON = { sunny: ['weather-sunny', '#FFB300'], 'clear-night': ['weather-night', '#FFE082'], partlycloudy: ['weather-partly-cloudy', '#CFD8DC'], cloudy: ['weather-cloudy', '#CFD8DC'], fog: ['weather-fog', '#CFD8DC'], rainy: ['weather-rainy', '#4FC3F7'], pouring: ['weather-pouring', '#4FC3F7'], snowy: ['weather-snowy', '#E1F5FE'], 'snowy-rainy': ['weather-snowy-rainy', '#4FC3F7'], hail: ['weather-hail', '#E1F5FE'], lightning: ['weather-lightning', '#FFEB3B'], 'lightning-rainy': ['weather-lightning-rainy', '#FFEB3B'], windy: ['weather-windy', '#CFD8DC'], exceptional: ['alert-circle-outline', '#EF5350'] };
const KIND_NAME = { clear: 'clear: glow from distance-squared table', cloud: 'cumulus: glow + cloud texture', cirrus: 'cirrus: glow + stretched texture', stratus: 'overcast: two cloud layers', rain: 'rain: cloud layer + streak tile', fog: 'fog: two drifting haze layers' };

const S = { fps: 3, paused: false, overlay: true, shadow: true, tms: 0, fontOK: false };
const views = [];
const $ = (id) => document.getElementById(id);

function bandName(el) {
  if (el < -12) return 'night'; if (el < -4) return 'blue hour / dusk'; if (el < 1.5) return 'sunrise / sunset';
  if (el < 10) return 'golden hour'; if (el < 35) return 'morning / afternoon'; return 'midday';
}

/* ---------- overlay (drawn by the clock after the background, full brightness) ---------- */
const ovlCache = new Map();
const ASC = 0.927, DESC = 0.244;   // Roboto line metrics; ESPHome centres on ascent+descent
function text(ctx, s, x, y, size, weight, col, shadow) {
  ctx.font = `${weight} ${size}px Roboto, Arial, sans-serif`; ctx.textAlign = 'center'; ctx.textBaseline = 'alphabetic';
  const by = y + (ASC - DESC) / 2 * size;
  if (shadow) { ctx.fillStyle = '#000'; ctx.fillText(s, x + 1, by + 1); }
  ctx.fillStyle = col; ctx.fillText(s, x, by);
}
function icon(ctx, name, cx, cy, size, col, shadow) {
  const d = ICONS[name]; if (!d) return; const p = new Path2D(d), k = size / 24;
  const draw = (dx, c) => { ctx.save(); ctx.translate(cx - size / 2 + dx, cy - size / 2 + dx); ctx.scale(k, k); ctx.fillStyle = c; ctx.fill(p); ctx.restore(); };
  if (shadow) draw(1, '#000'); draw(0, col);
}
function overlayFor(mode, cond) {
  const key = mode + '|' + cond + '|' + S.shadow + '|' + S.fontOK;
  if (ovlCache.has(key)) return ovlCache.get(key);
  const c = document.createElement('canvas'); c.width = 240; c.height = 240; const g = c.getContext('2d'), sh = S.shadow;
  if (mode === 'B') {
    text(g, '14:35', 120, 65, 72, 500, '#FFFFFF', sh);
    text(g, 'Sat 12 Dec', 120, 120, 20, 400, '#CFD8DC', sh);
    const [ic, col] = COND_ICON[cond]; icon(g, ic, 40, 170, 40, col, sh);
    text(g, '24°', 120, 170, 36, 400, '#FFB300', sh);
    text(g, '58%', 195, 170, 36, 400, '#FFFFFF', sh);
    text(g, COND_TEXT[cond], 120, 215, 20, 400, '#CFD8DC', sh);
  } else {
    text(g, '14:35', 120, 95, 72, 500, '#FFFFFF', sh);
    text(g, 'Sat 12 Dec', 120, 145, 20, 400, '#CFD8DC', sh);
    text(g, 'No weather data', 120, 195, 20, 400, '#CFD8DC', sh);
  }
  ovlCache.set(key, c); return c;
}

/* ---------- views ---------- */
function addView(canvas, spec) {
  const ctx = canvas.getContext('2d'), img = ctx.createImageData(240, 240);
  const v = Object.assign({ canvas, ctx, img, out: new Uint32Array(img.data.buffer), visible: true, dirty: true }, spec);
  views.push(v); return v;
}
function fmtOps(i, extra) {
  return `per-pixel ops ≈ <b>${i.total}</b>, tables = <b>${i.flashKB.toFixed(1)} KB</b>` +
    `<span class="det">${i.inner} inner + ${i.row.toFixed(1)} row palette (amortised); ${i.lk} lookups/px; RAM ${i.ramKB.toFixed(1)} KB; Bayer 4×4 dither ${E.OPT.dither ? 'on' : 'off'}${extra ? '; ' + extra : ''}</span>`;
}
function renderView(v) {
  const frameMs = 1000 / S.fps;
  if (v.type === 'sky') {
    const F = E.renderSky(v.cond, v.el, S.tms, frameMs, v.out);
    if (v.opsEl) { const info = E.skyOpsInfo(F); const html = fmtOps(info, (KIND_NAME[F.kind] || '') + (info.extra ? ' ' + info.extra : '')); if (v.opsEl._h !== html) { v.opsEl.innerHTML = html; v.opsEl._h = html; } }
  } else {
    E.renderFun(v.idx, S.tms, v.out);
  }
  v.ctx.putImageData(v.img, 0, 0);
  if (S.overlay) v.ctx.drawImage(overlayFor(v.type === 'sky' ? 'B' : 'N', v.cond || ''), 0, 0);
  v.dirty = false;
}

/* ---------- build the page ---------- */
const condSel = $('cond');
CONDS.forEach(c => { const o = document.createElement('option'); o.value = c; o.textContent = c; condSel.appendChild(o); });
condSel.value = 'partlycloudy';
const mainView = addView($('mainCanvas'), { type: 'sky', cond: 'partlycloudy', el: 55, opsEl: $('mainOps') });
function updMain() {
  mainView.cond = condSel.value; mainView.el = +$('el').value; mainView.dirty = true;
  $('elv').textContent = (mainView.el > 0 ? '+' : '') + mainView.el.toFixed(1) + '°'; $('elband').textContent = '(' + bandName(mainView.el) + ')';
  $('mainCap').innerHTML = `<span class="tag">1-B</span><b>${mainView.cond}</b> &ldquo;${COND_TEXT[mainView.cond]}&rdquo;, 2&times; (each device pixel is 2&times;2 here)`;
}
condSel.addEventListener('change', updMain); $('el').addEventListener('input', updMain);
$('now').addEventListener('click', () => {
  const d = new Date(), lat = (+$('lat').value || 0) * Math.PI / 180;
  const doy = Math.floor((d - new Date(d.getFullYear(), 0, 0)) / 86400000);
  const decl = 23.44 * Math.PI / 180 * Math.sin(2 * Math.PI * (284 + doy) / 365);
  const lon = -d.getTimezoneOffset() / 60 * 15, utcH = d.getUTCHours() + d.getUTCMinutes() / 60;
  const solar = utcH + lon / 15, H = (solar - 12) * 15 * Math.PI / 180;
  const el = Math.asin(Math.sin(lat) * Math.sin(decl) + Math.cos(lat) * Math.cos(decl) * Math.cos(H)) * 180 / Math.PI;
  $('el').value = Math.max(-18, Math.min(60, Math.round(el * 2) / 2)); updMain();
});
updMain();

function fig(parent, cls, capHTML, withOps) {
  const f = document.createElement('figure'), c = document.createElement('canvas'); c.width = 240; c.height = 240; c.className = cls;
  let ops = null;
  if (withOps === 'top') { ops = document.createElement('div'); ops.className = 'ops'; f.appendChild(ops); }
  f.appendChild(c);
  const cap = document.createElement('figcaption'); cap.innerHTML = capHTML; f.appendChild(cap);
  if (withOps === 'cap') { ops = document.createElement('div'); ops.className = 'ops'; cap.appendChild(ops); }
  parent.appendChild(f); return { c, ops };
}
CONDS.forEach((c, i) => {
  const el = c === 'clear-night' ? -14 : 55;
  const { c: cv, ops } = fig($('condGrid'), 'c1', `<span class="tag">1-B</span><b>${c}</b> &ldquo;${COND_TEXT[c]}&rdquo;`, 'cap');
  addView(cv, { type: 'sky', cond: c, el, opsEl: ops });
});
[[-15, 'night'], [-5, 'blue hour'], [0, 'sunrise / sunset'], [6, 'golden hour'], [20, 'morning'], [55, 'midday']].forEach(([el, n]) => {
  const { c: cv } = fig($('timeGrid'), 'c1', `<span class="tag">1-B</span>partly cloudy, <b>${n}</b> (${el > 0 ? '+' : ''}${el}&deg;)`);
  addView(cv, { type: 'sky', cond: 'partlycloudy', el });
});
E.FUN.forEach((f, i) => {
  const { c: cv, ops } = fig($('funGrid'), 'c2', `<span class="tag">${f.id}</span><b>${f.name}</b>. <span class="muted">${f.note}.</span>`, 'top');
  ops.innerHTML = fmtOps(E.funOpsInfo(i), '');
  addView(cv, { type: 'fun', idx: i, opsEl: ops, funOps: true });
});

/* ---------- footer: rules + cost table ---------- */
let flashAll = 0; for (const k in E.FLASH) flashAll += E.FLASH[k];
$('rules').innerHTML = `ESP32-C2: 120 MHz single-core RISC-V, no FPU worth using per pixel, about 45 KB free RAM and no full frame buffer. The screen (240&times;240) is rendered in 4 horizontal strips of 60 rows (strip buffer 28.8 KB), and each pixel's RGB565 colour is computed in C++. Per pixel: integer add/sub/shift/and/or/compare, occasionally one integer multiply, and table lookups; no float, sqrt, trig or pow. Float is used only per frame (palettes, glow and lookup tables, sprite positions) or per row (perspective plane mapping, which can also be done in fixed point). Every pixel reads a per-row palette of up to 24 levels &times; 4 x-phases that already contains the ordered <b>Bayer 4&times;4 dither</b> for that row, so gradients do not band at RGB565. Level steps (glow, lava, aurora) are dithered in the same 4&times;4 pattern. Stars, sun, moon, flakes, hail and the lightning bolt are stamped into the strip after the background (about 20 ops per stamped pixel, a few hundred pixels). Text and icons are drawn afterwards at full brightness; the optional shadow draws them a second time in black at +1,+1. Flash tables for all options together: <b>${(flashAll / 1024).toFixed(1)} KB</b> of the 96 KB budget. Target 2&ndash;4 fps. At about 1.5 cycles per op, 20 ops &times; 57,600 pixels is roughly 15 ms of CPU per frame before SPI transfer and flash-cache misses; that is an estimate, not a measurement.`;
(function () {
  const rows = [];
  const kinds = {};
  CONDS.forEach(c => { const F = E.renderSky(c, 55, 0, 333, new Uint32Array(57600)); (kinds[F.kind] = kinds[F.kind] || { conds: [], info: E.skyOpsInfo(F), extras: [] }).conds.push(c); const x = E.skyOpsInfo(F).extra; if (x) kinds[F.kind].extras.push(c + ': ' + x); });
  for (const k in kinds) { const v = kinds[k], i = v.info; rows.push([`1-B ${KIND_NAME[k]}`, v.conds.join(', '), i.inner, i.row.toFixed(1), i.total, i.lk, i.flashKB.toFixed(1), i.ramKB.toFixed(1), v.extras.join('; ')]); }
  E.FUN.forEach((f, idx) => { const i = E.funOpsInfo(idx); rows.push([`${f.id} ${f.name}`, 'no weather data', i.inner, i.row.toFixed(1), i.total, i.lk, i.flashKB.toFixed(1), i.ramKB.toFixed(1), f.note]); });
  $('opsTable').innerHTML = '<table><tr><th>Option / kernel</th><th>Used for</th><th>inner ops/px</th><th>row palette ops/px</th><th>total ops/px</th><th>lookups/px</th><th>flash tables KB</th><th>RAM tables KB</th><th>Notes</th></tr>' +
    rows.map(r => '<tr>' + r.map((c, j) => `<td${j >= 2 && j <= 7 ? ' class="n"' : ''}>${c}</td>`).join('') + '</tr>').join('') + '</table>' +
    '<p class="muted">Inner ops are hand-counted from the loops (including the store and loop step). Row palette = levels &times; 4 phases &times; about 18 ops, divided by 240 pixels. Flash tables are shared between options; the RAM column is per-frame lookup tables only, not the strip buffer.</p>';
})();

/* ---------- controls ---------- */
$('fps').addEventListener('change', (e) => { S.fps = +e.target.value; });
$('pause').addEventListener('click', (e) => { S.paused = !S.paused; e.target.textContent = S.paused ? 'Play' : 'Pause'; e.target.classList.toggle('on', S.paused); });
$('ovl').addEventListener('change', (e) => { S.overlay = e.target.checked; views.forEach(v => v.dirty = true); });
$('shadow').addEventListener('change', (e) => { S.shadow = e.target.checked; views.forEach(v => v.dirty = true); });
$('dither').addEventListener('change', (e) => { E.OPT.dither = e.target.checked; views.forEach(v => { v.dirty = true; if (v.funOps) v.opsEl.innerHTML = fmtOps(E.funOpsInfo(v.idx), ''); }); });

/* ---------- off-screen pause ---------- */
if ('IntersectionObserver' in window) {
  const io = new IntersectionObserver((ents) => ents.forEach(en => { const v = views.find(x => x.canvas === en.target); if (v) { v.visible = en.isIntersecting; if (v.visible) v.dirty = true; } }), { rootMargin: '80px' });
  views.forEach(v => io.observe(v.canvas));
}

/* ---------- scheduler: all canvases share one clock and render at the selected fps ---------- */
let last = 0;
function tick(now) {
  const step = 1000 / S.fps;
  if (!S.paused && now - last >= step - 4) {
    last = now; S.tms += step;
    for (const v of views) if (v.visible) renderView(v);
  } else {
    for (const v of views) if (v.visible && v.dirty) renderView(v);
  }
  requestAnimationFrame(tick);
}

/* ---------- font, then start ---------- */
(async function start() {
  try {
    const bin = atob(FONT_B64), bytes = new Uint8Array(bin.length); for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
    const ff = new FontFace('Roboto', bytes.buffer, { weight: '100 900' });
    await ff.load(); document.fonts.add(ff); S.fontOK = true; $('status').textContent = 'Roboto embedded and loaded';
  } catch (err) { $('status').textContent = 'Roboto failed to load; overlay uses a fallback font'; }
  views.forEach(v => v.dirty = true);
  requestAnimationFrame(tick);
})();
