"use strict";

/**
 * Verifies Besprited Playwright host window sizing & pointer alignment:
 *  1. Headless mode preserves deterministic 1280x800 viewport default.
 *  2. Headed mode defaults to native window sizing (viewport: null), dynamically resizes
 *     the #canvas backing buffer on window resize & maximize, and maintains 1:1 pointer-to-sprite
 *     pixel alignment across 1120x760 -> 1540x940 -> maximized/fullscreen resizes.
 *  3. Explicit headed viewport override ({ width: 1024, height: 700 }) is honored.
 *  4. Fractional HiDPI (--dpr 1.5 / deviceScaleFactor: 1.5) scales #canvas backing resolution
 *     cleanly and maintains exact pointer-to-sprite pixel alignment.
 */

const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const zlib = require("node:zlib");

const mcpRoot = path.resolve(
  process.env.BESPRITED_MCP_DIR || path.resolve(__dirname, "../../../besprited-mcp")
);
const pkg = require(path.join(mcpRoot, "dist/index.js"));
const { PNG } = require(path.join(mcpRoot, "node_modules/pngjs"));

const WEB_DIR = path.resolve(
  process.argv[2] || path.resolve(__dirname, "../../../.build-cache/build/web/bin")
);
const SCRATCH_DIR = path.resolve(
  __dirname,
  "../../../scratch/riviera-group-test/window-resize-test"
);

const NAVY = [20, 28, 52, 255];
const TARGET_CYAN = [12, 242, 214, 255];

function buildMarkerAseprite(w = 64, h = 64, markerX = 32, markerY = 32) {
  const nameBuf = Buffer.from("Canvas", "utf8");
  const layerSize = 6 + 16 + 2 + nameBuf.length;
  const layerChunk = Buffer.alloc(layerSize);
  layerChunk.writeUInt32LE(layerSize, 0);
  layerChunk.writeUInt16LE(0x2004, 4);
  layerChunk.writeUInt16LE(3, 6); // visible | editable
  layerChunk.writeUInt16LE(0, 8); // image
  layerChunk.writeUInt8(255, 18);
  layerChunk.writeUInt16LE(nameBuf.length, 22);
  nameBuf.copy(layerChunk, 24);

  const raw = Buffer.alloc(w * h * 4);
  for (let y = 0; y < h; y++) {
    for (let x = 0; x < w; x++) {
      const c = x === markerX && y === markerY ? TARGET_CYAN : NAVY;
      const o = (y * w + x) * 4;
      raw[o] = c[0];
      raw[o + 1] = c[1];
      raw[o + 2] = c[2];
      raw[o + 3] = c[3];
    }
  }
  const compressed = zlib.deflateSync(raw);
  const celSize = 6 + 16 + 4 + compressed.length;
  const celChunk = Buffer.alloc(celSize);
  celChunk.writeUInt32LE(celSize, 0);
  celChunk.writeUInt16LE(0x2005, 4);
  celChunk.writeUInt16LE(0, 6);
  celChunk.writeUInt8(255, 12);
  celChunk.writeUInt16LE(2, 13);
  celChunk.writeUInt16LE(w, 22);
  celChunk.writeUInt16LE(h, 24);
  compressed.copy(celChunk, 26);

  const chunks = Buffer.concat([layerChunk, celChunk]);
  const frameHeader = Buffer.alloc(16);
  frameHeader.writeUInt32LE(16 + chunks.length, 0);
  frameHeader.writeUInt16LE(0xf1fa, 4);
  frameHeader.writeUInt16LE(2, 6);
  frameHeader.writeUInt16LE(100, 8);
  frameHeader.writeUInt32LE(2, 12);

  const header = Buffer.alloc(128);
  header.writeUInt32LE(128 + frameHeader.length + chunks.length, 0);
  header.writeUInt16LE(0xa5e0, 4);
  header.writeUInt16LE(1, 6);
  header.writeUInt16LE(w, 8);
  header.writeUInt16LE(h, 10);
  header.writeUInt16LE(32, 12);
  header.writeUInt32LE(1, 14);
  header.writeUInt16LE(100, 18);
  header.writeUInt8(1, 32);
  header.writeUInt8(1, 33);
  return Buffer.concat([header, frameHeader, chunks]);
}

