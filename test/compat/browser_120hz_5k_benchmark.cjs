#!/usr/bin/env node
"use strict";

/**
 * 120 Hz (8.33 ms/frame) 5K HiDPI (5004x2642) Cursor & Freehand Ink Latency Benchmark
 * on a private scratch copy of grouped Riviera revision 47 (1280x720, 66 layers).
 *
 * BENCH_SAMPLE_INK=1 uses the private RGB fixture made with ink_calibration.lua.
 * It times a horizontal stroke by checking the actual pixels of each draw.
 * The default zigzag path estimates timing from texture upload rectangles.
 *
 * Profiles separately:
 *   1. cursorIdle         - 120 Hz pointer hover -> visible cursor commit
 *   2. cursorUnderMcpLoad - 120 Hz pointer hover -> visible cursor commit during concurrent MCP captures & saves
 *   3. inkIdle            - 120 Hz freehand Pencil drag -> visible WebGL ink present
 *   4. inkUnderMcpLoad    - 120 Hz freehand Pencil drag -> visible WebGL ink present during concurrent MCP captures & saves
 *
 * Reports p50 (median), p95, max, mean (ms), 120 Hz missed frames (> 8.333 ms or coalesced/skipped presents),
 * WebGL renderer string, and exact backing dimensions (5004x2642).
 */

const assert = require("node:assert/strict");
const fs = require("node:fs");
const http = require("node:http");
const path = require("node:path");

const extraModules = path.resolve(
  process.env.BESPRITED_MCP_DIR
    ? path.join(process.env.BESPRITED_MCP_DIR, "node_modules")
    : path.resolve(__dirname, "../../../besprited-mcp/node_modules")
);
if (fs.existsSync(extraModules) && !module.paths.includes(extraModules)) {
  module.paths.push(extraModules);
}

const { chromium } = require("playwright-core");

const webDir = path.resolve(
  process.argv[2] || path.resolve(__dirname, "../../../.build-cache/build/web/bin")
);
const fixtureSource = path.resolve(
  process.argv[3] ||
    path.resolve(__dirname, "../../../scratch/riviera-r47-bench/riviera-47-soft-copy.aseprite")
);
const outJsonPath = process.argv[4] ? path.resolve(process.argv[4]) : "";
const sampleInk = process.env.BENCH_SAMPLE_INK === "1";
const useHardwareGl = process.env.BENCH_SWIFTSHADER !== "1";
const chromeExecutable =
  process.env.CHROMIUM || (fs.existsSync("/usr/bin/google-chrome") ? "/usr/bin/google-chrome" : undefined);

const TARGET_BACKING_W = 5004;
const TARGET_BACKING_H = 2642;
const TARGET_DPR = 2;
const TARGET_CSS_W = TARGET_BACKING_W / TARGET_DPR; // 2502
const TARGET_CSS_H = TARGET_BACKING_H / TARGET_DPR; // 1321
const FRAME_BUDGET_120HZ_MS = 1000 / 120; // 8.3333 ms

function percentile(sorted, p) {
  if (!sorted.length) return 0;
  const idx = Math.min(sorted.length - 1, Math.max(0, Math.floor((p / 100) * sorted.length)));
  return Number(sorted[idx].toFixed(2));
}

function summarizeLatency(samples, totalDispatched) {
  const latencies = samples.map((s) => s.latencyMs);
  const sorted = [...latencies].sort((a, b) => a - b);
  const mean = sorted.length ? sorted.reduce((a, b) => a + b, 0) / sorted.length : 0;
  const overBudget = latencies.filter((v) => v > FRAME_BUDGET_120HZ_MS).length;
  const overTwoFrames = latencies.filter((v) => v > FRAME_BUDGET_120HZ_MS * 2).length;

  // A 120 Hz frame is missed if an input sample either took > 8.333 ms to become visible
  // or shared a delayed batch/never received its own timely visible update.
  const uniquePresentIds = new Set(samples.map((s) => s.presentId)).size;
  const skippedFrames = Math.max(0, totalDispatched - uniquePresentIds);
  const timely = samples.filter((s) => s.latencyMs <= FRAME_BUDGET_120HZ_MS);
  const missedFrames120Hz = totalDispatched - new Set(timely.map((s) => s.presentId)).size;

  return {
    dispatchedSamples: totalDispatched,
    matchedSamples: samples.length,
    uniqueVisiblePresents: uniquePresentIds,
    p50Ms: percentile(sorted, 50),
    p95Ms: percentile(sorted, 95),
    p99Ms: percentile(sorted, 99),
    maxMs: sorted.length ? Number(sorted[sorted.length - 1].toFixed(2)) : 0,
    meanMs: Number(mean.toFixed(2)),
    over8_33msCount: overBudget,
    over16_67msCount: overTwoFrames,
    skippedOrCoalescedFrames: skippedFrames,
    missedFrames120Hz,
    missedFramePct120Hz: Number(((missedFrames120Hz / Math.max(1, totalDispatched)) * 100).toFixed(1)),
  };
}

