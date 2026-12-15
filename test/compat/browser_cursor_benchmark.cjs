#!/usr/bin/env node
"use strict";

// Measures real Chromium OS-input -> WebGL-rendered-cursor latency and VSync
// trailing cursor distance in headed Chrome on a 66-layer 1280x720 Riviera copy,
// both idle and under concurrent MCP capture/save load.

const assert = require("node:assert/strict");
const fs = require("node:fs");
const http = require("node:http");
const path = require("node:path");

const extraModules = path.resolve(__dirname, "../../../besprited-mcp/node_modules");
if (fs.existsSync(extraModules) && !module.paths.includes(extraModules)) {
  module.paths.push(extraModules);
}

const { chromium } = require("playwright-core");

const webDir = path.resolve(
  process.argv[2] || path.resolve(__dirname, "../../../.build-cache/build/web/bin")
);
const fixtureSource = path.resolve(
  process.argv[3] ||
    path.resolve(__dirname, "../../../scratch/riviera-group-test/riviera-37-copy.aseprite")
);
const headed = !process.argv.includes("--headless");
const chromeExecutable =
  process.env.CHROMIUM || (fs.existsSync("/usr/bin/google-chrome") ? "/usr/bin/google-chrome" : undefined);

function percentile(sorted, p) {
  if (!sorted.length) return 0;
  const idx = Math.min(sorted.length - 1, Math.max(0, Math.floor((p / 100) * sorted.length)));
  return Number(sorted[idx].toFixed(2));
}

function summarize(values) {
  const sorted = [...values].sort((a, b) => a - b);
  const mean = sorted.length ? sorted.reduce((a, b) => a + b, 0) / sorted.length : 0;
  return {
    count: sorted.length,
    min: sorted.length ? Number(sorted[0].toFixed(2)) : 0,
    p50: percentile(sorted, 50),
    p95: percentile(sorted, 95),
    max: sorted.length ? Number(sorted[sorted.length - 1].toFixed(2)) : 0,
    mean: Number(mean.toFixed(2)),
  };
}

