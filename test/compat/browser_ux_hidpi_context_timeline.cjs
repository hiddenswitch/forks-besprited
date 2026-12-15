#!/usr/bin/env node
"use strict";

/**
 * End-to-end headed HiDPI (2x DPR) browser verification for:
 *   1. Timeline visible by default on fresh profiles + explicit user override (Tab) persisted across reload via IndexedDB
 *   2. HiDPI cursor size, hotspot, and 1x1 pixel accuracy (#cursor-overlay crosshair, Eyedropper bitmap cursor, native CSS cursors on UI/splitters)
 *   3. Right-click & context menu integration across Canvas and UI:
 *      - Browser native contextmenu defaultPrevented === true
 *      - Right-button painting preserved (ColorBar right-click sets bgColor; canvas right-drag paints bgColor)
 *      - Timeline layer/group row + disclosure chevron right-click -> layer_popup
 *      - Timeline cel right-click -> cel_popup
 *      - Workspace document tab right-click -> document_tab_popup
 *      - Canvas selection stationary right-click -> selection_popup (Flip Horizontal), while right-drag subtracts selection
 */

const assert = require("node:assert/strict");
const fs = require("node:fs");
const http = require("node:http");
const path = require("node:path");
const zlib = require("node:zlib");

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
const chromeExecutable =
  process.env.CHROMIUM || (fs.existsSync("/usr/bin/google-chrome") ? "/usr/bin/google-chrome" : undefined);

function dword(v) {
  const b = Buffer.alloc(4);
  b.writeUInt32LE(v >>> 0, 0);
  return b;
}
function word(v) {
  const b = Buffer.alloc(2);
  b.writeUInt16LE(v & 0xffff, 0);
  return b;
}
function short(v) {
  const b = Buffer.alloc(2);
  b.writeInt16LE(v, 0);
  return b;
}
function aseString(str) {
  const s = Buffer.from(str, "utf8");
  return Buffer.concat([word(s.length), s]);
}
function makeChunk(type, payload) {
  return Buffer.concat([dword(payload.length + 6), word(type), payload]);
}
function makeLayerChunk({ flags = 3, layerType = 0, childLevel = 0, blendMode = 0, opacity = 255, name }) {
  return makeChunk(
    0x2004,
    Buffer.concat([
      word(flags),
      word(layerType),
      word(childLevel),
      word(0),
      word(0),
      word(blendMode),
      Buffer.from([opacity, 0, 0, 0]),
      aseString(name),
    ])
  );
}
function makeCelChunk({ layerIndex, x = 0, y = 0, width, height, rgba, opacity = 255 }) {
  const compressed = zlib.deflateSync(rgba);
  return makeChunk(
    0x2005,
    Buffer.concat([
      word(layerIndex),
      short(x),
      short(y),
      Buffer.from([opacity]),
      word(2),
      short(0),
      Buffer.alloc(5),
      word(width),
      word(height),
      compressed,
    ])
  );
}

function buildGroupedSingleFrameFixture() {
  const W = 64;
  const H = 64;
  const bg = Buffer.alloc(W * H * 4);
  for (let i = 0; i < W * H; i++) {
    bg[i * 4] = 40;
    bg[i * 4 + 1] = 44;
    bg[i * 4 + 2] = 52;
    bg[i * 4 + 3] = 255;
  }
  const art = Buffer.alloc(W * H * 4, 0);
  // Known marker at (10, 10) in bright green so we can locate exact screen coordinates if needed
  const mIdx = (10 * W + 10) * 4;
  art[mIdx] = 0;
  art[mIdx + 1] = 230;
  art[mIdx + 2] = 100;
  art[mIdx + 3] = 255;

  const chunks = [
    makeLayerChunk({ flags: 3, layerType: 0, childLevel: 0, name: "Base" }),
    makeLayerChunk({ flags: 3, layerType: 1, childLevel: 0, name: "Details" }),
    makeLayerChunk({ flags: 3, layerType: 0, childLevel: 1, name: "Ink" }),
    makeCelChunk({ layerIndex: 0, width: W, height: H, rgba: bg }),
    makeCelChunk({ layerIndex: 2, width: W, height: H, rgba: art }),
  ];

  const framePayload = Buffer.concat(chunks);
  const frameHeader = Buffer.alloc(16);
  frameHeader.writeUInt32LE(16 + framePayload.length, 0);
  frameHeader.writeUInt16LE(0xf1fa, 4);
  frameHeader.writeUInt16LE(chunks.length, 6);
  frameHeader.writeUInt16LE(100, 8);
  frameHeader.writeUInt32LE(chunks.length, 12);
  const frameBytes = Buffer.concat([frameHeader, framePayload]);

  const header = Buffer.alloc(128, 0);
  header.writeUInt32LE(128 + frameBytes.length, 0);
  header.writeUInt16LE(0xa5e0, 4);
  header.writeUInt16LE(1, 6); // single frame!
  header.writeUInt16LE(W, 8);
  header.writeUInt16LE(H, 10);
  header.writeUInt16LE(32, 12);
  header.writeUInt32LE(1, 14);
  header.writeUInt16LE(100, 18);
  header.writeUInt8(1, 32);
  header.writeUInt8(1, 33);
  return Buffer.concat([header, frameBytes]);
}

