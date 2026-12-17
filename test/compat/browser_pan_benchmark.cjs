#!/usr/bin/env node
// Benchmark & UI crispness harness for Besprited browser editor:
//   node test/compat/browser_pan_benchmark.cjs <web-bin-dir> <artifact-out-dir> [label]
//
// Exercises an isolated 16-layer 1280x720 .aseprite document (never touching any active user session):
//   1. Panning at 1x (100%) with realistic coalesced high-rate pointermove batches
//   2. Panning at 4x (400%) and 8x (800%) with Pixel Grid enabled
//   3. Panning at 4x while concurrent MCP paint + capture operations run over MessageChannel
//   4. Backing-resolution, CSS image-rendering, and screenshot crispness audit across DPR 1, 1.25, 1.5, 2.0
//   PAN_LARGE_PATCH=1 scatters 9,295 edits across a 256 by 128 pixel area per paint.
//   PAN_FRONT=1 paints the topmost layer to exercise unobscured changes.
//   PAN_WAKE=1 checks mouse, touch and pen wakeups in standalone mode. Use PAN_5K=1.
//   PAN_BOUNDARY=1 extends the sustained 5K run to 256 samples across the screen buffer boundary.
//   PAN_BURST=1 checks queued scroll uploads after timing. Use standalone PAN_5K=1 PAN_VERIFY=1.
//   BESPRITED_MCP_DIR points at the matching built MCP package for standalone V4 paint delivery.

const assert = require("node:assert/strict");
const { execFileSync } = require("node:child_process");
const fs = require("node:fs");
const http = require("node:http");
const os = require("node:os");
const path = require("node:path");

const extraModules = path.resolve(__dirname, "../../../besprited-mcp/node_modules");
if (fs.existsSync(extraModules) && !module.paths.includes(extraModules)) {
  module.paths.push(extraModules);
}

const { chromium } = require("playwright-core");
const { PNG } = require("pngjs");

const webDir = path.resolve(
  process.argv[2] || "/home/administrator/.cache/besprited/v1.26.12-spellsource.4"
);
const outDir = path.resolve(
  process.argv[3] || path.resolve(__dirname, "../../../bench-artifacts/before")
);
const label = process.argv[4] || path.basename(outDir);
const paintLayer = process.env.PAN_FRONT === "1" ? 15 : 0;
const largePatch = process.env.PAN_LARGE_PATCH === "1";
const display = process.env.BENCH_DISPLAY === "1";
const boundary = process.env.PAN_BOUNDARY === "1";
const extended = boundary || process.env.PAN_EXTENDED === "1";
if (extended) {
  assert.ok(process.env.PAN_5K === "1" && process.env.PAN_120HZ === "1" && process.env.PAN_SUSTAINED === "1",
    "Extended pans require PAN_5K=1 PAN_120HZ=1 PAN_SUSTAINED=1");
}
const perfOnly = process.argv.includes("--perf-only");
const aseprite = process.env.ASEPRITE || "/home/administrator/.local/bin/aseprite";
const chromeExecutable = process.env.CHROMIUM || "/usr/bin/google-chrome";

function generateLayered1280x720Fixture(tmpDir) {
  const asePath = path.join(tmpDir, "riviera_bench_1280x720_16layers.aseprite");
  const luaPath = path.join(tmpDir, "gen_1280x720.lua");

  // 16 layers at 1280x720 with transparent regions (exposing checkered bg),
  // semi-transparent lighting/shadow layers, fine 1px pixel-art patterns, and high-frequency detail
  // so every pan step changes the center pixel signature deterministically.
  const lua = `
local W, H = 1280, 720
local spr = Sprite(W, H, ColorMode.RGB)
local pal = Palette(64)
for i = 0, 63 do
  pal:setColor(i, Color{
    r = (i * 41 + 19) % 256,
    g = (i * 73 + 53) % 256,
    b = (i * 109 + 97) % 256,
    a = 255
  })
end
spr:setPalette(pal)

local baseLayer = spr.layers[1]
baseLayer.name = "01_sky_backdrop"

local layerSpecs = {
  { name = "01_sky_backdrop",     opacity = 255, step = 3,  bandY0 = 0,   bandY1 = 520 },
  { name = "02_distant_hills",    opacity = 255, step = 5,  bandY0 = 120, bandY1 = 620 },
  { name = "03_sea_reflection",   opacity = 220, step = 4,  bandY0 = 240, bandY1 = 720 },
  { name = "04_promenade_tiles",  opacity = 255, step = 2,  bandY0 = 320, bandY1 = 720 },
  { name = "05_building_facades", opacity = 255, step = 6,  bandY0 = 60,  bandY1 = 600 },
  { name = "06_window_frames",    opacity = 255, step = 7,  bandY0 = 80,  bandY1 = 580 },
  { name = "07_awnings_stripes",  opacity = 255, step = 3,  bandY0 = 180, bandY1 = 540 },
  { name = "08_AmbientOcclusion", opacity = 128, step = 4,  bandY0 = 60,  bandY1 = 700 },
  { name = "09_cafe_tables",      opacity = 255, step = 8,  bandY0 = 360, bandY1 = 700 },
  { name = "10_umbrellas",        opacity = 255, step = 9,  bandY0 = 260, bandY1 = 640 },
  { name = "11_foliage_palms",    opacity = 255, step = 5,  bandY0 = 20,  bandY1 = 520 },
  { name = "12_characters_idle",  opacity = 255, step = 11, bandY0 = 300, bandY1 = 680 },
  { name = "13_props_dishes",     opacity = 255, step = 7,  bandY0 = 340, bandY1 = 680 },
  { name = "14_warm_sunlight",    opacity = 96,  step = 5,  bandY0 = 0,   bandY1 = 720 },
  { name = "15_rim_highlights",   opacity = 180, step = 6,  bandY0 = 40,  bandY1 = 700 },
  { name = "16_ui_markers_1px",   opacity = 255, step = 4,  bandY0 = 0,   bandY1 = 720 },
}

for idx = 1, #layerSpecs do
  local spec = layerSpecs[idx]
  local layer = idx == 1 and baseLayer or spr:newLayer()
  layer.name = spec.name
  layer.opacity = spec.opacity
  local img = Image(W, H, ColorMode.RGB)
  local rBase = (idx * 47 + 23) % 230 + 20
  local gBase = (idx * 83 + 61) % 230 + 20
  local bBase = (idx * 131 + 17) % 230 + 20
  local step = spec.step
  for y = spec.bandY0, spec.bandY1 - 1 do
    local ty = math.floor(y / 8)
    local py = y % 8
    for x = 0, W - 1 do
      local tx = math.floor(x / 8)
      local px = x % 8
      -- Leave ~30% transparent tiles so checkered bg & multi-layer alpha compositing are both exercised
      local tileHash = (tx * 7 + ty * 13 + idx * 5) % (step + 3)
      if tileHash < step then
        local isBorder = (px == 0 or py == 0)
        local isAccent = (px == 4 and py == 4)
        local shade = isBorder and -28 or (isAccent and 32 or (((tx + ty) % 2) * 12))
        local r = math.max(0, math.min(255, rBase + shade))
        local g = math.max(0, math.min(255, gBase + shade))
        local b = math.max(0, math.min(255, bBase + shade))
        local a = (tileHash == 0 and idx % 2 == 0) and 168 or spec.opacity
        img:drawPixel(x, y, app.pixelColor.rgba(r, g, b, a))
      end
    end
  end
  spr:newCel(layer, 1, img, Point(0, 0))
end

spr:saveCopyAs(${JSON.stringify(asePath)})
`;
  fs.writeFileSync(luaPath, lua);
  execFileSync(aseprite, ["-b", "--script", luaPath]);
  return fs.readFileSync(asePath);
}