async function main() {
  assert.ok(fs.existsSync(path.join(webDir, "besprited.wasm")), `Missing besprited.wasm in ${webDir}`);
  assert.ok(fs.existsSync(fixtureSource), `Missing fixture ${fixtureSource}`);

  const initialBytes = fs.readFileSync(fixtureSource);

  const hostHtml = `<!doctype html>
<html><head><meta charset="utf-8"><style>*{margin:0}html,body,iframe{width:100%;height:100%;border:0;display:block;overflow:hidden}</style></head>
<body>
<iframe id="ed" src="/besprited.html"></iframe>
<script>
const iframe = document.getElementById("ed");
window.__saves = 0;
iframe.onload = () => {
  const { port1, port2 } = new MessageChannel();
  window.__op = (body) => new Promise((resolve, reject) => {
    const id = crypto.randomUUID();
    const timer = setTimeout(() => reject(new Error("Timed out: " + body.action)), 30000);
    function receive({ data }) {
      if (!data || data.id !== id) return;
      clearTimeout(timer);
      port1.removeEventListener("message", receive);
      if (data.type === "operation-frame" || data.type === "operation-result") {
        resolve({ type: data.type, byteLength: data.bytes ? data.bytes.byteLength : 0, data: data.data });
      } else {
        reject(new Error(data.message || "Operation failed"));
      }
    }
    port1.addEventListener("message", receive);
    port1.postMessage({ type: "editor-operation", id, ...body });
  });
  port1.onmessage = ({ data }) => {
    if (data.type === "ready") {
      fetch("/__fixture.aseprite").then(r => r.arrayBuffer()).then(bytes => {
        port1.postMessage({ type: "open", bytes }, [bytes]);
        window.__ready = true;
      });
    } else if (data.type === "save" || data.type === "save-copy") {
      window.__saves++;
      port1.postMessage({ type: "saved", id: data.id });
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

  const args = [
    "--disable-dev-shm-usage",
    "--enable-unsafe-swiftshader",
    "--use-gl=angle",
    "--use-angle=swiftshader",
  ];
  if (headed) {
    args.push("--window-size=1600,1000");
  }

  const browser = await chromium.launch({
    headless: !headed,
    ...(chromeExecutable ? { executablePath: chromeExecutable } : {}),
    args,
  });

  try {
    const context = await browser.newContext(
      headed ? { viewport: null } : { viewport: { width: 1600, height: 1000 } }
    );
    await context.addInitScript(() => {
      if (window === window.top) return;
      const trace = {
        rafSeq: 0,
        pendingRects: [],
        presents: [],
        inputs: [],
        vsyncLagsPx: [],
        observing: false,
      };
      window.__cursorTrace = trace;
      const tickRaf = () => {
        trace.rafSeq++;
        if (trace.observing && trace.inputs.length > 0) {
          const canvas = document.getElementById("canvas");
          const rect = canvas ? canvas.getBoundingClientRect() : { width: 1, height: 1 };
          const sx = (canvas?.width || rect.width) / (rect.width || 1);
          const sy = (canvas?.height || rect.height) / (rect.height || 1);
          const latestInput = trace.inputs[trace.inputs.length - 1];
          let lastCursorCenter = null;
          for (let i = trace.presents.length - 1; i >= 0; i--) {
            const p = trace.presents[i];
            const cr = p.rects.find(
              (r) => r.w <= 320 && r.h <= 320 && r.y > 50 && r.y < (canvas?.height || 1000) - 45
            );
            if (cr) {
              lastCursorCenter = {
                x: (cr.x + cr.w * 0.5) / sx,
                y: (cr.y + cr.h * 0.5) / sy,
              };
              break;
            }
          }
          if (lastCursorCenter) {
            trace.vsyncLagsPx.push(
              Math.hypot(latestInput.x - lastCursorCenter.x, latestInput.y - lastCursorCenter.y)
            );
          }
        }
        requestAnimationFrame(tickRaf);
      };
      requestAnimationFrame(tickRaf);

      window.addEventListener(
        "pointermove",
        (e) => {
          if (!trace.observing || e.pointerType !== "mouse") return;
          const canvas = document.getElementById("canvas");
          const r = canvas ? canvas.getBoundingClientRect() : { left: 0, top: 0, width: 1, height: 1 };
          const sx = (canvas?.width || r.width) / (r.width || 1);
          const sy = (canvas?.height || r.height) / (r.height || 1);
          const x = e.clientX - r.left;
          const y = e.clientY - r.top;
          trace.inputs.push({
            t: performance.now(),
            rafSeq: trace.rafSeq,
            presentIdxBefore: trace.presents.length,
            x,
            y,
            surfX: x * sx,
            surfY: y * sy,
          });
        },
        { capture: true, passive: true }
      );

      for (const Proto of [window.WebGLRenderingContext?.prototype, window.WebGL2RenderingContext?.prototype]) {
        if (!Proto) continue;
        const origSub = Proto.texSubImage2D;
        if (typeof origSub === "function") {
          Proto.texSubImage2D = function (...subArgs) {
            if (subArgs.length >= 7 && typeof subArgs[2] === "number" && typeof subArgs[4] === "number") {
              trace.pendingRects.push({
                x: subArgs[2],
                y: subArgs[3],
                w: subArgs[4],
                h: subArgs[5],
              });
            }
            return origSub.apply(this, subArgs);
          };
        }
        for (const drawFn of ["drawArrays", "drawElements"]) {
          const origDraw = Proto[drawFn];
          if (typeof origDraw === "function") {
            Proto[drawFn] = function (...drawArgs) {
              const ret = origDraw.apply(this, drawArgs);
              if (trace.pendingRects.length > 0) {
                trace.presents.push({
                  t: performance.now(),
                  rafSeq: trace.rafSeq,
                  rects: trace.pendingRects.splice(0, trace.pendingRects.length),
                });
              }
              return ret;
            };
          }
        }
      }
    });

    const page = await context.newPage();
    await page.goto(`http://127.0.0.1:${port}/`, { waitUntil: "domcontentloaded" });
    await page.waitForFunction(() => window.__ready === true, null, { timeout: 25000 });

    const edFrame = page.frames().find((f) => f !== page.mainFrame());
    assert.ok(edFrame, "Missing Besprited iframe");

    for (let i = 0; i < 80; i++) {
      try {
        await page.evaluate(() => window.__op({ action: "capture" }));
        break;
      } catch {
        await page.waitForTimeout(100);
      }
    }
    await page.waitForTimeout(250);

    const box = await edFrame.locator("#canvas").boundingBox();
    assert.ok(box, "Missing #canvas boundingBox");
    const cdp = await context.newCDPSession(page);

    // Move onto canvas initially to establish focus & hover
    const startX = Math.round(box.x + box.width * 0.25);
    const endX = Math.round(box.x + box.width * 0.72);
    const midY = Math.round(box.y + box.height * 0.48);
    await cdp.send("Input.dispatchMouseEvent", { type: "mouseMoved", x: startX, y: midY });
    await page.waitForTimeout(100);

    const runCdpSweep = async (withMcpLoad) => {
      await edFrame.evaluate(() => {
        const tr = window.__cursorTrace;
        tr.presents.length = 0;
        tr.pendingRects.length = 0;
        tr.inputs.length = 0;
        tr.vsyncLagsPx.length = 0;
        tr.observing = true;
      });

      let loadRunning = withMcpLoad;
      let loadOps = 0;
      const loadLoop = withMcpLoad
        ? (async () => {
            while (loadRunning) {
              try {
                await page.evaluate(
                  (step) => window.__op({ action: step % 4 === 3 ? "save" : "capture" }),
                  loadOps
                );
                loadOps++;
              } catch {
                break;
              }
              await page.waitForTimeout(20);
            }
          })()
        : Promise.resolve();

      const steps = 120;
      for (let i = 0; i < steps; i++) {
        const frac = i / (steps - 1);
        const x = Math.round(startX + (endX - startX) * frac);
        const y = Math.round(midY + Math.sin(i * 0.22) * 40);
        await cdp.send("Input.dispatchMouseEvent", { type: "mouseMoved", x, y });
        await new Promise((r) => setTimeout(r, 4));
      }

      loadRunning = false;
      await loadLoop;
      await page.waitForTimeout(120);

      const raw = await edFrame.evaluate(() => {
        const tr = window.__cursorTrace;
        tr.observing = false;
        const latenciesMs = [];
        const frameLags = [];
        for (const inp of tr.inputs) {
          for (let j = inp.presentIdxBefore; j < tr.presents.length; j++) {
            const p = tr.presents[j];
            const hit = p.rects.some(
              (r) =>
                inp.surfX >= r.x - 5 &&
                inp.surfX <= r.x + r.w + 5 &&
                inp.surfY >= r.y - 5 &&
                inp.surfY <= r.y + r.h + 5
            );
            if (hit) {
              latenciesMs.push(Math.max(0, p.t - inp.t));
              frameLags.push(Math.max(0, p.rafSeq - inp.rafSeq));
              break;
            }
          }
        }
        return {
          inputsRecorded: tr.inputs.length,
          totalPresents: tr.presents.length,
          matched: latenciesMs.length,
          latenciesMs,
          frameLags,
          vsyncLagsPx: tr.vsyncLagsPx,
        };
      });

      return {
        loadOps,
        inputsRecorded: raw.inputsRecorded,
        matched: raw.matched,
        totalPresents: raw.totalPresents,
        pointerToPresentMs: summarize(raw.latenciesMs),
        frameLag: summarize(raw.frameLags),
        vsyncTrailingDistancePx: summarize(raw.vsyncLagsPx),
      };
    };

    const idle = await runCdpSweep(false);
    const underMcpLoad = await runCdpSweep(true);

    console.log(
      JSON.stringify(
        {
          webDir,
          fixture: path.basename(fixtureSource),
          mode: headed ? "headed" : "headless",
          canvasBox: box,
          idle,
          underMcpLoad,
        },
        null,
        2
      )
    );
  } finally {
    await browser.close();
    server.close();
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