function decodePngRgba(pngBytes) {
  const buf = Buffer.from(pngBytes);
  let offset = 8;
  let width = 0;
  let height = 0;
  let colorType = 6;
  const idats = [];
  while (offset < buf.length) {
    const len = buf.readUInt32BE(offset);
    const type = buf.toString("ascii", offset + 4, offset + 8);
    const data = buf.subarray(offset + 8, offset + 8 + len);
    if (type === "IHDR") {
      width = data.readUInt32BE(0);
      height = data.readUInt32BE(4);
      colorType = data[9];
    } else if (type === "IDAT") {
      idats.push(data);
    } else if (type === "IEND") {
      break;
    }
    offset += 12 + len;
  }
  const bpp = colorType === 6 ? 4 : 3;
  const raw = zlib.inflateSync(Buffer.concat(idats));
  const stride = width * bpp;
  const rgba = Buffer.alloc(width * height * 4);
  let pos = 0;
  const prevRow = Buffer.alloc(stride);
  const curRow = Buffer.alloc(stride);
  for (let y = 0; y < height; y++) {
    const filter = raw[pos++];
    raw.copy(curRow, 0, pos, pos + stride);
    pos += stride;
    for (let i = 0; i < stride; i++) {
      const a = i >= bpp ? curRow[i - bpp] : 0;
      const b = prevRow[i];
      const c = i >= bpp ? prevRow[i - bpp] : 0;
      if (filter === 1) curRow[i] = (curRow[i] + a) & 0xff;
      else if (filter === 2) curRow[i] = (curRow[i] + b) & 0xff;
      else if (filter === 3) curRow[i] = (curRow[i] + ((a + b) >> 1)) & 0xff;
      else if (filter === 4) {
        const p = a + b - c;
        const pa = Math.abs(p - a);
        const pb = Math.abs(p - b);
        const pc = Math.abs(p - c);
        const pr = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
        curRow[i] = (curRow[i] + pr) & 0xff;
      }
    }
    curRow.copy(prevRow);
    for (let x = 0; x < width; x++) {
      const dst = (y * width + x) * 4;
      const src = x * bpp;
      rgba[dst] = curRow[src];
      rgba[dst + 1] = curRow[src + 1];
      rgba[dst + 2] = curRow[src + 2];
      rgba[dst + 3] = bpp === 4 ? curRow[src + 3] : 255;
    }
  }
  return { width, height, rgba };
}

function findColorCentroid(decoded, targetRgb, bounds) {
  let sx = 0;
  let sy = 0;
  let count = 0;
  const x0 = Math.max(0, bounds?.x0 ?? 0);
  const y0 = Math.max(0, bounds?.y0 ?? 0);
  const x1 = Math.min(decoded.width, bounds?.x1 ?? decoded.width);
  const y1 = Math.min(decoded.height, bounds?.y1 ?? decoded.height);
  for (let y = y0; y < y1; y++) {
    for (let x = x0; x < x1; x++) {
      const i = (y * decoded.width + x) * 4;
      if (
        Math.abs(decoded.rgba[i] - targetRgb[0]) <= 3 &&
        Math.abs(decoded.rgba[i + 1] - targetRgb[1]) <= 3 &&
        Math.abs(decoded.rgba[i + 2] - targetRgb[2]) <= 3
      ) {
        sx += x;
        sy += y;
        count++;
      }
    }
  }
  return count > 0 ? { x: sx / count, y: sy / count, count } : null;
}