function stats(values) {
  if (!values.length) {
    return { count: 0, mean: 0, median: 0, p95: 0, max: 0, min: 0 };
  }
  const sorted = [...values].sort((a, b) => a - b);
  const sum = sorted.reduce((acc, v) => acc + v, 0);
  const pick = (q) => sorted[Math.min(sorted.length - 1, Math.floor(q * (sorted.length - 1)))];
  return {
    count: sorted.length,
    min: Number(sorted[0].toFixed(2)),
    mean: Number((sum / sorted.length).toFixed(2)),
    median: Number(pick(0.5).toFixed(2)),
    p95: Number(pick(0.95).toFixed(2)),
    max: Number(sorted[sorted.length - 1].toFixed(2)),
  };
}

function cropUpscaledNearest(png, x0, y0, w, h, zoom = 4) {
  const cx0 = Math.max(0, Math.min(png.width - 1, Math.round(x0)));
  const cy0 = Math.max(0, Math.min(png.height - 1, Math.round(y0)));
  const cw = Math.max(1, Math.min(png.width - cx0, Math.round(w)));
  const ch = Math.max(1, Math.min(png.height - cy0, Math.round(h)));
  const out = new PNG({ width: cw * zoom, height: ch * zoom });
  for (let y = 0; y < ch; y++) {
    for (let x = 0; x < cw; x++) {
      const si = ((cy0 + y) * png.width + (cx0 + x)) * 4;
      for (let dy = 0; dy < zoom; dy++) {
        for (let dx = 0; dx < zoom; dx++) {
          const di = ((y * zoom + dy) * out.width + (x * zoom + dx)) * 4;
          out.data[di] = png.data[si];
          out.data[di + 1] = png.data[si + 1];
          out.data[di + 2] = png.data[si + 2];
          out.data[di + 3] = png.data[si + 3];
        }
      }
    }
  }
  return out;
}

// Playwright drops raw ArrayBuffers returned by page.evaluate. Send the same
// PNG string as the managed host, including the browser-side conversion cost.
const encodeCapture = process.env.BESPRITED_MCP_DIR
  ? require(path.resolve(process.env.BESPRITED_MCP_DIR, "dist/browser.js")).arrayBufferToPngBase64
  : async (bytes) => new Promise((resolve, reject) => {
      const reader = new FileReader();
      reader.onload = () => resolve(reader.result.split(",")[1]);
      reader.onerror = () => reject(reader.error);
      reader.readAsDataURL(new Blob([bytes]));
    });

const hostHtml = () => `<!doctype html>
<meta charset="utf-8">
<style>*{margin:0}html,body,iframe{width:100vw;height:100vh;border:0;overflow:hidden;display:block;background:#202020}</style>
<iframe id="editor" src="/besprited.html"></iframe>
<script>
const iframe = document.getElementById("editor");
window.__ready = false;
window.__opened = false;
let opSeq = 0;
if (!${process.env.BENCH_SHARED === "1"}) iframe.addEventListener("load", () => {
  const { port1, port2 } = new MessageChannel();
  window.__port = port1;
  const encodeCapture = ${encodeCapture.toString()};
  window.__runBespritedOperation = async payload => {
    const { bytes, ...reply } = await window.__runOperation(payload);
    return { ...reply, png: await encodeCapture(bytes) };
  };
  window.__runOperation = (payload) => new Promise((resolve, reject) => {
    const id = "bench-op-" + (++opSeq);
    const timer = setTimeout(() => reject(new Error("Operation timeout: " + id)), 60000);
    function onMsg({ data }) {
      if (!data || data.id !== id) return;
      clearTimeout(timer);
      port1.removeEventListener("message", onMsg);
      if (data.type === "operation-frame" || data.type === "operation-ack" || data.type === "operation-result") {
        resolve(data);
      } else {
        reject(new Error(data.message || ("Unexpected: " + data.type)));
      }
    }
    port1.addEventListener("message", onMsg);
    port1.postMessage({ ...payload, type: "editor-operation", id });
  });
  port1.onmessage = async ({ data }) => {
    if (!data) return;
    if (data.type === "watchdog-memory")
      window.__ticks = new Uint32Array(data.sharedBuffer, data.byteOffset, 32);
    if (data.type === "save" || data.type === "save-copy") {
      port1.postMessage({ type: "saved", id: data.id });
      return;
    }
    if (data.type === "ready") {
      window.__ready = true;
      window.__paintV4 = data.paintV4 === true;
      const bytes = await (await fetch("/fixture.aseprite")).arrayBuffer();
      port1.postMessage({ type: "open", name: "riviera_1280x720.aseprite", bytes }, [bytes]);
      for (let attempt = 0; attempt < 100; attempt++) {
        await new Promise((r) => setTimeout(r, 100));
        try {
          await window.__runOperation({ action: "capture" });
          window.__opened = true;
          break;
        } catch (err) {
          window.__lastOpenErr = String(err);
        }
      }
    }
  };
  iframe.contentWindow.postMessage({ type: "besprited:connect" }, location.origin, [port2]);
});
</script>`;