function findMarkerCentroidInViewportPng(pngBase64, dpr = 1) {
  const png = PNG.sync.read(Buffer.from(pngBase64, "base64"));
  const minX = Math.round(145 * dpr);
  const margin = Math.round(45 * dpr);
  let sumX = 0;
  let sumY = 0;
  let count = 0;
  for (let y = margin; y < png.height - margin; y++) {
    for (let x = minX; x < png.width - margin; x++) {
      const i = (y * png.width + x) * 4;
      if (
        Math.abs(png.data[i] - TARGET_CYAN[0]) <= 3 &&
        Math.abs(png.data[i + 1] - TARGET_CYAN[1]) <= 3 &&
        Math.abs(png.data[i + 2] - TARGET_CYAN[2]) <= 3
      ) {
        sumX += x;
        sumY += y;
        count++;
      }
    }
  }
  assert.ok(count > 0, `Could not find TARGET_CYAN marker on main editor canvas (${png.width}x${png.height})`);
  return {
    pngWidth: png.width,
    pngHeight: png.height,
    pxX: sumX / count,
    pxY: sumY / count,
  };
}

async function readIframeCanvasMetrics(page) {
  const frame = await (await page.locator("iframe").elementHandle()).contentFrame();
  return await frame.evaluate(() => {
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
}

async function verifyCanvasAndClickMarker(host, label) {
  const page = host.getPage();
  const metrics = await readIframeCanvasMetrics(page);
  const expectedW = Math.floor(metrics.cssWidth * metrics.dpr);
  const expectedH = Math.floor(metrics.cssHeight * metrics.dpr);
  assert.ok(
    Math.abs(metrics.backingWidth - expectedW) <= 2 &&
      Math.abs(metrics.backingHeight - expectedH) <= 2,
    `${label}: backing (${metrics.backingWidth}x${metrics.backingHeight}) != floor(css*dpr) (${expectedW}x${expectedH})`
  );

  const frame = await (await page.locator("iframe").elementHandle()).contentFrame();
  // Park pointer off the sprite before capturing so BrushPreview does not cover (32, 32)
  await frame.locator("#canvas").hover({ position: { x: 180, y: 100 } });
  await page.waitForTimeout(40);

  const cap = await host.executeOperation({ action: "capture" });
  const marker = findMarkerCentroidInViewportPng(cap.png, metrics.dpr);

  // Convert surface pixel coordinate -> CSS coordinate
  const cssX = ((marker.pxX + 0.5) / marker.pngWidth) * metrics.cssWidth;
  const cssY = ((marker.pxY + 0.5) / marker.pngHeight) * metrics.cssHeight;

  // Select Pencil tool ('b') and click directly on the marker!
  await frame.locator("#canvas").focus();
  await page.keyboard.press("KeyB");
  await page.waitForTimeout(40);
  await frame.locator("#canvas").click({ position: { x: cssX, y: cssY } });
  await page.waitForTimeout(80);

  // Probe native pixel (32, 32) via non-mutating inspect-document -> must NO LONGER be TARGET_CYAN!
  const probe = await host.executeOperation({
    action: "inspect-document",
    query: { mode: "probe-points", points: [[32, 32], [31, 32], [33, 32], [32, 31], [32, 33]] },
  });
  const pts = probe.data.points;
  const centerRgba = pts[0].compositeRgba;
  assert.notDeepEqual(
    centerRgba,
    TARGET_CYAN,
    `${label}: clicking CSS (${cssX.toFixed(1)}, ${cssY.toFixed(1)}) must paint exact native pixel (32, 32)`
  );
  // Neighboring 4-connected pixels must still be untouched NAVY (1px pencil accuracy!)
  for (let i = 1; i < pts.length; i++) {
    assert.deepEqual(
      pts[i].compositeRgba,
      NAVY,
      `${label}: neighbor (${pts[i].x},${pts[i].y}) was hit instead of exact 1:1 center (32,32)!`
    );
  }

  // Undo the click so the marker is restored to TARGET_CYAN for the next window size!
  await page.keyboard.down("Control");
  await page.keyboard.press("KeyZ");
  await page.keyboard.up("Control");
  await page.waitForTimeout(80);

  const probeRestored = await host.executeOperation({
    action: "inspect-document",
    query: { mode: "probe-points", points: [[32, 32]] },
  });
  assert.deepEqual(probeRestored.data.points[0].compositeRgba, TARGET_CYAN);
  return metrics;
}

async function main() {
  fs.mkdirSync(SCRATCH_DIR, { recursive: true });
  const asePath = path.join(SCRATCH_DIR, "marker-64.aseprite");
  fs.writeFileSync(asePath, buildMarkerAseprite());

  try {
    // 1. Deterministic headless default (1280x800)
    const headlessHost = await pkg.launchBespritedPlaywrightHost({
      bespritedDir: WEB_DIR,
      filePath: asePath,
      headless: true,
    });
    try {
      assert.deepEqual(headlessHost.getPage().viewportSize(), { width: 1280, height: 800 });
    } finally {
      await headlessHost.close();
    }

    // 2. Headed native window sizing default (viewport: null) + resize + maximize + pointer alignment
    const headedHost = await pkg.launchBespritedPlaywrightHost({
      bespritedDir: WEB_DIR,
      filePath: asePath,
      headless: false,
      windowSize: { width: 1120, height: 760 },
    });
    try {
      const page = headedHost.getPage();
      assert.equal(
        page.viewportSize(),
        null,
        "Headed mode must default to native window sizing (viewport: null)"
      );

      // Hide floating Preview window (F7) and set 400% zoom ('3') so marker (32,32) is crisp & uncovered
      const frame = await (await page.locator("iframe").elementHandle()).contentFrame();
      await frame.locator("#canvas").click({ position: { x: 220, y: 120 } });
      await page.keyboard.press("F7");
      await page.keyboard.press("Digit3");
      await page.waitForTimeout(120);

      const m1 = await verifyCanvasAndClickMarker(headedHost, "headed-1120x760");

      // Resize window via CDP to 1540x940 and verify canvas grows & pointer stays 1:1 aligned!
      const cdp = await page.context().newCDPSession(page);
      const { windowId } = await cdp.send("Browser.getWindowForTarget");
      await cdp.send("Browser.setWindowBounds", {
        windowId,
        bounds: { left: 0, top: 0, width: 1540, height: 940, windowState: "normal" },
      });
      await page.waitForTimeout(350);
      const m2 = await verifyCanvasAndClickMarker(headedHost, "headed-resized-1540x940");
      assert.ok(
        m2.cssWidth > m1.cssWidth + 200 && m2.cssHeight > m1.cssHeight + 100,
        `Expected native viewport to grow on window resize (${m1.cssWidth}x${m1.cssHeight} -> ${m2.cssWidth}x${m2.cssHeight})`
      );

      // Maximize / full-screen bounds (1880x1020 on 1920x1080 Xvfb)
      try {
        await cdp.send("Browser.setWindowBounds", {
          windowId,
          bounds: { windowState: "maximized" },
        });
      } catch {
        // Bare Xvfb without a window manager ignores windowState: maximized
      }
      await page.waitForTimeout(200);
      const afterMax = await readIframeCanvasMetrics(page);
      if (afterMax.cssWidth <= m2.cssWidth) {
        await cdp.send("Browser.setWindowBounds", {
          windowId,
          bounds: { left: 0, top: 0, width: 1880, height: 1020, windowState: "normal" },
        });
        await page.waitForTimeout(350);
      }
      const m3 = await verifyCanvasAndClickMarker(headedHost, "headed-maximized-1880x1020");
      assert.ok(m3.cssWidth > m2.cssWidth + 150);
    } finally {
      await headedHost.close();
    }

    // 3. Explicit headed viewport override
    const overrideHost = await pkg.launchBespritedPlaywrightHost({
      bespritedDir: WEB_DIR,
      filePath: asePath,
      headless: false,
      viewport: { width: 1024, height: 700 },
    });
    try {
      assert.deepEqual(overrideHost.getPage().viewportSize(), { width: 1024, height: 700 });
    } finally {
      await overrideHost.close();
    }

    // 4. Fractional HiDPI (deviceScaleFactor: 1.5 / --dpr 1.5) in headed native window mode
    const hidpiHost = await pkg.launchBespritedPlaywrightHost({
      bespritedDir: WEB_DIR,
      filePath: asePath,
      headless: false,
      windowSize: { width: 1280, height: 860 },
      deviceScaleFactor: 1.5,
    });
    try {
      const page = hidpiHost.getPage();
      assert.equal(page.viewportSize(), null);
      const frame = await (await page.locator("iframe").elementHandle()).contentFrame();
      await frame.locator("#canvas").click({ position: { x: 220, y: 120 } });
      await page.keyboard.press("F7");
      await page.keyboard.press("Digit3");
      await page.waitForTimeout(120);

      const hidpiMetrics = await verifyCanvasAndClickMarker(hidpiHost, "headed-hidpi-1.5x");
      assert.equal(hidpiMetrics.dpr, 1.5, "Expected devicePixelRatio === 1.5");
      console.log("browser_window_resize.cjs: ALL HEADED NATIVE SIZING, RESIZE, MAXIMIZE & 1.5x HIDPI POINTER ALIGNMENT TESTS PASSED", {
        hidpiMetrics,
      });
    } finally {
      await hidpiHost.close();
    }
  } finally {
    fs.rmSync(SCRATCH_DIR, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