async function main() {
  assert.ok(fs.existsSync(path.join(webDir, "besprited.wasm")), `Missing besprited.wasm in ${webDir}`);
  assert.ok(fs.existsSync(fixtureSource), `Missing fixture ${fixtureSource}`);

  const scratchSaveDir = fs.mkdtempSync(path.join(process.env.TMPDIR || process.cwd(), "ink-bench-"));
  const shared = process.env.BENCH_SHARED === "1";
  const scratchSaveTarget = path.join(scratchSaveDir, "bench-sink.aseprite");
  const initialBytes = fs.readFileSync(fixtureSource);

  // Use the managed host implementation when available. Retain the
  // direct transport for comparisons with older MCP checkouts.
  const uploader = path.resolve(extraModules, "../dist/checkpoint.js");
  const upload = !shared && fs.existsSync(uploader)
    ? require(uploader).createCheckpointUploader.toString()
    : null;
  const writerPath = path.resolve(extraModules, "../dist/checkpoint-writer.js");
  const writer = !shared && fs.existsSync(writerPath) ? new (require(writerPath).CheckpointWriter)() : null;
  let diskSavesCompleted = 0;

  const hostHtml = `<!doctype html>
<html><head><meta charset="utf-8"><style>*{margin:0}html,body,iframe{width:100%;height:100%;border:0;display:block;overflow:hidden}</style></head>
<body>
<iframe id="ed" src="/besprited.html"></iframe>
<script>
const iframe = document.getElementById("ed");
window.__saves = 0;
const upload = ${upload ? "(" + upload + ")()" : "null"};
if (!${shared}) iframe.onload = () => {
  const { port1, port2 } = new MessageChannel();
  window.__op = (body) => new Promise((resolve, reject) => {
    const id = crypto.randomUUID();
    const timer = setTimeout(() => reject(new Error("Timed out: " + body.action)), 45000);
    function receive({ data }) {
      if (!data || data.id !== id) return;
      clearTimeout(timer);
      port1.removeEventListener("message", receive);
      if (data.type === "operation-frame" || data.type === "operation-result" || data.type === "operation-binary") {
        resolve({ type: data.type, byteLength: data.bytes ? data.bytes.byteLength : 0, data: data.data });
      } else {
        reject(new Error(data.message || "Operation failed"));
      }
    }
    port1.addEventListener("message", receive);
    port1.postMessage({ type: "editor-operation", id, ...body });
  });
  port1.onmessage = async ({ data }) => {
    if (data.type === "ready") {
      const bytes = await fetch("/__fixture.aseprite").then(r => r.arrayBuffer());
      port1.postMessage({ type: "open", bytes }, [bytes]);
      window.__ready = true;
    } else if (data.type === "save" || data.type === "save-copy") {
      try {
        // Match the Playwright host's binary transport and retain the disk-write barrier.
        if (upload) await upload("benchmark", { id: data.id, kind: data.type, bytes: data.bytes });
        else {
          const response = await fetch("/__checkpoint", { method: "POST", body: new Blob([data.bytes]) });
          if (!response.ok) throw Error("Disk write failed");
        }
        window.__saves++;
        port1.postMessage({ type: "saved", id: data.id });
      } catch {
        port1.postMessage({ type: "save-failed", id: data.id });
      }
    }
  };
  iframe.contentWindow.postMessage({ type: "besprited:connect" }, location.origin, [port2]);
};
</script>
</body></html>`;

  const mime = {
    ".html": "text/html; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".wasm": "application/wasm",
    ".data": "application/octet-stream",
  };
  const server = http.createServer((req, res) => {
    res.setHeader("Cross-Origin-Opener-Policy", "same-origin");
    res.setHeader("Cross-Origin-Embedder-Policy", "require-corp");
    res.setHeader("Cache-Control", "no-store");
    if (req.url === "/") {
      res.setHeader("Content-Type", "text/html; charset=utf-8");
      res.end(hostHtml);
      return;
    }
    if (req.url === "/__fixture.aseprite") {
      res.setHeader("Content-Type", "application/octet-stream");
      res.end(initialBytes);
      return;
    }
    if (req.url === "/__checkpoint" && req.method === "POST") {
      if (upload && (req.headers["x-besprited-mount"] !== "benchmark" ||
          !["save", "save-copy"].includes(req.headers["x-besprited-kind"]))) {
        res.writeHead(403).end();
        return;
      }
      const chunks = [];
      req.on("data", (c) => chunks.push(c));
      req.on("end", () => {
        const buf = Buffer.concat(chunks);
        if (buf.length < 128 || buf.readUInt32LE(0) !== buf.length || buf.readUInt16LE(4) !== 0xa5e0) {
          res.writeHead(422).end();
          return;
        }
        const saved = () => {
          diskSavesCompleted++;
          res.end(JSON.stringify({ revision: diskSavesCompleted }));
        };
        if (writer) {
          writer.publish(scratchSaveTarget, buf, () => true, saved).catch(() => res.writeHead(500).end());
        } else {
          fs.writeFileSync(scratchSaveTarget, buf);
          saved();
        }
      });
      return;
    }
    const file = path.join(webDir, path.basename(req.url));
    if (!fs.existsSync(file)) {
      res.statusCode = 404;
      res.end();
      return;
    }
    res.setHeader("Content-Type", mime[path.extname(file)] || "application/octet-stream");
    fs.createReadStream(file).pipe(res);
  });

  await new Promise((r) => server.listen(0, "127.0.0.1", r));
  const port = server.address().port;

  let authority;
  const display = process.env.BENCH_DISPLAY === "1";
  const args = [
    "--disable-dev-shm-usage",
    `--force-device-scale-factor=${TARGET_DPR}`,
    `--window-size=${TARGET_CSS_W + 40},${TARGET_CSS_H + 120}`,
    ...(display ? [] : ["--disable-frame-rate-limit", "--disable-gpu-vsync"]),
    "--disable-renderer-backgrounding",
    "--disable-background-timer-throttling",
  ];
  const glBackend = process.env.BENCH_GL || (useHardwareGl ? "vulkan" : "swiftshader");
  if (glBackend === "swiftshader") {
    args.push("--enable-unsafe-swiftshader", "--use-gl=angle", "--use-angle=swiftshader");
  } else if (glBackend === "vulkan") {
    args.push(
      "--use-gl=angle",
      "--use-angle=vulkan",
      "--enable-features=Vulkan",
      "--enable-gpu-rasterization",
      "--ignore-gpu-blocklist"
    );
  } else {
    args.push("--enable-gpu-rasterization", "--ignore-gpu-blocklist");
  }

  const browser = await chromium.launch({
    headless: false,
    ...(chromeExecutable ? { executablePath: chromeExecutable } : {}),
    args,
  });

  try {
    const context = await browser.newContext({ viewport: null });
    await context.addInitScript((sampleInk) => {
      if (window === window.top) return;
      const trace = {
        active: false,
        mode: "cursor", // "cursor" | "ink"
        nextPresentId: 1,
        pendingRects: [],
        webglPresents: [],
        overlayCommits: [],
        inputs: [],
        glRenderer: "unknown",
      };
      window.__benchTrace = trace;

      // Capture a horizontal strip from each draw on the GPU. Read the
      // strips together after release so the probe never waits per input.
      const capacity = 512;
      let probe;
      function sampleRow(gl) {
        const width = 2048;
        const previous = gl.getParameter(gl.TEXTURE_BINDING_2D);
        if (!probe) {
          const texture = gl.createTexture();
          gl.bindTexture(gl.TEXTURE_2D, texture);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
          gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, width, capacity, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
          probe = { gl, texture, width, count: 0 };
        }
        gl.bindTexture(gl.TEXTURE_2D, probe.texture);
        if (probe.count < capacity)
          gl.copyTexSubImage2D(gl.TEXTURE_2D, 0, 0, probe.count, trace.press.x,
            gl.drawingBufferHeight - 1 - trace.press.y, width, 1);
        gl.bindTexture(gl.TEXTURE_2D, previous);
        return probe.count++;
      }
      trace.readInk = () => {
        if (!probe || !probe.count || probe.count > capacity) throw Error("Invalid ink probe row count");
        const { gl, texture, width, count } = probe;
        const previous = gl.getParameter(gl.FRAMEBUFFER_BINDING);
        const target = gl.createFramebuffer();
        gl.bindFramebuffer(gl.FRAMEBUFFER, target);
        gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, texture, 0);
        const bytes = new Uint8Array(count * width * 4);
        gl.readPixels(0, 0, width, count, gl.RGBA, gl.UNSIGNED_BYTE, bytes);
        gl.bindFramebuffer(gl.FRAMEBUFFER, previous);
        gl.deleteFramebuffer(target);
        if (gl.getError() !== gl.NO_ERROR) throw Error("Ink probe read failed");
        // White pencil on a solid peach layer. Verify both ends of the
        // transition so an unchanged pixel cannot count as a fast draw.
        return trace.inputs.map(input => {
          const x = Math.round(input.surfX - trace.press.x);
          if (x < 0 || x >= width || input.surfY !== trace.press.y)
            throw Error("Stroke left the sampled strip");
          const index = x * 4;
          if (![250, 221, 175, 255].every((v, i) => bytes[index + i] === v))
            throw Error("Expected an unpainted calibration layer before motion");
          let first = null;
          for (let row = 1; row < count; ++row) {
            const offset = index + row * width * 4;
            const white = bytes[offset] === 255 && bytes[offset + 1] === 255 &&
              bytes[offset + 2] === 255 && bytes[offset + 3] === 255;
            if (white && first === null) first = row;
            if (!white && first !== null) throw Error("Painted pixel disappeared during drag");
          }
          if (first === null) throw Error("Expected visible white ink at each requested position");
          return first;
        });
      };

      // A slow first dab can fall completely inside the 60 ms settling
      // interval before movement starts. Track its first covering draw separately.
      window.addEventListener("pointerdown", (event) => {
        const canvas = document.getElementById("canvas");
        if (!canvas || event.button !== 0 || event.pointerType !== "mouse") return;
        const bounds = canvas.getBoundingClientRect();
        if (probe) probe.count = 0;
        trace.press = {
          start: event.timeStamp,
          x: (event.clientX - bounds.left) * canvas.width / bounds.width,
          y: (event.clientY - bounds.top) * canvas.height / bounds.height,
          drawMs: null,
          uploaded: false,
        };
      }, { capture: true, passive: true });

      // Hook for main-thread hardware/overlay cursor commits (when present)
      window.__recordCursorOverlayCommit = (surfX, surfY) => {
        if (!trace.active) return;
        trace.overlayCommits.push({
          id: `ov-${trace.overlayCommits.length + 1}`,
          t: performance.now(),
          surfX,
          surfY,
        });
      };

      // Start at the first browser delivery, before the input pump. A
      // compositor-paced pointermove may arrive after the raw sample drew.
      trace.inputEvents = ["pointermove"];
      if ("onpointerrawupdate" in window) trace.inputEvents.push("pointerrawupdate");
      trace.seen = new Set();
      const recordInput = (e) => {
        if (!trace.active || e.pointerType !== "mouse") return;
        const samples = e.getCoalescedEvents?.();
        const now = performance.now();
        const canvas = document.getElementById("canvas");
        const r = canvas ? canvas.getBoundingClientRect() : { left: 0, top: 0, width: 1, height: 1 };
        const sx = (canvas?.width || r.width) / (r.width || 1);
        const sy = (canvas?.height || r.height) / (r.height || 1);
        for (const sample of (samples?.length ? samples : [e])) {
          const x = sample.clientX - r.left;
          const y = sample.clientY - r.top;
          const key = [sample.timeStamp, sample.pointerId, x, y].join(":");
          if (trace.seen.has(key)) continue;
          trace.seen.add(key);
          trace.inputs.push({
            seq: trace.inputs.length + 1,
            t: now,
            stamp: sample.timeStamp,
            buttons: e.buttons,
            x,
            y,
            surfX: x * sx,
            surfY: y * sy,
            webglIdxBefore: trace.webglPresents.length,
            overlayIdxBefore: trace.overlayCommits.length,
          });
        }
      };
      for (const type of trace.inputEvents)
        window.addEventListener(type, recordInput, { capture: true, passive: true });

      for (const Proto of [window.WebGLRenderingContext?.prototype, window.WebGL2RenderingContext?.prototype]) {
        if (!Proto) continue;
        const origSub = Proto.texSubImage2D;
        if (typeof origSub === "function") {
          Proto.texSubImage2D = function (...subArgs) {
            if (trace.glRenderer === "unknown") {
              try {
                const dbg = this.getExtension("WEBGL_debug_renderer_info");
                trace.glRenderer = dbg
                  ? this.getParameter(dbg.UNMASKED_RENDERER_WEBGL)
                  : this.getParameter(this.RENDERER);
              } catch {}
            }
            if ((!trace.active && trace.press?.drawMs !== null) || subArgs.length < 7 ||
                typeof subArgs[2] !== "number" || typeof subArgs[4] !== "number")
              return origSub.apply(this, subArgs);
            const [, , x, y, w, h] = subArgs;
            const start = performance.now();
            const result = origSub.apply(this, subArgs);
            const durationMs = performance.now() - start;
            const press = trace.press;
            if (press?.drawMs === null && press.x >= x && press.x < x + w && press.y >= y && press.y < y + h)
              press.uploaded = true;
            if (trace.active) trace.pendingRects.push({ x, y, w, h, durationMs });
            return result;
          };
        }
        for (const drawFn of ["drawArrays", "drawElements"]) {
          const origDraw = Proto[drawFn];
          if (typeof origDraw === "function") {
            Proto[drawFn] = function (...drawArgs) {
              const ret = origDraw.apply(this, drawArgs);
              if (trace.press?.uploaded && trace.press.drawMs === null)
                trace.press.drawMs = performance.now() - trace.press.start;
              const time = performance.now();
              const row = sampleInk && trace.press && (!trace.active || trace.mode === "ink") &&
                !this.getParameter(this.FRAMEBUFFER_BINDING) ? sampleRow(this) : undefined;
              if (trace.active && (trace.pendingRects.length > 0 || row !== undefined)) {
                trace.webglPresents.push({
                  id: `gl-${trace.nextPresentId++}`,
                  t: time, row,
                  rects: trace.pendingRects.splice(0, trace.pendingRects.length),
                });
              }
              return ret;
            };
          }
        }
      }
    }, sampleInk);

    const page = await context.newPage();
    page.on("pageerror", (err) => console.error("[pageerror]", err.message));
    page.on("console", (msg) => {
      if (msg.type() === "error" || msg.text().includes("[workshop-cpp]")) {
        console.error("[browser]", msg.text());
      }
    });
    const cdp = await context.newCDPSession(page);

    // Adjust outer Chrome window bounds until inner viewport is exact 2502x1321 CSS -> 5004x2642 physical!
    console.error("[bench] navigating...");
    const origin = "http://127.0.0.1:" + port;
    if (shared) authority = await require("./shared_benchmark.cjs").start(scratchSaveDir, initialBytes, origin);
    await page.goto(origin + "/", { waitUntil: shared ? "load" : "domcontentloaded" });
    if (shared) await authority.attach(page);
    await page.waitForFunction(() => window.__ready === true, null, { timeout: 30000 });
    console.error("[bench] ready! sizing window...");

    const { windowId } = await cdp.send("Browser.getWindowForTarget");
    let winW = TARGET_CSS_W;
    let winH = TARGET_CSS_H + 90;
    for (let attempt = 0; attempt < 4; attempt++) {
      await cdp.send("Browser.setWindowBounds", {
        windowId,
        bounds: { left: 0, top: 0, width: winW, height: winH, windowState: "normal" },
      });
      await page.waitForTimeout(250);
      const inner = await page.evaluate(() => ({ w: window.innerWidth, h: window.innerHeight }));
      const dw = TARGET_CSS_W - inner.w;
      const dh = TARGET_CSS_H - inner.h;
      if (dw === 0 && dh === 0) break;
      winW += dw;
      winH += dh;
    }

    const refresh = display ? await require("./shared_benchmark.cjs").measureDisplay(page) : null;
    const edFrame = page.frames().find((f) => f !== page.mainFrame());
    assert.ok(edFrame, "Missing Besprited iframe");

    // Wait for document open & pick an editable grouped layer in Riviera r47
    let layerList = null;
    for (let i = 0; i < 80; i++) {
      try {
        const res = await page.evaluate(() => window.__op({ action: "list-layers" }));
        layerList = res.data;
        break;
      } catch {
        await page.waitForTimeout(100);
      }
    }
    assert.ok(layerList && Array.isArray(layerList.layers), "Failed to list layers");
    const targetPaintLayer = sampleInk ? layerList.layers.find(l => l.name === "Ink calibration") :
      layerList.layers.find(
        (l) => l.kind === "image" && l.effectiveVisible && l.effectiveEditable && l.path.includes("/")
      ) ||
      layerList.layers.find((l) => l.kind === "image" && l.effectiveVisible && l.effectiveEditable);
    assert.ok(targetPaintLayer, "No editable visible image layer found");

    await page.evaluate((lp) =>
      window.__op({
        action: "set-layer-visibility",
        layerPath: lp,
        select: true,
      }),
      targetPaintLayer.path
    );
    await edFrame.locator("#canvas").click({ position: { x: 1250, y: 660 } });
    await page.keyboard.press("KeyB"); // Pencil tool
    await page.keyboard.press("Digit3"); // 400% sprite zoom (5120x2880 physical -> fills full 5004x2642 5K editor!)
    await page.waitForTimeout(250);

    const canvasMetrics = await edFrame.evaluate(() => {
      const c = document.getElementById("canvas");
      const r = c.getBoundingClientRect();
      return {
        dpr: window.devicePixelRatio,
        cssWidth: r.width,
        cssHeight: r.height,
        backingWidth: c.width,
        backingHeight: c.height,
      };
    });

    if (sampleInk) {
      assert.equal(canvasMetrics.backingWidth, TARGET_BACKING_W);
      assert.equal(canvasMetrics.backingHeight, TARGET_BACKING_H);
      assert.equal(canvasMetrics.dpr, TARGET_DPR);
    }

    async function runPhase({ mode, withMcpLoad, steps = 120 }) {
      // Position pointer at start of path before activating trace
      const startX = 920;
      const startY = 480;
      await cdp.send("Input.dispatchMouseEvent", {
        type: "mouseMoved",
        x: startX,
        y: startY,
        button: "none",
        buttons: 0,
        pointerType: "mouse",
      });
      if (mode === "ink") {
        if (shared) await page.evaluate(() => (window.preStroke = session.editor.getRevision()));
        await page.evaluate(() =>
          window.__op({ action: "inspect-document", query: { mode: "snapshot-save", name: "bench-ink-pre" } })
        );
        await cdp.send("Input.dispatchMouseEvent", {
          type: "mousePressed",
          x: startX,
          y: startY,
          button: "left",
          buttons: 1,
          clickCount: 1,
          pointerType: "mouse",
        });
      }
      await page.waitForTimeout(60);

      await edFrame.evaluate((m) => {
        const t = window.__benchTrace;
        t.mode = m;
        t.pendingRects.length = 0;
        t.webglPresents.length = 0;
        t.overlayCommits.length = 0;
        t.inputs.length = 0;
        t.seen.clear();
        t.active = true;
      }, mode);

      let stopMcp = false;
      let mcpCaptures = 0;
      let mcpRegionCrops = 0;
      let mcpSaves = 0;
      let mcpFailure;
      const mcpWorker = withMcpLoad
        ? (async () => {
            let iter = 0;
            while (!stopMcp) {
              try {
                const execute = (body) =>
                  shared ? authority.execute(body) : page.evaluate((op) => window.__op(op), body);
                if (iter % 3 === 0) {
                  await execute({
                    action: "inspect-document",
                    query: { mode: "composite", x: 635, y: 431, width: 132, height: 82 },
                  });
                  mcpRegionCrops++;
                } else if (iter % 3 === 1) {
                  await execute({ action: "save" });
                  mcpSaves++;
                } else {
                  await execute({ action: "capture" });
                  mcpCaptures++;
                }
                iter++;
              } catch (e) {
                mcpFailure = e;
                return;
              }
            }
          })()
        : Promise.resolve();

      // Dispatch 120 Hz pointer stream (8.333 ms per step), moving >= 4 CSS px (8 physical px) per step
      // so EVERY step crosses onto a new sprite pixel!
      const t0 = performance.now();
      // Waiting for a CDP acknowledgment per sample throttles dispatch to
      // the compositor. Account for any moves coalesced before browser delivery.
      const pending = [];
      const dispatchTimes = [];
      const positions = new Map();
      let dispatchError;
      let lastX = startX;
      let lastY = startY;
      for (let i = 1; i <= steps; i++) {
        const targetElapsed = i * FRAME_BUDGET_120HZ_MS;
        const row = Math.floor((i - 1) / 40);
        const col = (i - 1) % 40;
        // The button is already down at (startX, startY). Split the first
        // segment at its midpoint so all 120 samples request a real move.
        const straight = sampleInk && mode === "ink";
        const x = straight ? startX + i * 8 : startX + (i === 1 ? 7 : col * 14);
        const y = straight ? startY : startY + (i === 1 ? 2 : row * 18 + (col % 3) * 4);
        assert.ok(x !== lastX || y !== lastY, "Stationary benchmark input");
        positions.set(x + "," + y, i);
        lastX = x;
        lastY = y;

        dispatchTimes.push(performance.now());
        pending.push(
          cdp.send("Input.dispatchMouseEvent", {
            type: "mouseMoved",
            x,
            y,
            button: mode === "ink" ? "left" : "none",
            buttons: mode === "ink" ? 1 : 0,
            pointerType: "mouse",
          }).catch((error) => {
            dispatchError = error;
          })
        );

        const now = performance.now() - t0;
        const waitMs = targetElapsed - now;
        if (waitMs > 1) {
          await new Promise((r) => setTimeout(r, waitMs));
        }
      }

      const dispatchMs = Number((performance.now() - t0).toFixed(2));
      await Promise.all(pending);
      // Allow trailing frames to settle before stopping trace
      await page.waitForTimeout(160);
      stopMcp = true;
      await mcpWorker;
      if (dispatchError) throw dispatchError;
      if (mcpFailure) throw mcpFailure;
      if (withMcpLoad) assert.ok(mcpRegionCrops && mcpCaptures && mcpSaves, "Incomplete MCP workload");

      const releaseTime = await edFrame.evaluate(() => performance.now());
      if (mode === "ink") {
        await cdp.send("Input.dispatchMouseEvent", {
          type: "mouseReleased",
          x: lastX,
          y: lastY,
          button: "left",
          buttons: 0,
          clickCount: 1,
          pointerType: "mouse",
        });
        if (shared)
          await page.waitForFunction(
            () => window.failures.length || session.editor.getRevision() > window.preStroke,
            null,
            { timeout: 5000 }
          );
        await page.waitForTimeout(80);
      }

      const raw = await edFrame.evaluate((sampleInk) => {
        const t = window.__benchTrace;
        t.active = false;
        const press = t.press;
        const inkRows = sampleInk && t.mode === "ink" ? t.readInk() : null;
        t.press = null;
        return {
          inkRows,
          glRenderer: t.glRenderer,
          inputEvents: t.inputEvents,
          pressMs: press?.drawMs,
          pressBeforeMotion: press?.drawMs != null && press.start + press.drawMs < t.inputs[0]?.stamp,
          inputs: t.inputs,
          webglPresents: t.webglPresents,
          overlayCommits: t.overlayCommits,
        };
      }, sampleInk);

      // Missing samples still count against the deadline. An unrelated
      // move, duplicate or reordered input invalidates the entire trial.
      let previous = 0;
      for (const sample of raw.inputs) {
        const index = positions.get(sample.x + "," + sample.y);
        assert.ok(index > previous && sample.buttons === (mode === "ink" ? 1 : 0),
          "Unexpected pointer input during " + mode + " at " + sample.x + "," + sample.y);
        previous = index;
      }
      let inkChangedPixels = 0;
      let snapshotCompareMs;
      if (mode === "ink") {
        const comparisonStarted = performance.now();
        const cmp = await page.evaluate(() =>
          window.__op({
            action: "inspect-document",
            query: { mode: "snapshot-compare", name: "bench-ink-pre", x: 0, y: 0, width: 1, height: 1 },
          })
        );
        snapshotCompareMs = Number((performance.now() - comparisonStarted).toFixed(2));
        inkChangedPixels = cmp.data?.perLayerChanges?.reduce((s, l) => s + l.changedPixels, 0) || 0;
        assert.ok(inkChangedPixels > 20, `Expected freehand stroke to paint >20 sprite pixels, got ${inkChangedPixels}`);
        // Revert painted benchmark stroke cleanly via MCP undo (without saving) or Ctrl+Z
        await page.keyboard.down("Control");
        await page.keyboard.press("KeyZ");
        await page.keyboard.up("Control");
        if (shared)
          await page.waitForFunction(
            () => window.failures.length || session.editor.getRevision() >= window.preStroke + 2,
            null,
            { timeout: 5000 }
          );
        await page.waitForTimeout(100);
        if (shared) assert.deepEqual(await page.evaluate(() => window.failures), []);
      }

      // Match each input sample to the FIRST visible output covering (surfX, surfY)
      const webglMatched = [];
      const visibleCursorMatched = [];
      const fromEvent = [];
      const delivery = [];

      for (const inp of raw.inputs) {
        const delay = Math.max(0, inp.t - inp.stamp);
        delivery.push(delay);
        // In calibration mode require the first actual color transition.
        // For the original zigzag workload use upload coverage as a proxy.
        let glHit = null;
        for (let pi = inp.webglIdxBefore; pi < raw.webglPresents.length; pi++) {
          const p = raw.webglPresents[pi];
          if (p.t < inp.t) continue;
          const covers = raw.inkRows ? p.row === raw.inkRows[inp.seq - 1] : p.rects.some(
            (r) =>
              inp.surfX >= r.x - 36 &&
              inp.surfX <= r.x + r.w + 36 &&
              inp.surfY >= r.y - 36 &&
              inp.surfY <= r.y + r.h + 36
          );
          if (covers) {
            glHit = { latencyMs: p.t - inp.t, presentId: p.id };
            break;
          }
        }
        if (glHit) webglMatched.push(glHit);

        // 2. For cursor mode: check main-thread overlay cursor commit if present, else WebGL cursor present
        let hit = glHit;
        if (mode === "cursor") {
          let ovHit = null;
          for (let oi = inp.overlayIdxBefore; oi < raw.overlayCommits.length; oi++) {
            const ov = raw.overlayCommits[oi];
            if (ov.t >= inp.t - 0.05 && Math.hypot(ov.surfX - inp.surfX, ov.surfY - inp.surfY) <= 6) {
              ovHit = { latencyMs: Math.max(0, ov.t - inp.t), presentId: ov.id };
              break;
            }
          }
          hit = ovHit || glHit;
          if (hit) visibleCursorMatched.push(hit);
        }
        if (hit) fromEvent.push({ latencyMs: delay + hit.latencyMs, presentId: hit.presentId });
      }

      // Exclude the release repaint from transfer costs during the drag.
      const uploads = raw.webglPresents.filter(p => p.t <= releaseTime).flatMap(p => p.rects);
      const uploadTimes = uploads.map(r => r.durationMs).sort((a, b) => a - b);
      delivery.sort((a, b) => a - b);
      // Separate host scheduling jitter from browser delivery and rendering.
      // Keep every sample in the latency and deadline counts, including bursts.
      function gaps(times) {
        const intervals = times.slice(1).map((t, i) => t - times[i]).sort((a, b) => a - b);
        return {
          minMs: percentile(intervals, 0),
          medianMs: percentile(intervals, 50),
          maxMs: percentile(intervals, 100),
          belowHalfFrame: intervals.filter(t => t < FRAME_BUDGET_120HZ_MS / 2).length,
        };
      }
      return {
        glRenderer: raw.glRenderer,
        dispatchGaps: gaps(dispatchTimes),
        eventGaps: gaps(raw.inputs.map(input => input.stamp)),
        deliveryGaps: gaps(raw.inputs.map(input => input.t)),
        browserDelivery: {
          p50Ms: percentile(delivery, 50),
          p95Ms: percentile(delivery, 95),
          p99Ms: percentile(delivery, 99),
          maxMs: percentile(delivery, 100),
        },
        eventToDraw: summarizeLatency(fromEvent, Math.max(steps, raw.inputs.length)),
        dispatchMs,
        inputEvents: raw.inputEvents,
        pointerEvents: raw.inputs.length,
        drawsWithUploads: raw.webglPresents.length,
        textureUploads: {
          calls: uploads.length,
          pixels: uploads.reduce((sum, r) => sum + r.w * r.h, 0),
          p95Ms: percentile(uploadTimes, 95),
          maxMs: percentile(uploadTimes, 100),
        },
        mcpOpsDuringPhase: { regionCrops: mcpRegionCrops, viewportCaptures: mcpCaptures, saves: mcpSaves },
        ...(mode === "cursor"
          ? {
              visibleCursor: summarizeLatency(visibleCursorMatched, Math.max(steps, raw.inputs.length)),
              webglBrushPreview: summarizeLatency(webglMatched, Math.max(steps, raw.inputs.length)),
            }
          : {
              pressToCoveringDrawMs: raw.pressMs == null ? null : Number(raw.pressMs.toFixed(2)),
              pressBeforeMotion: raw.pressBeforeMotion,
              snapshotCompareMs,
              inkChangedSpritePixels: inkChangedPixels,
              inkProbe: raw.inkRows ? "rgba-transition" : "covering-upload",
              visibleInk: summarizeLatency(webglMatched, Math.max(steps, raw.inputs.length)),
            }),
      };
    }

    console.error("[bench] running cursorIdle...");
    const cursorIdle = await runPhase({ mode: "cursor", withMcpLoad: false });
    console.error("[bench] cursorIdle done:", JSON.stringify(cursorIdle.visibleCursor));
    console.error("[bench] running cursorUnderMcpLoad...");
    const cursorUnderMcpLoad = await runPhase({ mode: "cursor", withMcpLoad: true });
    console.error("[bench] cursorUnderMcpLoad done:", JSON.stringify(cursorUnderMcpLoad.visibleCursor));
    console.error("[bench] running inkIdle...");
    const inkIdle = await runPhase({ mode: "ink", withMcpLoad: false });
    console.error("[bench] inkIdle done:", JSON.stringify(inkIdle.visibleInk));
    console.error("[bench] running inkUnderMcpLoad...");
    const inkUnderMcpLoad = await runPhase({ mode: "ink", withMcpLoad: true });
    console.error("[bench] inkUnderMcpLoad done:", JSON.stringify(inkUnderMcpLoad.visibleInk));

    // Repeated strokes expose delayed redraws after undo. Keep the first
    // pair in the original report fields for existing consumers.
    const pairs = Number(process.env.BENCH_INK_PAIRS ?? 1);
    assert.ok(Number.isInteger(pairs) && pairs >= 1 && pairs <= 100, "Expected 1–100 ink pairs");
    const additionalInkPairs = [];
    for (let i = 1; i < pairs; i++) {
      additionalInkPairs.push({
        inkIdle: await runPhase({ mode: "ink", withMcpLoad: false }),
        inkUnderMcpLoad: await runPhase({ mode: "ink", withMcpLoad: true }),
      });
    }

    const report = {
      timestamp: new Date().toISOString(),
      fixture: path.basename(fixtureSource),
      targetRefreshHz: 120,
      frameBudgetMs: Number(FRAME_BUDGET_120HZ_MS.toFixed(2)),
      canvasMetrics,
      refresh: await require("./shared_benchmark.cjs").checkRefresh(page, refresh),
      glRenderer: cursorIdle.glRenderer || inkIdle.glRenderer,
      transport: shared ? "network" : "in-process",
      checkpointTransport: shared ? "authority" : upload ? "managed" : "direct",
      checkpointWriter: shared ? "authority" : writer ? "staged" : "sync",
      diskSavesCompleted: shared ? undefined : diskSavesCompleted,
      cursorIdle,
      cursorUnderMcpLoad,
      inkIdle,
      inkUnderMcpLoad,
      additionalInkPairs,
    };

    if (outJsonPath) {
      fs.mkdirSync(path.dirname(outJsonPath), { recursive: true });
      fs.writeFileSync(outJsonPath, JSON.stringify(report, null, 2));
    }
    console.log(JSON.stringify(report, null, 2));
  } finally {
    await authority?.close();
    await browser.close();
    server.close();
    await writer?.drain();
    fs.rmSync(scratchSaveDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