function startServer(fixtureBytes) {
  const mimeByExt = {
    ".html": "text/html; charset=utf-8",
    ".js": "application/javascript; charset=utf-8",
    ".wasm": "application/wasm",
    ".data": "application/octet-stream",
  };
  const server = http.createServer((req, res) => {
    res.setHeader("Cross-Origin-Opener-Policy", "same-origin");
    res.setHeader("Cross-Origin-Embedder-Policy", "require-corp");
    res.setHeader("Cache-Control", "no-store");
    const urlPath = (req.url || "/").split("?")[0];
    if (urlPath === "/") {
      res.writeHead(200, { "Content-Type": "text/html; charset=utf-8" });
      res.end(hostHtml());
      return;
    }
    if (urlPath === "/fixture.aseprite") {
      res.writeHead(200, { "Content-Type": "application/octet-stream" });
      res.end(fixtureBytes);
      return;
    }
    const clean = path.basename(urlPath);
    const filePath = path.join(webDir, clean);
    if (!fs.existsSync(filePath) || !fs.statSync(filePath).isFile()) {
      res.writeHead(404);
      res.end("not found");
      return;
    }
    res.writeHead(200, {
      "Content-Type": mimeByExt[path.extname(clean)] || "application/octet-stream",
    });
    fs.createReadStream(filePath).pipe(res);
  });
  return new Promise((resolve) => {
    server.listen(0, "127.0.0.1", () => {
      resolve({ server, baseUrl: `http://127.0.0.1:${server.address().port}` });
    });
  });
}

// Injects lightweight WebGL presentation instrumentation into the iframe window
// so we measure exact SDL_RenderPresent (gl.drawArrays) timestamps and pixel-shift latencies.
function webglProbeInitScript(extended) {
  if (window === window.top) return;
  const origGetContext = HTMLCanvasElement.prototype.getContext;
  window.__glStats = {
    measuring: false,
    presents: [],
    inputs: [],
    lastSig: 0,
    inputLatencies: [],
    pixelShifts: 0,
  };
  HTMLCanvasElement.prototype.getContext = function (type, attrs) {
    if (type === "webgl" || type === "webgl2" || type === "experimental-webgl") {
      attrs = Object.assign({}, attrs || {}, { preserveDrawingBuffer: true });
    }
    const ctx = origGetContext.call(this, type, attrs);
    if (
      ctx &&
      !ctx.__bespritedWrapped &&
      (type === "webgl" || type === "webgl2" || type === "experimental-webgl")
    ) {
      ctx.__bespritedWrapped = true;
      const origDrawArrays = ctx.drawArrays.bind(ctx);
      const bind = ctx.bindFramebuffer.bind(ctx),
        upload = ctx.texSubImage2D.bind(ctx);
      let target = null;
      ctx.bindFramebuffer = (kind, value) => {
        if (kind !== ctx.READ_FRAMEBUFFER) target = value;
        return bind(kind, value);
      };
      ctx.texSubImage2D = (...args) => {
        if (window.__glStats.measuring && typeof args[4] === "number" && typeof args[5] === "number") {
          window.__glStats.updated += args[4] * args[5];
        }
        return upload(...args);
      };
      // At 1× the sprite edge can cross the center of the window because
      // the timeline occupies the bottom. Sample inside the editor too.
      const strip = 64;
      // Longer drags can leave both central strips on the blank pasteboard.
      const rows = extended ? [0.5, 0.65, 0.7] : [0.5, 0.6];
      const probeWidth = rows.length * strip;
      const probeBuf = new Uint8Array(probeWidth * 4);
      // Store one row per draw on the GPU. WebGL 1 has no pixel pack buffers,
      // and synchronous per-draw readPixels dominates 5K timings.
      const samples = ctx.createTexture();
      const framebuffer = ctx.createFramebuffer();
      const useSamples = (callback) => {
        const prior = ctx.getParameter(ctx.TEXTURE_BINDING_2D);
        ctx.bindTexture(ctx.TEXTURE_2D, samples);
        try {
          callback();
        } finally {
          ctx.bindTexture(ctx.TEXTURE_2D, prior);
        }
      };
      useSamples(() => {
        ctx.texParameteri(ctx.TEXTURE_2D, ctx.TEXTURE_MIN_FILTER, ctx.NEAREST);
        ctx.texParameteri(ctx.TEXTURE_2D, ctx.TEXTURE_MAG_FILTER, ctx.NEAREST);
        ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, probeWidth, 1024, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, null);
      });
      const signature = (bytes) => {
        let h32 = 2166136261;
        for (const byte of bytes) h32 = Math.imul(h32 ^ byte, 16777619);
        return h32 >>> 0;
      };
      const center = (row) => signature(row.subarray(0, strip * 4));
      const computeSig = () => {
        const w = ctx.drawingBufferWidth;
        const h = ctx.drawingBufferHeight;
        if (w < strip || h < 80) throw Error("Pan viewport too small");
        const x = (w >> 1) - strip / 2;
        rows.forEach((y, i) => {
          ctx.readPixels(x, Math.floor(h * y), strip, 1, ctx.RGBA, ctx.UNSIGNED_BYTE, probeBuf.subarray(i * strip * 4));
        });
        st.centerSig = center(probeBuf);
        st.centerShifts = 0;
        st.uniformCenterMisses = 0;
        return signature(probeBuf);
      };
      const st = window.__glStats;
      const timings = [];
      const record = (sig, now, input) => {
        if (sig === st.lastSig) return;
        st.pixelShifts++;
        st.lastSig = sig;
        // Attribute a coalesced change to the oldest input since the prior
        // changed draw. Count the other samples as missed display intervals.
        if (input > st.consumed) {
          st.inputLatencies.push(now - st.inputs[st.consumed]);
          st.consumed = input;
        }
      };
      window.__startProbe = () => {
        timings.length = 0;
      };
      window.__finishProbe = () => {
        if (!timings.length) return;
        const bytes = new Uint8Array(timings.length * probeBuf.byteLength);
        bind(ctx.FRAMEBUFFER, framebuffer);
        ctx.framebufferTexture2D(ctx.FRAMEBUFFER, ctx.COLOR_ATTACHMENT0, ctx.TEXTURE_2D, samples, 0);
        ctx.readPixels(0, 0, probeWidth, timings.length, ctx.RGBA, ctx.UNSIGNED_BYTE, bytes);
        bind(ctx.FRAMEBUFFER, target);
        if (ctx.getError() !== ctx.NO_ERROR) throw Error("Failed to sample pan frames");
        timings.forEach(([now, input], i) => {
          const row = bytes.subarray(i * probeBuf.byteLength, (i + 1) * probeBuf.byteLength);
          const middle = center(row);
          const sig = signature(row);
          if (middle !== st.centerSig) st.centerShifts++;
          else if (sig !== st.lastSig && row.subarray(0, strip * 4).every((v, j) => v === row[j % 4]))
            st.uniformCenterMisses++;
          st.centerSig = middle;
          record(sig, now, input);
        });
      };
      ctx.drawArrays = function (mode, first, count) {
        const ret = origDrawArrays(mode, first, count);
        if (!target && ctx.drawingBufferWidth === window.__resizeWidth) {
          window.__resizeWidth = null;
          window.__firstResizeFrame = window.__sampleRegions();
        }
        if (st.measuring && !target) {
          const now = performance.now();
          st.presents.push(now);
          if (timings.length >= 1024) throw Error("Probe capacity exceeded");
          useSamples(() => {
            const x = (ctx.drawingBufferWidth >> 1) - strip / 2;
            const h = ctx.drawingBufferHeight;
            rows.forEach((y, i) => {
              ctx.copyTexSubImage2D(ctx.TEXTURE_2D, 0, i * strip, timings.length, x, Math.floor(h * y), strip, 1);
            });
          });
          timings.push([now, st.inputs.length]);
        }
        return ret;
      };
      window.__readCenterSig = computeSig;
    }
    return ctx;
  };
}

