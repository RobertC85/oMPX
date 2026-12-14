// scope.js: composite oscilloscope and FFT, shared by the main page (Scope tab) and /kiosk.
// Needs these elements: scopeCanvas, fftCanvas (each inside a .canvas-wrap), scopeTime (select), scopeStatus, fftStatus,
// fftInfo. Call ompxScope.start() when they are visible and ompxScope.stop() when they are not (no socket while hidden).
// Data: ws(s)://<host>/api/scope, proxied by ompxd to etc/ompx-scope-bridge.py. See the contract below.
(function () {
"use strict";
const $ = id => document.getElementById(id);
let running = false;

/*
 * Scope WebSocket contract (served by etc/ompx-scope-bridge.py through ompxd's /api/scope proxy):
 *   ws(s)://<same-host>/api/scope
 *   {"sample_rate":192000, "scale":32768, "samples":[...]}   one recent single-channel window;
 *       each sample / scale is the normalised value (scale is optional, default 1)
 *   {"error":"text"}                                          why there is no data

 * {"env":{"window":5,"step_ms":5,"scale":32768,"min":[..],"max":[..]}}   peak envelope of the last `window` seconds, sent after
 *       the page asks with {"window":5} (the long timebases, ompxd tap only)
 * The page draws only when a frame arrives (or the window or timebase changes), not on every animation frame.
 */
const STALE_MS = 3000;
const scopeCanvas = $("scopeCanvas");
const fftCanvas = $("fftCanvas");
const scopeCtx = scopeCanvas.getContext("2d");
const fftCtx = fftCanvas.getContext("2d");
let scopeSamples = null;
let scopeRate = 192000;
let scopeSocket = null;
let scopeReconnectTimer = null;
let scopeOpen = false;
let scopeLastFrame = 0;
let scopeError = "";
let scopePeak = 1;          // peak of the last frame, 0..1
const SILENT = 3e-4;        // below this (about -70 dBFS) the input is silent
let scopeInfo = "";         // what the bridge says it is capturing ("" = it did not say: an old bridge)
let scopeEnv = null;        // {window, stepMs, min[], max[]}: peak envelope for the long timebases (50 ms .. 15 s)
let scopeEnvOk = true;      // the server can send envelopes (the engine's tap can; the old bridge cannot)
let frozen = false, hold = false;
let holdDb = null;          // FFT peak hold
let holdDecay = 0.75;       // dB per second the held peaks fall (0 = hold until cleared); set by the user, remembered by the browser
let holdT = 0;              // when the held peaks were last updated (ms)
let scopeCursorX = null, fftCursorX = null;   // mouse position over the canvases, CSS px (null = none)
let lastDb = null, lastN = 0;                 // the spectrum drawn last, for the cursor readout
let fftAvg = null;          // smoothed power per FFT bin
const fftWindows = {};      // Hann window and its sum, per FFT size

function setVizStatus(id, text, cls = "") {
  const el = $(id);
  el.textContent = text;
  el.className = "viz-status" + (cls ? " " + cls : "");
}
function setBothStatus(text, cls = "") {
  setVizStatus("scopeStatus", text, cls);
  setVizStatus("fftStatus", text, cls);
}

let drawQueued = false;
function requestDraw() {
  if (drawQueued) return;
  drawQueued = true;
  requestAnimationFrame(() => {
    drawQueued = false;
    drawScope();
    drawFFT();
  });
}

function resizeCanvas(canvas, ctx) {
  const rect = canvas.getBoundingClientRect();
  const dpr = Math.max(1, window.devicePixelRatio || 1);
  const w = Math.max(1, Math.floor(rect.width * dpr));
  const h = Math.max(1, Math.floor(rect.height * dpr));
  if (canvas.width !== w || canvas.height !== h) {
    canvas.width = w;
    canvas.height = h;
  }
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  return { w:rect.width, h:rect.height };
}

function clearCanvas(ctx, w, h) {
  ctx.clearRect(0, 0, w, h);
  ctx.lineWidth = 1;
  ctx.font = "11px system-ui";
}

function gridLine(ctx, x1, y1, x2, y2, color = "#263143") {
  ctx.strokeStyle = color;
  ctx.beginPath();
  ctx.moveTo(x1, y1);
  ctx.lineTo(x2, y2);
  ctx.stroke();
}

/* First rising zero crossing that still leaves `count` samples after it: a steady picture. */
function findTrigger(s, count) {
  const last = s.length - count;
  for (let i = 1; i <= last; i++) {
    if (s[i - 1] < 0 && s[i] >= 0) return i;
  }
  return Math.max(0, last);
}

const LONG_S = 0.05;        // timebases from here are drawn from the envelope
function fmtTime(s) { return s >= 1 ? (Number.isInteger(s) ? s.toFixed(0) : s.toFixed(1)) + " s" : Math.round(s * 1000) + " ms"; }

/* A vertical cursor line with a text label, kept inside the canvas. */
function drawHover(ctx, x, w, h, text) {
  ctx.strokeStyle = "#d29922"; ctx.lineWidth = 1;
  ctx.beginPath(); ctx.moveTo(x + .5, 0); ctx.lineTo(x + .5, h); ctx.stroke();
  ctx.font = "12px system-ui";
  const tw = ctx.measureText(text).width + 12, tx = x + 10 + tw > w ? x - tw - 4 : x + 6;
  ctx.fillStyle = "rgba(13,17,23,.88)"; ctx.fillRect(tx, 4, tw, 20);
  ctx.fillStyle = "#e6edf3"; ctx.fillText(text, tx + 6, 18);
}

function drawScopeEnv(w, h, seconds, yOf) {
  scopeCtx.fillStyle = "#8b95a7";
  for (let i = 0; i <= 4; i++) {
    const label = i === 4 ? "now" : "-" + fmtTime(seconds * (4 - i) / 4), x = w * i / 4;
    scopeCtx.fillText(label, i === 0 ? x + 5 : i === 4 ? x - 28 : x - 12, h - 5);
  }
  const env = scopeEnv;
  if (!env || Math.abs(env.window - seconds) > 1e-6) { scopeCtx.fillText("Waiting for the " + fmtTime(seconds) + " peak envelope…", 40, 24); return null; }
  const cols = env.min.length, cw = Math.max(1, w / cols);
  scopeCtx.fillStyle = "#4c8dff";
  for (let c = 0; c < cols; c++) {
    const y1 = yOf(env.max[c]), y2 = yOf(env.min[c]);
    scopeCtx.fillRect(c * w / cols, y1, cw, Math.max(1, y2 - y1));
  }
  scopeCtx.fillStyle = "#8b95a7";
  scopeCtx.fillText(fmtTime(seconds) + " · peak envelope", Math.max(5, w - 150), 14);
  if (scopeCursorX === null) return null;
  const c = Math.max(0, Math.min(cols - 1, Math.floor(scopeCursorX / w * cols)));
  return (-(seconds * (1 - (c + .5) / cols))).toFixed(seconds >= 1 ? 2 : 3) + " s   max " + env.max[c].toFixed(3) + "   min " + env.min[c].toFixed(3);
}

function drawScope() {
  const {w, h} = resizeCanvas(scopeCanvas, scopeCtx);
  clearCanvas(scopeCtx, w, h);
  for (let i = 0; i <= 8; i++) gridLine(scopeCtx, 0, h * i / 8, w, h * i / 8);
  for (let i = 0; i <= 4; i++) gridLine(scopeCtx, w * i / 4, 0, w * i / 4, h);

  scopeCtx.fillStyle = "#8b95a7";
  scopeCtx.fillText("+1", 5, 12);
  scopeCtx.fillText("0", 5, h / 2 - 3);
  scopeCtx.fillText("-1", 5, h - 4);

  const seconds = Number($("scopeTime").value);
  if (seconds >= LONG_S) {
    const mid0 = h / 2, scale0 = h * .42;
    const hov = drawScopeEnv(w, h, seconds, v => mid0 - Math.max(-1, Math.min(1, v)) * scale0);
    if (hov) drawHover(scopeCtx, scopeCursorX, w, h, hov);
    return;
  }
  if (!scopeSamples || !scopeSamples.length || !scopeRate) return;
  if (scopePeak < SILENT) {
    scopeCtx.fillStyle = "#d29922";
    scopeCtx.fillText("Input is silent: nothing on this channel (check the wiring, or pick another channel)", 40, 24);
  }

  const count = Math.max(2, Math.min(scopeSamples.length, Math.floor(seconds * scopeRate)));
  const start = findTrigger(scopeSamples, count);
  const mid = h / 2;
  const scale = h * .42;
  const yOf = v => mid - Math.max(-1, Math.min(1, v)) * scale;

  scopeCtx.strokeStyle = "#4c8dff";
  scopeCtx.lineWidth = 1.5;
  scopeCtx.beginPath();
  if (count <= w * 2) {
    for (let i = 0; i < count; i++) {
      const x = (i / (count - 1)) * w;
      if (i === 0) scopeCtx.moveTo(x, yOf(scopeSamples[start]));
      else scopeCtx.lineTo(x, yOf(scopeSamples[start + i]));
    }
  } else {
    // more samples than pixels: draw each pixel column as its min..max
    const cols = Math.max(1, Math.floor(w));
    for (let c = 0; c < cols; c++) {
      const a = start + Math.floor(c * count / cols);
      const b = start + Math.max(Math.floor((c + 1) * count / cols), Math.floor(c * count / cols) + 1);
      let lo = Infinity, hi = -Infinity;
      for (let k = a; k < b; k++) {
        const v = scopeSamples[k];
        if (v < lo) lo = v;
        if (v > hi) hi = v;
      }
      scopeCtx.moveTo(c + .5, yOf(hi));
      scopeCtx.lineTo(c + .5, yOf(lo));
    }
  }
  scopeCtx.stroke();

  scopeCtx.fillStyle = "#8b95a7";
  const ms = seconds * 1000;
  scopeCtx.fillText(ms + " ms", Math.max(5, w - 48), h - 5);
  if (scopeCursorX !== null) {
    const i = Math.max(0, Math.min(count - 1, Math.round(scopeCursorX / w * (count - 1))));
    drawHover(scopeCtx, scopeCursorX, w, h, (i / scopeRate * 1000).toFixed(3) + " ms   " + (scopeSamples[start + i] >= 0 ? "+" : "") + scopeSamples[start + i].toFixed(3));
  }
}

/* Radix-2 FFT of real samples (length a power of two), Hann-windowed. */
function fftReal(samples) {
  const n = samples.length;
  let win = fftWindows[n];
  if (!win) {
    const t = new Float64Array(n);
    let sum = 0;
    for (let i = 0; i < n; i++) {
      t[i] = .5 * (1 - Math.cos(2 * Math.PI * i / (n - 1)));
      sum += t[i];
    }
    win = fftWindows[n] = { t, sum };
  }

  const re = new Float64Array(n);
  const im = new Float64Array(n);
  for (let i = 0; i < n; i++) re[i] = samples[i] * win.t[i];

  for (let i = 1, j = 0; i < n; i++) {
    let bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) {
      [re[i], re[j]] = [re[j], re[i]];
      [im[i], im[j]] = [im[j], im[i]];
    }
  }

  for (let size = 2; size <= n; size <<= 1) {
    const half = size >> 1;
    const angle = -2 * Math.PI / size;
    const stepRe = Math.cos(angle);
    const stepIm = Math.sin(angle);
    for (let base = 0; base < n; base += size) {
      let wr = 1, wi = 0;
      for (let j = 0; j < half; j++) {
        const even = base + j;
        const odd = even + half;
        const tr = wr * re[odd] - wi * im[odd];
        const ti = wr * im[odd] + wi * re[odd];
        re[odd] = re[even] - tr;
        im[odd] = im[even] - ti;
        re[even] += tr;
        im[even] += ti;
        const nextWr = wr * stepRe - wi * stepIm;
        wi = wr * stepIm + wi * stepRe;
        wr = nextWr;
      }
    }
  }
  return {re, im, gain: 2 / win.sum};   // gain: bin magnitude * gain = sine amplitude (full scale = 1)
}

const kHz = f => (f / 1000).toFixed(f % 1000 ? 1 : 0);

function drawFFT() {
  const {w, h} = resizeCanvas(fftCanvas, fftCtx);
  clearCanvas(fftCtx, w, h);

  const floorDb = -100, topDb = 0;
  const yOfDb = d => h - (Math.max(floorDb, Math.min(topDb, d)) - floorDb) / (topDb - floorDb) * h;

  for (let d = floorDb; d <= topDb; d += 20) gridLine(fftCtx, 0, yOfDb(d), w, yOfDb(d));
  fftCtx.fillStyle = "#8b95a7";
  for (let d = floorDb + 20; d < topDb; d += 20) fftCtx.fillText(d + " dB", 5, yOfDb(d) - 3);
  fftCtx.fillText("0 dBFS", 5, 12);

  if (!scopeSamples || scopeSamples.length < 256 || !scopeRate) {
    fftCtx.fillText("Waiting for analysis samples", 60, 24);
    return;
  }

  const nyquist = scopeRate / 2;

  // frequency grid: a round step giving at most about 8 divisions, plus the MPX landmarks
  const steps = [100, 200, 500, 1000, 2000, 5000, 10000, 20000, 25000, 50000];
  const step = steps.find(s => nyquist / s <= 8) || steps[steps.length - 1];
  for (let f = 0; f <= nyquist; f += step) {
    const x = f / nyquist * w;
    gridLine(fftCtx, x, 0, x, h);
    if (f > 0 && x < w - 40) fftCtx.fillText(kHz(f) + "k", x + 3, h - 5);
  }
  fftCtx.fillText("0 Hz", 5, h - 5);
  for (const [f, name] of [[19000, "pilot"], [57000, "RDS"]]) {
    if (f >= nyquist) continue;
    const x = f / nyquist * w;
    gridLine(fftCtx, x, 0, x, h, "#6b4a1f");
    fftCtx.fillStyle = "#b98a3e";
    fftCtx.fillText(name, x + 3, 24);
  }

  let n = 1;
  const maxN = Math.min(4096, scopeSamples.length);
  while ((n << 1) <= maxN) n <<= 1;

  const {re, im, gain} = fftReal(scopeSamples.subarray(scopeSamples.length - n));
  const bins = n >> 1;
  if (!fftAvg || fftAvg.length !== bins) fftAvg = new Float64Array(bins);

  const alpha = .4;               // power averaging: steadier trace
  const db = new Float64Array(bins);
  let peak = -200, peakBin = 0;
  for (let i = 0; i < bins; i++) {
    const m = Math.hypot(re[i], im[i]) * gain;
    fftAvg[i] += alpha * (m * m - fftAvg[i]);
    db[i] = 10 * Math.log10(Math.max(fftAvg[i], 1e-12));
    if (i >= 2 && db[i] > peak) { peak = db[i]; peakBin = i; }
  }

  lastDb = db; lastN = n;
  if (hold) {
    const now = performance.now(), fall = frozen ? 0 : holdDecay * Math.min(0.5, (now - holdT) / 1000);   // time-based, so it does not depend on the frame rate
    holdT = now;
    if (!holdDb || holdDb.length !== bins) holdDb = Float64Array.from(db);
    else for (let i = 0; i < bins; i++) holdDb[i] = Math.max(frozen ? holdDb[i] : db[i], holdDb[i] - fall);
    fftCtx.strokeStyle = "#d29922"; fftCtx.lineWidth = 1;
    fftCtx.beginPath();
    for (let i = 1; i < bins; i++) { const x = i / bins * w, y = yOfDb(holdDb[i]); if (i === 1) fftCtx.moveTo(x, y); else fftCtx.lineTo(x, y); }
    fftCtx.stroke();
  } else holdDb = null;
  fftCtx.strokeStyle = "#2ea043";
  fftCtx.lineWidth = 1.5;
  fftCtx.beginPath();
  for (let i = 1; i < bins; i++) {
    const x = i / bins * w;     // bin i is i * rate / n Hz; the axis ends at Nyquist (bin n/2)
    const y = yOfDb(db[i]);
    if (i === 1) fftCtx.moveTo(x, y);
    else fftCtx.lineTo(x, y);
  }
  fftCtx.stroke();

  fftCtx.fillStyle = "#8b95a7";
  const maxLabel = nyquist >= 1000 ? kHz(nyquist) + " kHz" : nyquist.toFixed(0) + " Hz";
  fftCtx.fillText(maxLabel, Math.max(5, w - 55), h - 18);

  if (fftCursorX !== null) {
    const bin = Math.max(1, Math.min(bins - 1, Math.round(fftCursorX / w * bins)));
    drawHover(fftCtx, fftCursorX, w, h, kHz(Math.round(bin * scopeRate / n)) + " kHz   " + db[bin].toFixed(1) + " dBFS" + (holdDb ? "   hold " + holdDb[bin].toFixed(1) : ""));
  }
  $("fftInfo").textContent =
    "Peak " + peak.toFixed(1) + " dBFS at " + kHz(Math.round(peakBin * scopeRate / n)) + " kHz · " +
    scopeRate.toLocaleString() + " samples/s · " + (scopeRate / n).toFixed(1) + " Hz/bin";
}

window.addEventListener("resize", requestDraw);
if (window.ResizeObserver) {
  const ro = new ResizeObserver(requestDraw);
  ro.observe(scopeCanvas.parentElement);
  ro.observe(fftCanvas.parentElement);
}
function sendWindow() {
  const sec = Number($("scopeTime").value);
  scopeEnv = null;
  if (scopeSocket && scopeSocket.readyState === 1) scopeSocket.send(JSON.stringify({ window: sec >= LONG_S ? sec : 0 }));
}
$("scopeTime").addEventListener("change", () => {
  try { localStorage.setItem("ompx_scope_time", $("scopeTime").value); } catch (x) {}
  sendWindow(); requestDraw();
});
try {                                    // the timebase is remembered by this browser
  const t = localStorage.getItem("ompx_scope_time");
  if (t && [...$("scopeTime").options].some(o => o.value === t)) $("scopeTime").value = t;
} catch (x) {}

function setFrozen(on) {
  frozen = on;
  if ($("scopeFreeze")) { $("scopeFreeze").textContent = on ? "Resume" : "Freeze"; $("scopeFreeze").classList.toggle("on", on); }
  if (on) setBothStatus("Frozen: the display is held", "");
  requestDraw();
}
function setHold(on) {
  hold = on; holdDb = null;
  if ($("fftHold")) { $("fftHold").classList.toggle("on", on); }
  requestDraw();
}
if ($("scopeFreeze")) $("scopeFreeze").addEventListener("click", () => setFrozen(!frozen));
if ($("fftHold")) $("fftHold").addEventListener("click", () => setHold(!hold));
if ($("fftDecay")) {
  try { const v = parseFloat(localStorage.getItem("ompx_fft_decay")); if (v >= 0) holdDecay = v; } catch (x) {}
  $("fftDecay").value = holdDecay;
  $("fftDecay").addEventListener("input", () => {
    const v = parseFloat($("fftDecay").value);
    if (!(v >= 0)) return;                                   // an empty or half-typed field changes nothing
    holdDecay = Math.min(v, 200);
    try { localStorage.setItem("ompx_fft_decay", String(holdDecay)); } catch (x) {}
  });
}
if ($("fftReset")) $("fftReset").addEventListener("click", () => { holdDb = null; requestDraw(); });
const track = (canvas, set) => {
  canvas.addEventListener("mousemove", e => { set(e.clientX - canvas.getBoundingClientRect().left); requestDraw(); });
  canvas.addEventListener("mouseleave", () => { set(null); requestDraw(); });
};
track(scopeCanvas, x => { scopeCursorX = x; });
track(fftCanvas, x => { fftCursorX = x; });
if ($("scopeChannel")) $("scopeChannel").addEventListener("change", () => {
  if (scopeSocket && scopeSocket.readyState === 1) scopeSocket.send(JSON.stringify({ channel: $("scopeChannel").value }));
});
requestDraw();

/* No frame for a while although the socket is open: the bridge is up but the capture is not delivering. */
setInterval(() => {
  if (!scopeOpen || Date.now() - scopeLastFrame < STALE_MS) return;
  scopeSamples = null;
  setBothStatus(scopeError ? "No signal: " + scopeError
    : scopeInfo ? "Connected, no data from the capture device (" + scopeInfo + ")"
    : "Connected, but the bridge sent nothing: an old bridge is probably running (run install.sh, restart ompxd)", "error");
  requestDraw();
}, 1000);

function connectScope() {
  if (scopeReconnectTimer) clearTimeout(scopeReconnectTimer);
  if (!running) return;

  const protocol = location.protocol === "https:" ? "wss:" : "ws:";
  const url = protocol + "//" + location.host + "/api/scope";
  setBothStatus("Connecting…");

  let sock;
  try {
    sock = scopeSocket = new WebSocket(url);
  } catch (e) {
    setBothStatus("WebSocket unavailable", "error");
    scopeReconnectTimer = setTimeout(connectScope, 3000);
    return;
  }

  scopeSocket.onopen = () => {
    scopeOpen = true;
    scopeInfo = "";
    scopeLastFrame = Date.now();    // gives the bridge STALE_MS to deliver the first frame
    setBothStatus("Connected, waiting for data", "connected");
  };

  scopeSocket.onmessage = event => {
    try {
      const frame = JSON.parse(event.data);

      if (typeof frame.info === "string") {
        scopeInfo = frame.info;
        const sel = $("scopeChannel");
        if (sel && frame.channel) sel.value = frame.channel;
        if (sel && frame.tap) sel.closest("label").style.display = "none";
        scopeEnvOk = frame.env === true;
        for (const o of $("scopeTime").options) if (Number(o.value) >= LONG_S) o.hidden = o.disabled = !scopeEnvOk;      // the old bridge has no envelope
        if (!scopeEnvOk && Number($("scopeTime").value) >= LONG_S) $("scopeTime").value = "0.005";
        sendWindow();    // the engine's own tap: only the composite, no channel to pick
        return;
      }
      if (typeof frame.error === "string") {
        scopeError = frame.error;
        scopeSamples = null;
        setBothStatus("No signal: " + frame.error, "error");
        requestDraw();
        return;
      }
      if (frame.env) {                                // the peak envelope for a long timebase
        if (frozen) return;
        const e = frame.env, sc = Number(e.scale) > 0 ? Number(e.scale) : 1;
        if (!Array.isArray(e.min) || !Array.isArray(e.max) || e.min.length !== e.max.length || e.min.length < 2) return;
        scopeEnv = { window: Number(e.window), stepMs: Number(e.step_ms), min: Float32Array.from(e.min, v => v / sc), max: Float32Array.from(e.max, v => v / sc) };
        requestDraw();
        return;
      }
      if (!Array.isArray(frame.samples) || frame.samples.length < 2) return;
      if (frozen) { scopeLastFrame = Date.now(); return; }

      const rate = Number(frame.sample_rate);
      if (!Number.isFinite(rate) || rate <= 0) return;
      const div = Number(frame.scale) > 0 ? Number(frame.scale) : 1;

      scopeSamples = Float32Array.from(frame.samples, value => {
        const v = Number(value) / div;
        return Number.isFinite(v) ? Math.max(-1, Math.min(1, v)) : 0;
      });
      scopeRate = rate;
      scopeError = "";
      scopeLastFrame = Date.now();
      let peak = 0;
      for (let i = 0; i < scopeSamples.length; i++) { const a = Math.abs(scopeSamples[i]); if (a > peak) peak = a; }
      scopePeak = peak;
      if (peak < SILENT) setBothStatus("Live, but the input is silent (check the wiring or the channel)", "error");
      else setBothStatus("Live · peak " + (20 * Math.log10(peak)).toFixed(1) + " dBFS", "connected");
      requestDraw();
    } catch (e) {
      setBothStatus("Invalid scope data", "error");
    }
  };

  scopeSocket.onerror = () => setBothStatus("Scope feed error", "error");

  scopeSocket.onclose = () => {
    if (scopeSocket !== sock) return;     // an old socket closing after stop() or a reconnect
    scopeOpen = false;
    scopeSamples = null;
    setBothStatus("Disconnected, reconnecting", "error");
    requestDraw();
    scopeReconnectTimer = setTimeout(connectScope, 3000);
  };
}

window.ompxScope = {
  start() { if (running) return; running = true; connectScope(); requestDraw(); },
  stop() {
    running = false; scopeOpen = false; scopeSamples = null;
    if (scopeReconnectTimer) clearTimeout(scopeReconnectTimer);
    if (scopeSocket) { const s = scopeSocket; scopeSocket = null; s.close(); }
  },
  redraw: requestDraw,
  freeze() { setFrozen(!frozen); },
  hold() { setHold(!hold); },
  frozen() { return frozen; }
};
})();