function countDiffPixels(a, b, region) {
  assert.equal(a.width, b.width);
  assert.equal(a.height, b.height);
  let diff = 0;
  const x0 = Math.max(0, region?.x0 ?? 0);
  const y0 = Math.max(0, region?.y0 ?? 0);
  const x1 = Math.min(a.width, region?.x1 ?? a.width);
  const y1 = Math.min(a.height, region?.y1 ?? a.height);
  for (let y = y0; y < y1; y++) {
    for (let x = x0; x < x1; x++) {
      const i = (y * a.width + x) * 4;
      if (
        a.rgba[i] !== b.rgba[i] ||
        a.rgba[i + 1] !== b.rgba[i + 1] ||
        a.rgba[i + 2] !== b.rgba[i + 2]
      ) {
        diff++;
      }
    }
  }
  return diff;
}

async function main() {
  assert.ok(fs.existsSync(path.join(webDir, "besprited.wasm")), `Missing besprited.wasm in ${webDir}`);
  const fixtureBytes = buildGroupedSingleFrameFixture();

  const hostHtml = `<!doctype html>
<html><head><meta charset="utf-8"><style>*{margin:0}html,body,iframe{width:100%;height:100%;border:0;display:block;overflow:hidden}</style></head>
<body>
<iframe id="ed" src="/besprited.html"></iframe>
<script>
window.__ctxPrevented = [];
window.addEventListener("contextmenu", (e) => {
  e.preventDefault();
  window.__ctxPrevented.push({ target: "host", prevented: e.defaultPrevented });
}, { capture: true });

const iframe = document.getElementById("ed");
iframe.onload = () => {
  iframe.contentWindow.addEventListener("contextmenu", (e) => {
    window.__ctxPrevented.push({ target: "iframe", prevented: e.defaultPrevented });
  });
  const { port1, port2 } = new MessageChannel();
  window.__op = (body) => new Promise((resolve, reject) => {
    const id = crypto.randomUUID();
    const timer = setTimeout(() => reject(new Error("Timed out: " + body.action)), 20000);
    function receive({ data }) {
      if (!data || data.id !== id) return;
      clearTimeout(timer);
      port1.removeEventListener("message", receive);
      if (data.type === "operation-frame") {
        resolve({ type: data.type, bytes: Array.from(new Uint8Array(data.bytes)) });
      } else if (data.type === "operation-binary") {
        resolve({ type: data.type, data: data.data, bytes: Array.from(new Uint8Array(data.bytes)) });
      } else if (data.type === "operation-result") {
        resolve({ type: data.type, data: data.data });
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
      res.end(fixtureBytes);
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

  // Launch headed Chrome at 2x HiDPI (1280x800 CSS -> 2560x1600 physical pixels)
  const browser = await chromium.launch({
    headless: false,
    ...(chromeExecutable ? { executablePath: chromeExecutable } : {}),
    args: [
      "--disable-dev-shm-usage",
      "--enable-unsafe-swiftshader",
      "--force-device-scale-factor=2",
      "--window-size=1320,900",
    ],
  });

  try {
    const context = await browser.newContext({
      viewport: { width: 1280, height: 800 },
      deviceScaleFactor: 2,
    });
    const page = await context.newPage();

    const waitReady = async () => {
      await page.waitForFunction(() => window.__ready === true, null, { timeout: 25000 });
      for (let i = 0; i < 60; i++) {
        try {
          await page.evaluate(() => window.__op({ action: "list-layers" }));
          break;
        } catch {
          await page.waitForTimeout(80);
        }
      }
      await page.waitForTimeout(100);
    };

    const getIframe = async () => {
      const el = await page.locator("#ed").elementHandle();
      return await el.contentFrame();
    };

    const captureUiDecoded = async () => {
      const cap = await page.evaluate(() => window.__op({ action: "capture" }));
      return decodePngRgba(cap.bytes);
    };

    await page.goto(`http://127.0.0.1:${port}/`, { waitUntil: "domcontentloaded" });
    await waitReady();

    // =========================================================================
    // 1. TIMELINE VISIBLE BY DEFAULT + USER PREFERENCE PERSISTED ACROSS RELOAD
    // =========================================================================
    let frame = await getIframe();
    const initialUi = await captureUiDecoded();

    // Focus canvas and press Tab to HIDE the default-visible Timeline; confirm bottom dock changes!
    await frame.locator("#canvas").click({ position: { x: 640, y: 300 } });
    await page.keyboard.press("F7"); // hide floating preview for crisp layout checks
    await page.waitForTimeout(150);
    const uiWithDefaultTimeline = await captureUiDecoded();

    await page.keyboard.press("Tab");
    await page.waitForTimeout(300); // allow IndexedDB UserSettings flush
    const uiAfterHideTab = await captureUiDecoded();

    const bottomRegion = {
      x0: Math.floor(uiWithDefaultTimeline.width * 0.15),
      y0: Math.floor(uiWithDefaultTimeline.height * 0.72),
      x1: Math.floor(uiWithDefaultTimeline.width * 0.85),
      y1: Math.floor(uiWithDefaultTimeline.height * 0.94),
    };
    const diffHide = countDiffPixels(uiWithDefaultTimeline, uiAfterHideTab, bottomRegion);
    assert.ok(
      diffHide > 1500,
      `Expected pressing Tab on fresh profile to hide default-visible Timeline (bottom diff=${diffHide})`
    );

    // Verify bottom region in uiAfterHideTab matches workspace background (uniform gray) whereas
    // uiWithDefaultTimeline had Timeline grid/text structure!
    const countHorizontalEdges = (img, reg) => {
      let edges = 0;
      for (let y = reg.y0 + 1; y < reg.y1; y += 2) {
        for (let x = reg.x0 + 1; x < reg.x1; x += 2) {
          const i = (y * img.width + x) * 4;
          const j = ((y - 1) * img.width + x) * 4;
          if (Math.abs(img.rgba[i] - img.rgba[j]) + Math.abs(img.rgba[i + 1] - img.rgba[j + 1]) > 18) {
            edges++;
          }
        }
      }
      return edges;
    };
    const edgesDefaultOpen = countHorizontalEdges(uiWithDefaultTimeline, bottomRegion);
    const edgesHidden = countHorizontalEdges(uiAfterHideTab, bottomRegion);
    assert.ok(
      edgesDefaultOpen > edgesHidden * 2.5 + 200,
      `Fresh profile must show Timeline by default (edgesOpen=${edgesDefaultOpen} vs edgesHidden=${edgesHidden})`
    );

    // Reload in the SAME browser context -> explicit hidden preference MUST be respected!
    await page.reload({ waitUntil: "domcontentloaded" });
    await waitReady();
    frame = await getIframe();
    await frame.locator("#canvas").click({ position: { x: 640, y: 300 } });
    await page.keyboard.press("F7");
    await page.waitForTimeout(150);
    const uiReloadedWhileHidden = await captureUiDecoded();
    const edgesReloadedHidden = countHorizontalEdges(uiReloadedWhileHidden, bottomRegion);
    assert.ok(
      edgesReloadedHidden < edgesDefaultOpen * 0.4,
      `Reload must respect explicit hidden Timeline preference (edgesReloadedHidden=${edgesReloadedHidden}, edgesOpen=${edgesDefaultOpen})`
    );

    // Re-open Timeline with Tab, flush to IndexedDB, reload again -> explicit visible preference respected!
    await page.keyboard.press("Tab");
    await page.waitForTimeout(300);
    await page.reload({ waitUntil: "domcontentloaded" });
    await waitReady();
    frame = await getIframe();
    await frame.locator("#canvas").click({ position: { x: 640, y: 300 } });
    await page.keyboard.press("F7");
    await page.waitForTimeout(150);
    const uiReloadedWhileVisible = await captureUiDecoded();
    const edgesReloadedVisible = countHorizontalEdges(uiReloadedWhileVisible, bottomRegion);
    assert.ok(
      edgesReloadedVisible > edgesReloadedHidden * 2.5 + 200,
      `Reload must persist re-enabled Timeline preference (edgesReloadedVisible=${edgesReloadedVisible})`
    );

    // =========================================================================
    // 2. HIDPI CURSOR SIZE, HOTSPOT & 1:1 PIXEL ACCURACY AT 2x DPR
    // =========================================================================
    // Select Details/Ink layer explicitly, zoom to 800% ('4'), and pick Pencil ('B')
    await page.evaluate(() =>
      window.__op({ action: "set-layer-visibility", layerPath: "Details/Ink", select: true })
    );
    await page.keyboard.press("Digit4");
    await page.keyboard.press("KeyB"); // Pencil
    await page.waitForTimeout(150);

    // Locate the green marker at sprite (10, 10) in viewport coordinates
    await page.mouse.move(200, 100);
    await page.waitForTimeout(80);
    const zoomedUi = await captureUiDecoded();
    const canvasMetrics = await frame.evaluate(() => {
      const c = document.getElementById("canvas");
      const r = c.getBoundingClientRect();
      return { cssW: r.width, cssH: r.height, backingW: c.width, backingH: c.height, dpr: window.devicePixelRatio };
    });
    assert.equal(canvasMetrics.dpr, 2);
    assert.equal(canvasMetrics.backingW, 2560);
    assert.equal(canvasMetrics.backingH, 1600);

    const marker = findColorCentroid(zoomedUi, [0, 230, 100], {
      x0: Math.floor(zoomedUi.width * 0.15),
      y0: Math.floor(zoomedUi.height * 0.08),
      x1: Math.floor(zoomedUi.width * 0.85),
      y1: Math.floor(zoomedUi.height * 0.68),
    });
    assert.ok(marker && marker.count >= 4, `Expected green marker (10,10) on canvas, got ${JSON.stringify(marker)}`);

    // Convert UI capture pixel center back to CSS coordinates
    const capToCssX = canvasMetrics.cssW / zoomedUi.width;
    const capToCssY = canvasMetrics.cssH / zoomedUi.height;
    const marker10CssX = (marker.x + 0.5) * capToCssX;
    const marker10CssY = (marker.y + 0.5) * capToCssY;
    // Estimate CSS pixels per sprite pixel from marker block area (count pixels in zoomedUi * capToCss^2)
    const spritePxStepCss = Math.round(Math.sqrt(marker.count) * capToCssX);
    assert.ok(spritePxStepCss >= 4, `Expected zoomed sprite step >= 4 CSS px, got ${spritePxStepCss}`);

    // Target sprite pixel (16, 16) = marker (10, 10) + 6 sprite steps
    const target16CssX = Math.round(marker10CssX + 6 * spritePxStepCss);
    const target16CssY = Math.round(marker10CssY + 6 * spritePxStepCss);

    await page.mouse.move(target16CssX, target16CssY);
    await page.waitForTimeout(80);

    const brushOverlayState = await frame.evaluate(() => {
      const ov = document.getElementById("cursor-overlay");
      const c = document.getElementById("canvas");
      return {
        exists: Boolean(ov),
        display: ov ? ov.style.display : "missing",
        width: ov ? ov.width : 0,
        height: ov ? ov.height : 0,
        transform: ov ? ov.style.transform : "",
        canvasCursor: c ? c.style.cursor : "",
      };
    });
    assert.equal(brushOverlayState.exists, true);
    assert.equal(brushOverlayState.display, "block", "HiDPI #cursor-overlay must be visible over sprite canvas");
    assert.equal(brushOverlayState.canvasCursor, "none", "OS cursor must be hidden while HiDPI crosshair overlay is active");
    assert.ok(
      brushOverlayState.width >= 25 && brushOverlayState.height >= 25 && brushOverlayState.width % 2 === 1,
      `Expected odd HiDPI-scaled crosshair >= 25x25 physical px (not tiny 7x7), got ${brushOverlayState.width}x${brushOverlayState.height}`
    );

    // Paint a single bright magenta pixel at (16,16) via MCP first? No — set foreground color by picking green at (10,10) with Eyedropper!
    // Let's test Eyedropper ('I') custom HiDPI bitmap cursor + exact hotspot pick at (10, 10)!
    await page.keyboard.press("KeyI");
    await page.mouse.move(Math.round(marker10CssX), Math.round(marker10CssY));
    await page.waitForTimeout(100);

    const eyedropperOverlayState = await frame.evaluate(() => {
      const ov = document.getElementById("cursor-overlay");
      return {
        display: ov ? ov.style.display : "missing",
        width: ov ? ov.width : 0,
        height: ov ? ov.height : 0,
      };
    });
    assert.equal(eyedropperOverlayState.display, "block", "Eyedropper must render via main-thread HiDPI #cursor-overlay");
    assert.ok(
      eyedropperOverlayState.width >= 32 && eyedropperOverlayState.height >= 32,
      `Eyedropper cursor must be HiDPI-scaled (>= 32x32 physical px), got ${eyedropperOverlayState.width}x${eyedropperOverlayState.height}`
    );

    // Click Eyedropper on (10, 10) green pixel, switch to Pencil ('B'), and click exact target (16, 16)
    await page.mouse.click(Math.round(marker10CssX), Math.round(marker10CssY));
    await page.keyboard.press("KeyB");
    await page.waitForTimeout(60);
    await page.mouse.click(target16CssX, target16CssY);
    await page.waitForTimeout(80);

    const probeAfterClick = await page.evaluate(() =>
      window.__op({
        action: "inspect-document",
        query: {
          mode: "probe-points",
          onlyLayers: ["Details/Ink"],
          points: [
            [16, 16],
            [15, 16],
            [17, 16],
            [16, 15],
            [16, 17],
          ],
        },
      })
    );
    const pts = probeAfterClick.data.points;
    assert.deepEqual(
      pts[0].compositeRgba,
      [0, 230, 100, 255],
      `Expected exact 1x1 pixel (16,16) painted [0,230,100,255], got ${JSON.stringify(pts)}`
    );
    for (let i = 1; i < pts.length; i++) {
      assert.equal(pts[i].compositeRgba[3], 0, `Expected 0 neighbor bleed at (${pts[i].x},${pts[i].y}), got ${JSON.stringify(pts[i])}`);
    }

    // Hover over Timeline panel -> #cursor-overlay hides and crisp native CSS cursor activates!
    await page.mouse.move(300, 700);
    await page.waitForTimeout(80);
    const uiCursorState = await frame.evaluate(() => {
      const ov = document.getElementById("cursor-overlay");
      const c = document.getElementById("canvas");
      return {
        overlayDisplay: ov ? ov.style.display : "",
        canvasCursor: c ? c.style.cursor : "",
      };
    });
    assert.equal(uiCursorState.overlayDisplay, "none", "#cursor-overlay must hide over UI panels");
    assert.notEqual(uiCursorState.canvasCursor, "none", "Native CSS cursor must be active over UI panels");

    // =========================================================================
    // 3. RIGHT-CLICK & CONTEXT MENU INTEGRATION ACROSS CANVAS AND UI
    // =========================================================================
    // 3a. Right-button painting preserved on Canvas (RightClickMode::PAINT_BGCOLOR)
    await page.evaluate(() =>
      window.__op({
        action: "paint",
        layerPath: "Details/Ink",
        pixels: [{ x: 12, y: 10, rgba: [255, 51, 85, 255] }],
      })
    );
    // Right-click a ColorBar palette swatch (x=40, y=180) to set a non-transparent bgColor, then right-drag across canvas!
    await page.mouse.click(40, 180, { button: "right" });
    await page.waitForTimeout(80);

    const strokeStartX = Math.round(marker10CssX + 10 * spritePxStepCss); // sprite x ~ 20
    const strokeY = Math.round(marker10CssY + 10 * spritePxStepCss); // sprite y ~ 20
    await page.mouse.move(strokeStartX, strokeY);
    await page.mouse.down({ button: "right" });
    for (let step = 1; step <= 6; step++) {
      await page.mouse.move(strokeStartX + step * spritePxStepCss, strokeY);
      await page.waitForTimeout(12);
    }
    await page.mouse.up({ button: "right" });
    await page.waitForTimeout(100);

    // Confirm browser contextmenu was prevented on every right-click!
    const ctxEvents = await page.evaluate(() => window.__ctxPrevented);
    assert.ok(ctxEvents.length >= 2, `Expected captured contextmenu events, got ${ctxEvents.length}`);
    assert.ok(
      ctxEvents.every((e) => e.prevented === true),
      `Every contextmenu event must have defaultPrevented === true: ${JSON.stringify(ctxEvents)}`
    );

    // Confirm right-button drag painted pixels onto Details/Ink around y=20, x=20..26!
    const regionAfterRightPaint = await page.evaluate(() =>
      window.__op({
        action: "inspect-document",
        query: {
          mode: "composite",
          onlyLayers: ["Details/Ink"],
          x: 18,
          y: 18,
          width: 12,
          height: 5,
        },
      })
    );
    let nonEmptyRightStrokePixels = 0;
    for (let i = 3; i < regionAfterRightPaint.bytes.length; i += 4) {
      if (regionAfterRightPaint.bytes[i] > 0) nonEmptyRightStrokePixels++;
    }
    assert.ok(
      nonEmptyRightStrokePixels >= 5,
      `Right-button drag on canvas with Pencil must paint bgColor stroke (painted=${nonEmptyRightStrokePixels} px)`
    );

    // 3b. Timeline layer/group context menu (layer_popup) + disclosure chevron right-click
    const layersBefore = (await page.evaluate(() => window.__op({ action: "list-layers" }))).data.layers;
    assert.equal(layersBefore.length, 3);

    // Scroll Timeline to top and right-click the 'Details' group row (around x=255, y=688 at 1280x800 CSS)
    await page.mouse.move(255, 688);
    await page.mouse.wheel(0, -240);
    await page.waitForTimeout(80);

    const uiBeforeLayerPopup = await captureUiDecoded();
    await page.mouse.click(255, 690, { button: "right" });
    await page.waitForTimeout(120);
    const uiWithLayerPopup = await captureUiDecoded();
    const layerPopupDiff = countDiffPixels(uiBeforeLayerPopup, uiWithLayerPopup);
    assert.ok(
      layerPopupDiff > 150,
      `Right-clicking Timeline layer row must open Besprited layer_popup menu (diff=${layerPopupDiff})`
    );
    // Execute '&Duplicate' mnemonic ('d') directly from the open layer_popup menu!
    await page.keyboard.press("KeyD");
    await page.waitForTimeout(150);
    const layersAfterDup = (await page.evaluate(() => window.__op({ action: "list-layers" }))).data.layers;
    assert.ok(
      layersAfterDup.length > layersBefore.length,
      `Selecting Duplicate from right-click layer_popup must duplicate layer/group (before=${layersBefore.length}, after=${layersAfterDup.length})`
    );
    // Undo duplicate so layer stack returns to 3 layers
    await page.evaluate(() => window.__op({ action: "undo" }));
    await page.waitForTimeout(100);

    // Right-click Timeline cel column (x=345, y=690) -> cel_popup opens!
    const uiBeforeCelPopup = await captureUiDecoded();
    await page.mouse.click(345, 690, { button: "right" });
    await page.waitForTimeout(120);
    const uiWithCelPopup = await captureUiDecoded();
    assert.ok(
      countDiffPixels(uiBeforeCelPopup, uiWithCelPopup) > 150,
      "Right-clicking a Timeline cel must open cel_popup"
    );
    await page.keyboard.press("Escape");
    await page.waitForTimeout(80);

    // Right-click Workspace document tab (x=110, y=38) -> document_tab_popup opens!
    const uiBeforeTabPopup = await captureUiDecoded();
    await page.mouse.click(110, 38, { button: "right" });
    await page.waitForTimeout(120);
    const uiWithTabPopup = await captureUiDecoded();
    assert.ok(
      countDiffPixels(uiBeforeTabPopup, uiWithTabPopup) > 100,
      "Right-clicking document tab must open document_tab_popup"
    );
    await page.keyboard.press("Escape");
    await page.waitForTimeout(80);

    // 3c. Canvas Selection Context Menu (selection_popup) + Right-Drag Subtract Preserved!
    // Paint an asymmetric 4-pixel horizontal pattern at y=30: x=30 (#ff0000), x=33 (#0088ff)
    await page.evaluate(() =>
      window.__op({
        action: "paint",
        layerPath: "Details/Ink",
        pixels: [
          { x: 30, y: 30, rgba: [255, 0, 0, 255] },
          { x: 33, y: 30, rgba: [0, 136, 255, 255] },
        ],
      })
    );

    const selX0Css = Math.round(marker10CssX + (30 - 10) * spritePxStepCss - spritePxStepCss * 0.3);
    const selY0Css = Math.round(marker10CssY + (30 - 10) * spritePxStepCss - spritePxStepCss * 0.3);
    const selX1Css = Math.round(marker10CssX + (33 - 10) * spritePxStepCss + spritePxStepCss * 0.4);
    const selY1Css = Math.round(marker10CssY + (30 - 10) * spritePxStepCss + spritePxStepCss * 0.4);

    // Switch to Rectangular Marquee ('M') and drag selection covering (30..33, 30)
    await page.keyboard.press("KeyM");
    await page.waitForTimeout(60);
    await page.mouse.move(selX0Css, selY0Css);
    await page.mouse.down({ button: "left" });
    await page.mouse.move(selX1Css, selY1Css, { steps: 5 });
    await page.mouse.up({ button: "left" });
    await page.waitForTimeout(100);

    // Stationary right-click INSIDE the selection -> opens selection_popup! Press 'H' ('Flip &Horizontal')!
    const selCenterX = Math.round((selX0Css + selX1Css) / 2);
    const selCenterY = Math.round((selY0Css + selY1Css) / 2);
    const uiBeforeSelPopup = await captureUiDecoded();
    await page.mouse.click(selCenterX, selCenterY, { button: "right" });
    await page.waitForTimeout(120);
    const uiWithSelPopup = await captureUiDecoded();
    const selPopupDiff = countDiffPixels(uiBeforeSelPopup, uiWithSelPopup);
    assert.ok(
      selPopupDiff > 150,
      `Stationary right-click inside active selection must open selection_popup (diff=${selPopupDiff})`
    );

    await page.keyboard.press("KeyH"); // Flip &Horizontal in selection_popup!
    await page.waitForTimeout(120);
    await page.keyboard.press("Enter"); // Commit floating flipped pixels
    await page.waitForTimeout(80);

    const rowPoints = [];
    for (let x = 27; x <= 36; x++) rowPoints.push([x, 30]);
    const flippedProbe = await page.evaluate((ptsArg) =>
      window.__op({
        action: "inspect-document",
        query: {
          mode: "probe-points",
          onlyLayers: ["Details/Ink"],
          points: ptsArg,
        },
      }),
      rowPoints
    );
    const bluePt = flippedProbe.data.points.find(
      (p) => p.compositeRgba[0] === 0 && p.compositeRgba[1] === 136 && p.compositeRgba[2] === 255 && p.compositeRgba[3] === 255
    );
    const redPt = flippedProbe.data.points.find(
      (p) => p.compositeRgba[0] === 255 && p.compositeRgba[1] === 0 && p.compositeRgba[2] === 0 && p.compositeRgba[3] === 255
    );
    assert.ok(
      bluePt && redPt && bluePt.x < redPt.x,
      `Expected Flip Horizontal via selection_popup to place blue left of red (was 33 vs 30), got row=${JSON.stringify(flippedProbe.data.points.map((p) => ({ x: p.x, rgba: p.compositeRgba })))}`
    );

    // Deterministically select Rectangular Marquee ('B' -> 'M', avoiding M-group cycling to Elliptical!),
    // right-drag generously across bluePt.x (leaving redPt.x untouched) to subtract bluePt.x from the
    // selection, and press Delete: bluePt.x must survive while redPt.x is cleared!
    await page.keyboard.press("KeyB");
    await page.keyboard.press("KeyM");
    await page.waitForTimeout(40);
    const subSelX0 = Math.round(marker10CssX + (bluePt.x - 2 - 10) * spritePxStepCss);
    const subMidX = Math.round(marker10CssX + (bluePt.x + 1 - 10) * spritePxStepCss);

    await page.mouse.move(subSelX0, selY0Css - 8);
    await page.mouse.down({ button: "right" });
    await page.mouse.move(subMidX, selY1Css + 8, { steps: 6 });
    await page.mouse.up({ button: "right" });
    await page.waitForTimeout(100);
    await page.keyboard.press("Delete");
    await page.waitForTimeout(100);

    const subtractProbe = await page.evaluate((ptsArg) =>
      window.__op({
        action: "inspect-document",
        query: {
          mode: "probe-points",
          onlyLayers: ["Details/Ink"],
          points: ptsArg,
        },
      }),
      [[bluePt.x, 30], [redPt.x, 30]]
    );
    assert.deepEqual(
      subtractProbe.data.points[0].compositeRgba,
      [0, 136, 255, 255],
      `Right-drag subtracted pixel x=${bluePt.x} must survive Delete`
    );
    assert.equal(
      subtractProbe.data.points[1].compositeRgba[3],
      0,
      `Un-subtracted selected pixel x=${redPt.x} must be cleared by Delete`
    );

    console.log(
      JSON.stringify({
        ok: true,
        timelineDefaultOpen: true,
        timelinePreferencePersistedHiddenAndVisible: true,
        hiDpiBrushOverlaySize: `${brushOverlayState.width}x${brushOverlayState.height}`,
        hiDpiEyedropperOverlaySize: `${eyedropperOverlayState.width}x${eyedropperOverlayState.height}`,
        hotspot1x1ExactZeroBleed: true,
        contextMenuPreventedCount: ctxEvents.length,
        rightButtonPaintPixels: nonEmptyRightStrokePixels,
        timelineLayerCelTabPopupsVerified: true,
        canvasSelectionPopupFlipAndRightDragSubtractVerified: true,
      })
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