// These pointers stop at the canvas. Check that the complete batch reaches
// the queue before one pump, without relying on the next animation frame.
async function checkDirectInput(frame) {
  await frame.evaluate(() => {
    const canvas = document.querySelector("#canvas");
    const ticks = window.parent.__ticks;
    const original = Module._pumpBrowserInput;
    const calls = [];
    Module._pumpBrowserInput = () => {
      calls.push(Atomics.load(ticks, 2));
      original();
    };
    function send(type, id, dx, points = 1) {
      const x = canvas.clientWidth / 2 + dx;
      const y = canvas.clientHeight * 0.4 + (id === 21 ? 28 : -28);
      const event = new PointerEvent(type, {
        pointerId: id, pointerType: id === 22 ? "pen" : "touch", bubbles: true,
        cancelable: true, clientX: x, clientY: y, buttons: id === 22 ? 0 : 1,
      });
      if (points > 1) {
        Object.defineProperty(event, "getCoalescedEvents", {
          value: () => Array.from({ length: points }, (_, i) => ({
            clientX: x + i - points + 1, clientY: y, pressure: 0,
          })),
        });
      }
      const before = Atomics.load(ticks, 2);
      calls.length = 0;
      canvas.dispatchEvent(event);
      if (calls.length !== 1 || (type === "pointermove" && calls[0] - before < points))
        throw Error(`Expected one pump after ${points} ${event.pointerType} samples on ${type}`);
    }
    try {
      send("pointerdown", 20, 0);
      send("pointerdown", 21, 0);
      send("pointermove", 20, 30);
      send("pointermove", 21, 30);
      send("pointercancel", 20, 30);
      send("pointercancel", 21, 30);
      send("pointermove", 22, 20, 4);
    } finally {
      Module._pumpBrowserInput = original;
    }
  });
  console.log("Touch and coalesced pen events pumped directly");
}

async function runPanSequence(frame, {
  frames = 60, coalescedPerFrame = 6, stepX = 5, stepY = 3, checkWake = false, burst = false,
} = {}) {
  return await frame.evaluate(
    async ({ frames, coalescedPerFrame, stepX, stepY, paced, sustained, checkWake, burst }) => {
      const canvas = document.getElementById("canvas");
      const rect = canvas.getBoundingClientRect();
      const startX = Math.round(rect.left + rect.width * 0.52);
      const startY = Math.round(rect.top + rect.height * 0.50);

      const waitRaf = () => new Promise((r) => requestAnimationFrame(r));
      const dispatchMouse = (type, x, y, buttons, button = 1) => {
        canvas.dispatchEvent(
          new MouseEvent(type, {
            clientX: x,
            clientY: y,
            button,
            buttons,
            bubbles: true,
            cancelable: true,
            view: window,
          })
        );
      };
      const dispatchTimes = [];
      const dispatchCoalescedPointerMove = (samples, buttons = 4) => {
        const make = (pt) =>
          new PointerEvent("pointermove", {
            clientX: pt.x,
            clientY: pt.y,
            button: -1,
            buttons,
            pointerId: 1,
            pointerType: "mouse",
            isPrimary: true,
            bubbles: true,
            cancelable: true,
            view: window,
          });
        const ev = make(samples[samples.length - 1]);
        Object.defineProperty(ev, "getCoalescedEvents", {
          value: () => samples.map(make),
        });
        const start = performance.now();
        canvas.dispatchEvent(ev);
        if (samples.length > 1) dispatchTimes.push(performance.now() - start);
      };

      // Position mouse in editor center & start middle-button drag pan
      canvas.dispatchEvent(
        new PointerEvent("pointermove", {
          clientX: startX,
          clientY: startY,
          button: -1,
          buttons: 0,
          pointerId: 1,
          pointerType: "mouse",
          isPrimary: true,
          bubbles: true,
          cancelable: true,
          view: window,
        })
      );
      dispatchMouse("mousemove", startX, startY, 0, 0);
      await waitRaf();
      await waitRaf();

      const st = window.__glStats;
      st.presents = [];
      st.updated = 0;
      st.inputLatencies = [];
      st.pixelShifts = 0;
      st.lastSig = window.__readCenterSig ? window.__readCenterSig() : 0;
      st.inputs = [];
      st.consumed = 0;

      canvas.dispatchEvent(
        new PointerEvent("pointerdown", {
          clientX: startX,
          clientY: startY,
          button: 1,
          buttons: 4,
          pointerId: 1,
          pointerType: "mouse",
          isPrimary: true,
          bubbles: true,
          cancelable: true,
          view: window,
        })
      );
      dispatchMouse("mousedown", startX, startY, 4, 1);
      await waitRaf();

      window.__startProbe();
      st.measuring = true;
      const t0 = performance.now();
      const rafTimestamps = [];
      const ticks = (checkWake || burst) && window.parent.__ticks;
      if ((checkWake || burst) && !ticks) throw Error("Expected shared watchdog memory");
      let wakeChecks = 0;
      let curX = startX;
      let curY = startY;

      for (let f = 0; f < frames; f++) {
        // The short oscillation stays inside the screen margin.
        // Long vertical drags must also cross it and reverse cleanly.
        const dir = (sustained ? f < frames / 2 : f % 30 < 15) ? -1 : 1;
        const samples = [];
        for (let s = 1; s <= coalescedPerFrame; s++) {
          samples.push({
            x: curX + dir * ((stepX * s) / coalescedPerFrame),
            y: curY + dir * ((stepY * s) / coalescedPerFrame),
          });
        }
        curX = Math.round(samples[samples.length - 1].x);
        curY = Math.round(samples[samples.length - 1].y);

        const consumed = ticks && Atomics.load(ticks, 4);
        const flip = burst && Atomics.load(ticks, 5);
        st.inputs.push(performance.now());
        dispatchCoalescedPointerMove(samples, 4);
        dispatchMouse("mousemove", curX, curY, 4, 1);

        if (burst) {
          // Hold the main thread for two completed worker flips. Yield
          // between pairs so each starts with an up-to-date GPU texture.
          const end = performance.now() + 100;
          while (Atomics.load(ticks, 5) === flip || !Atomics.load(ticks, 6)) {
            if (performance.now() >= end) throw Error("Worker did not finish queued pan");
          }
          if (f % 2) {
            await waitRaf();
            await waitRaf();
          }
          continue;
        }
        if (checkWake) {
          // Keep the browser on this task so rAF cannot rescue a lost wake.
          // Wait for the first dequeue, then let the worker start painting.
          const until = performance.now() + 5;
          while (Atomics.load(ticks, 4) === consumed && performance.now() < until) {}
          const delay = performance.now() + 0.15;
          while (performance.now() < delay) {}
          const before = Atomics.load(ticks, 4);
          const queued = Atomics.load(ticks, 2);
          if (before !== consumed && Atomics.load(ticks, 6) === 0) {
            dispatchCoalescedPointerMove([{ x: curX + 1, y: curY }], 4);
            if (Atomics.load(ticks, 2) !== queued) {
              const end = performance.now() + 20;
              while (Atomics.load(ticks, 4) === before && performance.now() < end) {}
              if (Atomics.load(ticks, 4) !== before) wakeChecks++;
              else if (Atomics.load(ticks, 6) === 1) throw Error("Worker parked with a drag queued");
            }
          }
          await waitRaf();
          await waitRaf();
          continue;
        }
        if (paced) {
          const remaining = t0 + ((f + 1) * 1000) / 120 - performance.now();
          await new Promise((resolve) => setTimeout(resolve, Math.max(0, remaining)));
          continue;
        }
        // Also simulate mid-frame high-rate mouse polling wakeup (4ms later)
        await new Promise((r) => setTimeout(r, 4));
        const midX = curX + dir;
        dispatchCoalescedPointerMove([{ x: midX, y: curY }], 4);
        dispatchMouse("mousemove", midX, curY, 4, 1);
        curX = midX;

        const rafNow = await waitRaf();
        rafTimestamps.push(rafNow);
      }

      // Allow final queued frame to present
      await waitRaf();
      await waitRaf();
      const totalElapsedMs = performance.now() - t0;
      st.measuring = false;
      window.__finishProbe();

      dispatchMouse("mouseup", curX, curY, 0, 1);
      canvas.dispatchEvent(
        new PointerEvent("pointerup", {
          clientX: curX,
          clientY: curY,
          button: 1,
          buttons: 0,
          pointerId: 1,
          pointerType: "mouse",
          isPrimary: true,
          bubbles: true,
          cancelable: true,
          view: window,
        })
      );

      const presentDeltas = [];
      for (let i = 1; i < st.presents.length; i++) {
        presentDeltas.push(st.presents[i] - st.presents[i - 1]);
      }
      const rafDeltas = [];
      for (let i = 1; i < rafTimestamps.length; i++) {
        rafDeltas.push(rafTimestamps[i] - rafTimestamps[i - 1]);
      }

      return {
        wakeChecks,
        dispatchedFrames: frames,
        totalElapsedMs: Number(totalElapsedMs.toFixed(2)),
        presentedFrames: st.presents.length,
        uploadedMegapixels: Number((st.updated / 1e6).toFixed(2)),
        pixelShifts: st.pixelShifts,
        centerShifts: st.centerShifts,
        uniformCenterMisses: st.uniformCenterMisses,
        effectivePresentedFps: Number(((st.pixelShifts * 1000) / totalElapsedMs).toFixed(2)),
        dispatchTimes,
        // Long host tasks can delay the next input itself. Input-to-draw
        // latency alone cannot see that interruption.
        inputIntervals: st.inputs.slice(1).map((t, i) => t - st.inputs[i]),
        presentDeltas,
        rafDeltas,
        inputLatencies: st.inputLatencies,
      };
    },
    {
      frames: process.env.PAN_120HZ === "1" && frames === 60 ? (boundary ? 256 : extended ? 192 : 120) : frames,
      coalescedPerFrame,
      stepX,
      stepY,
      checkWake,
      burst,
      paced: process.env.PAN_120HZ === "1",
      sustained: process.env.PAN_SUSTAINED === "1",
    }
  );
}

async function runPerformanceBenchmarks(browser, baseUrl, authority) {
  const context = await browser.newContext({
    viewport: process.env.PAN_5K ? { width: 2502, height: 1321 } : { width: 1280, height: 800 },
    deviceScaleFactor: process.env.PAN_5K ? 2 : 1,
  });
  await context.addInitScript(webglProbeInitScript, extended);
  const page = await context.newPage();

  try {
    await page.goto(baseUrl, { waitUntil: "domcontentloaded" });
    if (authority) {
      await page.waitForLoadState("load");
      await authority.attach(page);
      await page.waitForFunction(async () => {
        try {
          await window.__op({ action: "list-layers" });
          return true;
        } catch {
          return false;
        }
      });
    } else await page.waitForFunction(() => window.__opened === true, null, { timeout: 30000 });
    await page.waitForTimeout(400);

    const frame = page.frames().find((f) => f.url().includes("/besprited.html"));
    assert.ok(frame, "Found besprited iframe");
    const canvas = frame.locator("#canvas");
    const renderer = await frame.evaluate(() => {
      const canvas = document.querySelector("canvas");
      const gl = canvas.getContext("webgl2") || canvas.getContext("webgl");
      if (!gl) throw Error("No WebGL context. Check BENCH_GL and the active display.");
      const info = gl.getExtension("WEBGL_debug_renderer_info");
      return gl.getParameter(info ? info.UNMASKED_RENDERER_WEBGL : gl.RENDERER);
    });
    console.log("Renderer", renderer);
    if (["native", "vulkan"].includes(process.env.BENCH_GL))
      assert.doesNotMatch(renderer, /swiftshader|llvmpipe/i);
    const refresh = display ? await require("./shared_benchmark.cjs").measureDisplay(page) : null;
    await canvas.focus();

    // Ensure 100% zoom (1x) and centered sprite
    await page.keyboard.press("1");
    await page.keyboard.press("Shift+C");
    await page.waitForTimeout(250);

    if (process.env.PAN_WAKE === "1") {
      assert.ok(!authority, "PAN_WAKE requires the standalone test host");
      const probe = await runPanSequence(frame, { frames: 24, checkWake: true });
      assert.ok(probe.wakeChecks >= 6, "Insufficient overlapping drag samples");
      console.log("Queued drags consumed without another refresh", probe.wakeChecks);
      await page.waitForTimeout(250);
    }

    // Warmup 10-frame pan
    await runPanSequence(frame, { frames: 10, coalescedPerFrame: 4, stepX: 3, stepY: 2 });
    await page.waitForTimeout(260);

    const verifyPan = async (resizeWidth) => {
      if (!process.env.PAN_VERIFY) return;
      await page.waitForTimeout(350);
      // Include the independently scrolling mini-preview and the area
      // covered by its window on large displays.
      const regions = [[0.2, 0.2, 0.6, 0.4]];
      if (process.env.PAN_5K) {
        regions.push([0.74, 0.75, 0.22, 0.18]);
        // Check the timeline rows and the padding past the last frame
        // after layer changes and window resizes.
        regions.push([0, 0.78, 1, 0.19]);
        // The zoom label should change only on zoom, never on a pan.
        regions.push([0.957, 0.974, 0.036, 0.022]);
      }
      await frame.evaluate((regions) => {
        window.__sampleRegions = () => {
          const canvas = document.querySelector("#canvas");
          const gl = canvas.getContext("webgl2") || canvas.getContext("webgl");
          return Promise.all(regions.map(async ([x, y, width, height]) => {
            const w = Math.floor(gl.drawingBufferWidth * width);
            const h = Math.floor(gl.drawingBufferHeight * height);
            const bytes = new Uint8Array(w * h * 4);
            gl.readPixels(
              Math.floor(gl.drawingBufferWidth * x),
              gl.drawingBufferHeight - Math.floor(gl.drawingBufferHeight * y) - h,
              w, h, gl.RGBA, gl.UNSIGNED_BYTE, bytes
            );
            return Array.from(new Uint8Array(await crypto.subtle.digest("SHA-256", bytes))).join("-");
          }));
        };
      }, regions);
      const sample = () => frame.evaluate(() => window.__sampleRegions());
      const capture = () =>
        page.evaluate(async (regions) => {
          const execute = window.__op || window.__runOperation;
          const { bytes } = await execute({ action: "capture" });
          const bitmap = await createImageBitmap(new Blob([bytes], { type: "image/png" }));
          try {
            return await Promise.all(regions.map(async ([x, y, width, height]) => {
              const w = Math.floor(bitmap.width * width);
              const h = Math.floor(bitmap.height * height);
              const ctx = new OffscreenCanvas(w, h).getContext("2d");
              ctx.drawImage(bitmap, -Math.floor(bitmap.width * x), -Math.floor(bitmap.height * y));
              const hash = await crypto.subtle.digest("SHA-256", ctx.getImageData(0, 0, w, h).data);
              return Array.from(new Uint8Array(hash)).join("-");
            }));
          } finally {
            bitmap.close();
          }
        }, regions);
      if (resizeWidth) {
        // Capture the very first draw at the new size. A later draw can
        // conceal a frame copied from the previous window layout.
        await frame.evaluate((width) => {
          window.__firstResizeFrame = null;
          window.__resizeWidth = width * devicePixelRatio;
        }, resizeWidth);
        await page.setViewportSize({ ...page.viewportSize(), width: resizeWidth });
        await frame.waitForFunction(() => !!window.__firstResizeFrame, null, { timeout: 5000 });
      }
      const before = resizeWidth ? await frame.evaluate(() => window.__firstResizeFrame) : await sample();
      const beforeCapture = await capture();
      await page.evaluate(async () => {
        const execute = window.__op || window.__runOperation;
        const tree = await execute({ action: "list-layers" });
        await execute({ action: "set-layer-visibility", layer: tree.data.activeLayerIndex, select: true });
      });
      await page.waitForTimeout(350);
      assert.deepEqual(await sample(), before, "Panned viewport differs from full repaint");
      assert.deepEqual(await capture(), beforeCapture, "Incremental PNG differs from full repaint");
      return before.at(-1);
    };
    const initialZoom = await verifyPan();

    // 1. Pan at 1x (100%)
    const pan1xRaw = await runPanSequence(frame, {
      frames: 60,
      coalescedPerFrame: 6,
      // Keep the small sprite under the 1x probes for all 128 steps
      // before reversal. The zoomed phases cross the backing margin.
      stepX: boundary ? 3 : 4,
      stepY: boundary ? 2 : 3,
    });

    const afterPan = await verifyPan();
    if (process.env.PAN_VERIFY && process.env.PAN_5K)
      assert.equal(afterPan, initialZoom, "Pan changed the zoom label");
    // Enable Pixel Grid (Alt+Shift+G) and zoom to 400% (key '3')
    await page.waitForTimeout(260);
    await canvas.focus();
    await page.keyboard.press("Alt+Shift+G");
    await page.keyboard.press("3");
    await page.keyboard.press("Shift+C");
    await page.waitForTimeout(260);

    // 2. Pan at 4x (400%) with Pixel Grid enabled
    const pan4xRaw = await runPanSequence(frame, {
      frames: 60,
      coalescedPerFrame: 6,
      stepX: 6,
      stepY: 4,
    });

    const zoom4x = await verifyPan();
    if (process.env.PAN_VERIFY && process.env.PAN_5K)
      assert.notEqual(zoom4x, initialZoom, "Zoom label did not update");
    // Zoom to 800% (key '4') with Pixel Grid enabled
    await page.waitForTimeout(260);
    await canvas.focus();
    await page.keyboard.press("4");
    await page.keyboard.press("Shift+C");
    await page.waitForTimeout(260);

    // 3. Pan at 8x (800%) with Pixel Grid enabled
    const pan8xRaw = await runPanSequence(frame, {
      frames: 60,
      coalescedPerFrame: 6,
      stepX: 8,
      stepY: 5,
    });

    await verifyPan();
    // 4. Pan at 4x concurrently with live MCP paint + capture operations
    await page.waitForTimeout(260);
    await canvas.focus();
    await page.keyboard.press("3");
    await page.keyboard.press("Shift+C");
    await page.waitForTimeout(260);

    const useV4 = !authority && !!process.env.BESPRITED_MCP_DIR && await page.evaluate(() => window.__paintV4);
    const transport = useV4
      ? require(path.resolve(process.env.BESPRITED_MCP_DIR, "dist/paint-transport.js"))
      : {};
    const hostPayload = transport.hostPayload ??
      ((body) => body.action === "paint" ? JSON.stringify(body) : body);
    const pngSizes = [];
    const mcpTrafficPromise = (async () => {
      const execute = async (body) => {
        const reply = await (authority ? authority.execute(body) : page.evaluate(
          transport.runHostOperation ?? ((op) => window.__runBespritedOperation(typeof op === "string" ? JSON.parse(op) : op)),
          hostPayload(body, useV4, !!transport.runHostOperation)
        ));
        const png = Buffer.from(reply.png, "base64");
        assert.equal(png.subarray(0, 8).toString("hex"), "89504e470d0a1a0a");
        assert.equal(png.subarray(-8).toString("hex"), "49454e44ae426082");
        pngSizes.push(png.length);
      };
      const mcpLatencies = [];
      for (let i = 0; i < 4; i++) {
        const t0 = performance.now();
        await execute({
          action: "paint",
          layer: paintLayer,
          frame: 0,
          pixels: largePatch ? Array.from({ length: 9295 }, (_, j) => {
            // An odd stride visits distinct pixels in the power-of-two area.
            const offset = (j * 997) % 32768;
            return {
              x: 510 + (offset % 256),
              y: 290 + Math.floor(offset / 256),
              rgba: [250 - i, 80, 220, 255],
            };
          }) : [
            { x: 600 + i * 3, y: 340 + i * 2, rgba: [250, 80, 220, 255] },
            { x: 601 + i * 3, y: 340 + i * 2, rgba: [250, 80, 220, 255] },
          ],
        });
        mcpLatencies.push(performance.now() - t0);
        await new Promise((r) => setTimeout(r, 35));
        const t1 = performance.now();
        await execute({ action: "capture" });
        mcpLatencies.push(performance.now() - t1);
        await new Promise((r) => setTimeout(r, 35));
      }
      return mcpLatencies;
    })();

    const [panDuringMcpRaw, mcpLatencies] = await Promise.all([
      runPanSequence(frame, { frames: 60, coalescedPerFrame: 6, stepX: 8, stepY: 5 }),
      mcpTrafficPromise,
    ]);

    if (authority) {
      await page.waitForFunction(() => window.failures.length || session.editor.getRevision() === 4, null, {
        timeout: 12000,
      });
      assert.deepEqual(await page.evaluate(() => window.failures), []);
    }
    await verifyPan();
    if (process.env.PAN_BURST === "1") {
      assert.ok(!authority && process.env.PAN_5K === "1" && process.env.PAN_VERIFY === "1",
        "PAN_BURST requires standalone PAN_5K=1 PAN_VERIFY=1");
      const pairs = await runPanSequence(frame, { frames: 8, burst: true });
      console.log("Four queued pan pairs uploaded MP", pairs.uploadedMegapixels);
      assert.ok(pairs.pixelShifts >= 4, "Expected four changed draws");
      // A single viewport fallback uploads over seven megapixels at 5K.
      assert.ok(pairs.uploadedMegapixels < 7, "Queued pan forced a viewport upload");
      await verifyPan();
    }
    if (process.env.PAN_VERIFY) {
      // Resize while the texture holds pixels absent from the upload buffer.
      const size = page.viewportSize();
      for (const width of [size.width - 32, size.width]) {
        await verifyPan(width);
      }
    }
    for (const phase of [pan1xRaw, pan4xRaw, pan8xRaw, panDuringMcpRaw]) {
      assert.ok(phase.inputLatencies.length, "No changed pan draw observed");
    }
    if (process.env.PAN_WAKE === "1") await checkDirectInput(frame);
    const summarize = (raw) => ({
      dispatchedFrames: raw.dispatchedFrames,
      uploadedMegapixels: raw.uploadedMegapixels,
      presentedFrames: raw.presentedFrames,
      pixelShifts: raw.pixelShifts,
      centerShifts: raw.centerShifts,
      uniformCenterMisses: raw.uniformCenterMisses,
      totalElapsedMs: raw.totalElapsedMs,
      effectivePresentedFps: raw.effectivePresentedFps,
      batchDispatchMs: stats(raw.dispatchTimes),
      inputIntervalMs: stats(raw.inputIntervals),
      presentFrameTimeMs: stats(raw.presentDeltas),
      rafIntervalMs: stats(raw.rafDeltas),
      inputToPresentLatencyMs: stats(raw.inputLatencies),
      missedPct120Hz:
        process.env.PAN_120HZ === "1"
          ? Number(
              (
                100 *
                (1 - raw.inputLatencies.filter((t) => t <= 1000 / 120).length / raw.dispatchedFrames)
              ).toFixed(2)
            )
          : undefined,
    });

    return {
      renderer,
      refresh: await require("./shared_benchmark.cjs").checkRefresh(page, refresh),
      pan1x: summarize(pan1xRaw),
      pan4xGrid: summarize(pan4xRaw),
      pan8xGrid: summarize(pan8xRaw),
      pan4xDuringMcp: {
        ...summarize(panDuringMcpRaw),
        paintLayer,
        pixelsPerPaint: largePatch ? 9295 : 2,
        mcpRoundTripMs: stats(mcpLatencies),
        pngSizes,
        transport: authority ? "shared" : useV4 ? "V4" : "JSON",
      },
    };
  } finally {
    await context.close();
  }
}

async function runCrispnessAudit(browser, baseUrl) {
  const configs = [
    { key: "dpr_1", dpr: 1, width: 1280, height: 800 },
    { key: "dpr_1.25", dpr: 1.25, width: 1280, height: 800 },
    { key: "dpr_1.25_odd_1281x801", dpr: 1.25, width: 1281, height: 801 },
    { key: "dpr_1.5", dpr: 1.5, width: 1280, height: 800 },
    { key: "dpr_1.5_odd_1281x801", dpr: 1.5, width: 1281, height: 801 },
    { key: "dpr_2", dpr: 2, width: 1280, height: 800 },
  ];
  const results = {};

  for (const { key, dpr, width, height } of configs) {
    const context = await browser.newContext({
      viewport: { width, height },
      deviceScaleFactor: dpr,
    });
    const page = await context.newPage();
    try {
      await page.goto(baseUrl, { waitUntil: "domcontentloaded" });
      await page.waitForFunction(() => window.__opened === true, null, { timeout: 30000 });
      await page.waitForTimeout(350);

      const frame = page.frames().find((f) => f.url().includes("/besprited.html"));
      assert.ok(frame, "Found besprited iframe");
      const canvas = frame.locator("#canvas");
      await canvas.focus();

      // Enable Pixel Grid and zoom to 800% so UI fonts, icons, AND pixel grid are all visible in one crispness shot
      await page.keyboard.press("Alt+Shift+G");
      await page.keyboard.press("4");
      await page.keyboard.press("Shift+C");
      await page.waitForTimeout(300);

      const metrics = await frame.evaluate(() => {
        const c = document.getElementById("canvas");
        const r = c.getBoundingClientRect();
        const cs = getComputedStyle(c);
        const gl = c.getContext("webgl2") || c.getContext("webgl");
        return {
          devicePixelRatio: window.devicePixelRatio,
          innerWidth: window.innerWidth,
          innerHeight: window.innerHeight,
          cssWidth: Number(r.width.toFixed(4)),
          cssHeight: Number(r.height.toFixed(4)),
          expectedBackingWidth: Number((r.width * window.devicePixelRatio).toFixed(4)),
          expectedBackingHeight: Number((r.height * window.devicePixelRatio).toFixed(4)),
          canvasWidth: c.width,
          canvasHeight: c.height,
          drawingBufferWidth: gl ? gl.drawingBufferWidth : c.width,
          drawingBufferHeight: gl ? gl.drawingBufferHeight : c.height,
          backingToExpectedRatioX: Number((c.width / (r.width * window.devicePixelRatio)).toFixed(4)),
          backingToExpectedRatioY: Number((c.height / (r.height * window.devicePixelRatio)).toFixed(4)),
          fractionalResidualX: Number(Math.abs(c.width - r.width * window.devicePixelRatio).toFixed(4)),
          fractionalResidualY: Number(Math.abs(c.height - r.height * window.devicePixelRatio).toFixed(4)),
          imageRendering: cs.imageRendering,
        };
      });

      assert.equal(metrics.canvasWidth, metrics.drawingBufferWidth);
      assert.equal(metrics.canvasHeight, metrics.drawingBufferHeight);
      assert.ok(metrics.fractionalResidualX < 0.5 && metrics.fractionalResidualY < 0.5, key);
      assert.equal(metrics.imageRendering, "pixelated");

      const dprTag = key.replace(/\./g, "_");
      const shotBuf = await canvas.screenshot({ timeout: 10000 });
      const shotPath = path.join(outDir, `ui_8x_grid_${dprTag}.png`);
      fs.writeFileSync(shotPath, shotBuf);

      const png = PNG.sync.read(shotBuf);
      // Save nearest-neighbor inspection crops:
      //   1. Top-left menu bar + tabs + bitmap font glyphs
      //   2. Center 800% sprite pixels + 1px pixel grid + checkered transparency
      const menuCrop = cropUpscaledNearest(png, 0, 0, Math.round(280 * dpr), Math.round(90 * dpr), 3);
      const menuCropPath = path.join(outDir, `crop_menu_font_${dprTag}.png`);
      fs.writeFileSync(menuCropPath, PNG.sync.write(menuCrop));

      const gridCrop = cropUpscaledNearest(
        png,
        Math.round(png.width * 0.46),
        Math.round(png.height * 0.42),
        Math.round(140 * dpr),
        Math.round(110 * dpr),
        3
      );
      const gridCropPath = path.join(outDir, `crop_pixel_grid_${dprTag}.png`);
      fs.writeFileSync(gridCropPath, PNG.sync.write(gridCrop));

      results[key] = {
        ...metrics,
        screenshotWidth: png.width,
        screenshotHeight: png.height,
        files: {
          full: shotPath,
          menuFontCrop: menuCropPath,
          pixelGridCrop: gridCropPath,
        },
      };
    } finally {
      await context.close();
    }
  }
  return results;
}

async function main() {
  fs.mkdirSync(outDir, { recursive: true });
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "besprited-pan-bench-"));
  let serverInfo, authority;
  let browser;
  try {
    console.log(`[bench:${label}] Generating 16-layer 1280x720 fixture in ${tmpDir}...`);
    const fixtureBytes = generateLayered1280x720Fixture(tmpDir);
    console.log(`[bench:${label}] Fixture size: ${fixtureBytes.length} bytes; serving ${webDir}`);

    serverInfo = await startServer(fixtureBytes);
    const native = process.env.BENCH_GL === "native";
    const hardware = native || process.env.BENCH_GL === "vulkan";
    browser = await chromium.launch({
      executablePath: chromeExecutable,
      headless: !hardware && !display,
      args: [
        ...(native
          ? ["--enable-gpu-rasterization"]
          : hardware
            ? ["--use-gl=angle", "--use-angle=vulkan", "--enable-features=Vulkan", "--enable-gpu-rasterization"]
            : ["--use-gl=angle", "--use-angle=swiftshader"]),
        "--enable-webgl",
        ...(process.env.PAN_5K
          ? [
              "--disable-dev-shm-usage",
              ...(display ? [] : ["--disable-frame-rate-limit", "--disable-gpu-vsync"]),
              "--disable-renderer-backgrounding",
            ]
          : []),
        "--ignore-gpu-blocklist",
        "--no-sandbox",
      ],
    });

    console.log(`[bench:${label}] Running panning performance & input-latency benchmarks...`);
    if (process.env.BENCH_SHARED === "1") {
      assert.ok(perfOnly, "Use --perf-only with BENCH_SHARED");
      authority = await require("./shared_benchmark.cjs").start(tmpDir, fixtureBytes, serverInfo.baseUrl);
    }
    const performance = await runPerformanceBenchmarks(browser, serverInfo.baseUrl, authority);

    let crispness = {};
    if (!perfOnly) {
      console.log(`[bench:${label}] Running DPR (1, 1.25, 1.5, 2) crispness & screenshot audit...`);
      crispness = await runCrispnessAudit(browser, serverInfo.baseUrl);
    }

    const report = {
      label,
      transport: authority ? "network" : "in-process",
      hardwareRequested: hardware,
      hiDpi: !!process.env.PAN_5K,
      verifiedRepaint: !!process.env.PAN_VERIFY,
      sustained: process.env.PAN_SUSTAINED === "1",
      targetRefreshHz: process.env.PAN_120HZ === "1" ? 120 : undefined,
      extended,
      boundary,
      webDir,
      timestamp: new Date().toISOString(),
      document: { width: 1280, height: 720, layers: 16, bytes: fixtureBytes.length },
      performance,
      crispness,
    };

    const reportPath = path.join(outDir, "report.json");
    fs.writeFileSync(reportPath, JSON.stringify(report, null, 2));
    console.log(JSON.stringify(report, null, 2));
  } finally {
    await authority?.close();
    if (browser) await browser.close();
    if (serverInfo) serverInfo.server.close();
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
