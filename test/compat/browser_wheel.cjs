const assert = require("node:assert/strict");
const { execFileSync } = require("node:child_process");
const fs = require("node:fs");
const http = require("node:http");
const os = require("node:os");
const path = require("node:path");

// Allow resolving playwright-core & pngjs from besprited-mcp/node_modules when run standalone
const extraModules = path.resolve(__dirname, "../../../besprited-mcp/node_modules");
if (fs.existsSync(extraModules) && !module.paths.includes(extraModules)) {
  module.paths.push(extraModules);
}

const { chromium } = require("playwright-core");
const { PNG } = require("pngjs");

const webDir = path.resolve(
  process.argv[2] ||
    path.resolve(__dirname, "../../../spellsource/spellsource-web/public/static/besprited")
);
const aseprite = process.env.ASEPRITE || "/home/administrator/.local/bin/aseprite";
const chromeExecutable = process.env.CHROMIUM || "/usr/bin/google-chrome";

const BG = [24, 34, 62, 255];
const CYAN = [18, 224, 198, 255];

function makeFixtureAseprite(tmpDir) {
  const width = 128;
  const height = 128;
  const png = new PNG({ width, height });
  for (let y = 0; y < height; y++) {
    for (let x = 0; x < width; x++) {
      const idx = (y * width + x) * 4;
      const inCyan = x >= 12 && x < 20 && y >= 12 && y < 20;
      const c = inCyan ? CYAN : BG;
      png.data[idx] = c[0];
      png.data[idx + 1] = c[1];
      png.data[idx + 2] = c[2];
      png.data[idx + 3] = c[3];
    }
  }
  const pngPath = path.join(tmpDir, "fixture.png");
  const asePath = path.join(tmpDir, "fixture.aseprite");
  const luaPath = path.join(tmpDir, "expand_palette.lua");
  fs.writeFileSync(pngPath, PNG.sync.write(png));
  // Create a 128-entry palette so the left PaletteView has plenty of scrollable rows
  fs.writeFileSync(
    luaPath,
    [
      `local spr = app.open(${JSON.stringify(pngPath)})`,
      `local pal = Palette(128)`,
      `for i = 0, 127 do pal:setColor(i, Color{ r = (i * 37) % 256, g = (i * 73) % 256, b = (i * 113) % 256, a = 255 }) end`,
      `spr:setPalette(pal)`,
      `spr:saveCopyAs(${JSON.stringify(asePath)})`,
    ].join("\n")
  );
  execFileSync(aseprite, ["-b", "--script", luaPath]);
  return fs.readFileSync(asePath);
}

function measureColorBounds(image, rgba, region) {
  let count = 0;
  let minX = Infinity;
  let minY = Infinity;
  let maxX = -Infinity;
  let maxY = -Infinity;
  const x0 = region ? region.x0 : 0;
  const y0 = region ? region.y0 : 0;
  const x1 = region ? region.x1 : image.width;
  const y1 = region ? region.y1 : image.height;
  for (let y = y0; y < y1; y++) {
    for (let x = x0; x < x1; x++) {
      const i = (y * image.width + x) * 4;
      if (
        image.data[i] === rgba[0] &&
        image.data[i + 1] === rgba[1] &&
        image.data[i + 2] === rgba[2] &&
        image.data[i + 3] === rgba[3]
      ) {
        count++;
        if (x < minX) minX = x;
        if (y < minY) minY = y;
        if (x > maxX) maxX = x;
        if (y > maxY) maxY = y;
      }
    }
  }
  if (!count) return null;
  return {
    count,
    minX,
    minY,
    maxX,
    maxY,
    width: maxX - minX + 1,
    height: maxY - minY + 1,
    centerX: Math.round((minX + maxX) / 2),
    centerY: Math.round((minY + maxY) / 2),
  };
}

function measureSpriteBounds(image) {
  let count = 0;
  let minX = Infinity;
  let minY = Infinity;
  let maxX = -Infinity;
  let maxY = -Infinity;
  for (let y = 0; y < image.height; y++) {
    for (let x = 0; x < image.width; x++) {
      const i = (y * image.width + x) * 4;
      const isBg =
        image.data[i] === BG[0] &&
        image.data[i + 1] === BG[1] &&
        image.data[i + 2] === BG[2] &&
        image.data[i + 3] === BG[3];
      const isCyan =
        image.data[i] === CYAN[0] &&
        image.data[i + 1] === CYAN[1] &&
        image.data[i + 2] === CYAN[2] &&
        image.data[i + 3] === CYAN[3];
      if (isBg || isCyan) {
        count++;
        if (x < minX) minX = x;
        if (y < minY) minY = y;
        if (x > maxX) maxX = x;
        if (y > maxY) maxY = y;
      }
    }
  }
  if (!count) return null;
  return {
    count,
    minX,
    minY,
    maxX,
    maxY,
    width: maxX - minX + 1,
    height: maxY - minY + 1,
    centerX: Math.round((minX + maxX) / 2),
    centerY: Math.round((minY + maxY) / 2),
  };
}

function hashRegion(image, x0, y0, x1, y1) {
  let acc = 2166136261;
  for (let y = y0; y < Math.min(y1, image.height); y++) {
    for (let x = x0; x < Math.min(x1, image.width); x++) {
      const i = (y * image.width + x) * 4;
      for (let c = 0; c < 3; c++) {
        acc ^= image.data[i + c];
        acc = Math.imul(acc, 16777619);
      }
    }
  }
  return acc >>> 0;
}

const hostHtml = (spriteBase64) => `<!doctype html>
<meta charset="utf-8">
<body style="margin:0;width:100vw;height:100vh;overflow:hidden">
<iframe id="editor" src="/besprited.html" style="border:0;width:100vw;height:100vh;display:block"></iframe>
<script>
const initial = Uint8Array.from(atob(${JSON.stringify(spriteBase64)}), c => c.charCodeAt(0)).buffer;
const frame = document.getElementById("editor");
window.mountBridge = () => {
  const channel = new MessageChannel();
  const pending = new Map();
  let seq = 0;
  window.operation = (command) => new Promise((resolve, reject) => {
    const id = "op-" + (++seq);
    const timer = setTimeout(() => { pending.delete(id); reject(new Error("timeout")); }, 15000);
    pending.set(id, {
      resolve: (v) => { clearTimeout(timer); resolve(v); },
      reject: (e) => { clearTimeout(timer); reject(e); },
    });
    channel.port1.postMessage({ ...command, id, type: "editor-operation" });
  });
  channel.port1.onmessage = ({ data }) => {
    if (data.type === "ready") {
      const copy = initial.slice(0);
      channel.port1.postMessage({ type: "open", bytes: copy }, [copy]);
    } else if (data.type === "save" || data.type === "save-copy") {
      channel.port1.postMessage({ type: "saved", id: data.id });
    } else if (data.type === "operation-frame") {
      const p = pending.get(data.id);
      pending.delete(data.id);
      if (p) p.resolve(Array.from(new Uint8Array(data.bytes)));
    } else if (data.type === "operation-failed") {
      const p = pending.get(data.id);
      pending.delete(data.id);
      if (p) p.reject(new Error(data.message));
    }
  };
  frame.contentWindow.postMessage({ type: "besprited:connect" }, location.origin, [channel.port2]);
};
frame.addEventListener("load", () => window.mountBridge());
</script>
</body>`;

async function waitForOpenCapture(page) {
  await page.waitForFunction(
    () =>
      typeof window.operation === "function" &&
      document.getElementById("editor")?.contentWindow?.Module?.projectFileReady
  );
  for (let i = 0; i < 60; i++) {
    try {
      const bytes = await page.evaluate(() => window.operation({ action: "capture" }));
      const img = PNG.sync.read(Buffer.from(bytes));
      if (measureColorBounds(img, CYAN)) return img;
    } catch {}
    await page.waitForTimeout(100);
  }
  throw new Error("Editor did not display fixture sprite");
}

async function capturePng(page) {
  const bytes = await page.evaluate(() => window.operation({ action: "capture" }));
  return PNG.sync.read(Buffer.from(bytes));
}

async function seedProfileSettings(page, baseUrl, entries) {
  await page.goto(baseUrl + "/seed");
  await page.evaluate(async (kv) => {
    await new Promise((resolve, reject) => {
      const req = indexedDB.open("UserSettings", 1);
      req.onupgradeneeded = () => {
        if (!req.result.objectStoreNames.contains("userSettings")) {
          req.result.createObjectStore("userSettings", { keyPath: "key" });
        }
      };
      req.onerror = () => reject(req.error);
      req.onsuccess = () => {
        const db = req.result;
        const tx = db.transaction("userSettings", "readwrite");
        const store = tx.objectStore("userSettings");
        const getReq = store.get("str");
        getReq.onsuccess = () => {
          const existing = (getReq.result && getReq.result.data) || {};
          Object.assign(existing, kv);
          store.put({ key: "str", data: existing });
        };
        tx.oncomplete = () => {
          db.close();
          resolve();
        };
        tx.onerror = () => reject(tx.error);
      };
    });
  }, entries);
}

(async () => {
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "besprited-wheel-test-"));
  const fixtureBytes = makeFixtureAseprite(tmp);
  const pageHtml = hostHtml(fixtureBytes.toString("base64"));

  const server = http.createServer((req, res) => {
    res.setHeader("Cross-Origin-Opener-Policy", "same-origin");
    res.setHeader("Cross-Origin-Embedder-Policy", "require-corp");
    res.setHeader("Cache-Control", "no-store");
    if (req.url === "/seed") {
      res.setHeader("Content-Type", "text/html; charset=utf-8");
      res.end("<!doctype html><meta charset='utf-8'><title>Seed</title>");
      return;
    }
    if (req.url === "/") {
      res.setHeader("Content-Type", "text/html; charset=utf-8");
      res.end(pageHtml);
      return;
    }
    const file = path.join(webDir, path.basename(req.url));
    if (!fs.existsSync(file)) {
      res.writeHead(404).end();
      return;
    }
    const mime = {
      ".wasm": "application/wasm",
      ".html": "text/html; charset=utf-8",
      ".js": "text/javascript; charset=utf-8",
    };
    res.setHeader("Content-Type", mime[path.extname(file)] || "application/octet-stream");
    fs.createReadStream(file).pipe(res);
  });

  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const baseUrl = `http://127.0.0.1:${server.address().port}`;

  let browser;
  try {
    browser = await chromium.launch({
      executablePath: chromeExecutable,
      args: ["--use-gl=angle", "--use-angle=swiftshader", "--enable-unsafe-swiftshader"],
    });

    // 1. FRESH BROWSER PROFILE: unmodified wheel zooms in (up) & out (down), centered on pointer,
    //    and normal wheel scrolling over panels leaves canvas zoom intact.
    {
      const freshContext = await browser.newContext({ viewport: { width: 920, height: 560 } });
      try {
        const page = await freshContext.newPage();
        await page.goto(baseUrl);
        const initialImg = await waitForOpenCapture(page);
        const initialSprite = measureSpriteBounds(initialImg);
        const initialCyan = measureColorBounds(initialImg, CYAN);
        assert.ok(initialSprite && initialCyan, "measured initial sprite and cyan marker");

        // Hover directly on the off-center cyan landmark near upper-left of sprite
        const px = initialCyan.centerX;
        const py = initialCyan.centerY;
        await page.mouse.move(px, py);
        await page.waitForTimeout(40);

        // Unmodified wheel UP (deltaY < 0) -> Zoom IN, centered on pointer (px, py)
        await page.mouse.wheel(0, -100);
        await page.waitForTimeout(120);
        const zoomedInImg = await capturePng(page);
        const zoomedInSprite = measureSpriteBounds(zoomedInImg);
        const zoomedInCyan = measureColorBounds(zoomedInImg, CYAN);

        assert.ok(
          zoomedInCyan.width > initialCyan.width,
          `Expected unmodified wheel UP to zoom IN (cyan width ${initialCyan.width} -> ${zoomedInCyan.width})`
        );
        // Pointer (px, py) stays anchored inside or within 1 source pixel of the zoomed cyan block,
        // while the sprite's bottom-right corner expands far away from (px, py).
        const tol = Math.ceil(zoomedInCyan.width / 8) + 2;
        assert.ok(
          px >= zoomedInCyan.minX - tol &&
            px <= zoomedInCyan.maxX + tol &&
            py >= zoomedInCyan.minY - tol &&
            py <= zoomedInCyan.maxY + tol,
          `Expected zoom IN to stay centered on pointer (${px},${py}), got cyan bounds [${zoomedInCyan.minX}..${zoomedInCyan.maxX}, ${zoomedInCyan.minY}..${zoomedInCyan.maxY}]`
        );

        // Unmodified wheel DOWN (deltaY > 0) -> Zoom OUT back to initial scale, centered on pointer
        await page.mouse.wheel(0, 100);
        await page.waitForTimeout(120);
        const zoomedOutImg = await capturePng(page);
        const zoomedOutCyan = measureColorBounds(zoomedOutImg, CYAN);
        const zoomedOutSprite = measureSpriteBounds(zoomedOutImg);
        assert.equal(
          zoomedOutCyan.width,
          initialCyan.width,
          `Expected unmodified wheel DOWN to zoom OUT back to ${initialCyan.width}, got ${zoomedOutCyan.width}`
        );

        // Sub-100px fractional wheel clicks (e.g. Linux 53px notches) also accumulate cleanly
        await page.mouse.wheel(0, -53);
        await page.mouse.wheel(0, -53);
        await page.waitForTimeout(120);
        const subNotchInCyan = measureColorBounds(await capturePng(page), CYAN);
        assert.ok(
          subNotchInCyan.width > zoomedOutCyan.width,
          `Expected accumulated -53px wheel clicks to zoom IN (${zoomedOutCyan.width} -> ${subNotchInCyan.width})`
        );
        await page.mouse.wheel(0, 53);
        await page.mouse.wheel(0, 53);
        await page.waitForTimeout(120);
        const subNotchOutImg = await capturePng(page);
        const subNotchOutCyan = measureColorBounds(subNotchOutImg, CYAN);
        assert.equal(subNotchOutCyan.width, zoomedOutCyan.width);

        // Normal scrolling over left Palette panel: scrolls palette without changing canvas zoom
        const beforePanelImg = subNotchOutImg;
        const paletteRegionHashBefore = hashRegion(beforePanelImg, 8, 70, 130, 260);
        await page.mouse.move(48, 150);
        await page.waitForTimeout(40);
        await page.mouse.wheel(0, 120);
        await page.mouse.wheel(0, 120);
        await page.waitForTimeout(120);
        const afterPanelImg = await capturePng(page);
        const afterPanelCyan = measureColorBounds(afterPanelImg, CYAN);
        const afterPanelSprite = measureSpriteBounds(afterPanelImg);
        const paletteRegionHashAfter = hashRegion(afterPanelImg, 8, 70, 130, 260);

        assert.equal(
          afterPanelCyan.width,
          zoomedOutCyan.width,
          "Scrolling over Palette panel must not change canvas zoom"
        );
        assert.equal(
          afterPanelSprite.minY,
          zoomedOutSprite.minY,
          "Scrolling over Palette panel must not pan canvas"
        );
        assert.notEqual(
          paletteRegionHashAfter,
          paletteRegionHashBefore,
          "Scrolling over Palette panel should scroll the palette swatches"
        );
        console.log("Fresh profile: unmodified wheel zoom in/out centered on pointer + panel scroll passed");
      } finally {
        await freshContext.close();
      }
    }

    // 2. EXPLICIT USER OVERRIDES PRESERVED IN PROFILE
    {
      const customContext = await browser.newContext({ viewport: { width: 920, height: 560 } });
      try {
        const reopened = await customContext.newPage();
        // User explicitly rebinds unmodified wheel back to WheelScrollV and WheelZoom to Ctrl
        const userKeysXml = [
          `<?xml version="1.0" encoding="utf-8"?>`,
          `<keyboard version="1">`,
          `  <actions>`,
          `    <key action="WheelZoom" shortcut="" removed="true" />`,
          `    <key action="WheelZoom" shortcut="Ctrl" />`,
          `    <key action="WheelScrollV" shortcut="Ctrl" removed="true" />`,
          `    <key action="WheelScrollV" shortcut="" />`,
          `  </actions>`,
          `</keyboard>`,
        ].join("\n");

        await seedProfileSettings(reopened, baseUrl, {
          "/home/web_user/.config/besprited/user.aseprite-keys": userKeysXml,
        });

        await reopened.goto(baseUrl);
        const baseImg = await waitForOpenCapture(reopened);
        const baseCyan = measureColorBounds(baseImg, CYAN);
        const baseSprite = measureSpriteBounds(baseImg);

        await reopened.mouse.move(baseSprite.centerX, baseSprite.centerY);
        await reopened.waitForTimeout(40);

        // Unmodified wheel now pans vertically (does NOT zoom!)
        await reopened.mouse.wheel(0, 100);
        await reopened.waitForTimeout(120);
        const pannedImg = await capturePng(reopened);
        const pannedCyan = measureColorBounds(pannedImg, CYAN);
        assert.ok(pannedCyan, "cyan landmark visible after vertical pan");
        assert.equal(
          pannedCyan.width,
          baseCyan.width,
          "Explicit user override to WheelScrollV must not zoom on unmodified wheel"
        );
        assert.notEqual(
          pannedCyan.minY,
          baseCyan.minY,
          "Explicit user override to WheelScrollV must pan vertically on unmodified wheel"
        );

        // And Ctrl+Wheel centered on pannedCyan zooms per the user's explicit override!
        await reopened.mouse.move(pannedCyan.centerX, pannedCyan.centerY);
        await reopened.frameLocator("#editor").locator("#canvas").focus();
        await reopened.keyboard.down("Control");
        await reopened.mouse.wheel(0, -100);
        await reopened.keyboard.up("Control");
        await reopened.waitForTimeout(120);
        const ctrlZoomImg = await capturePng(reopened);
        const ctrlZoomCyan = measureColorBounds(ctrlZoomImg, CYAN);
        assert.ok(
          ctrlZoomCyan && ctrlZoomCyan.width > pannedCyan.width,
          "Explicit user override WheelZoom=Ctrl must zoom when Control is held"
        );
        console.log("Explicit user override preservation across reload passed");
      } finally {
        await customContext.close();
      }
    }

    // 3. EXPLICIT PREFERENCE OVERRIDE: zoom_from_center_with_wheel = true
    {
      const centerZoomContext = await browser.newContext({ viewport: { width: 920, height: 560 } });
      try {
        const reopened = await centerZoomContext.newPage();
        await seedProfileSettings(reopened, baseUrl, {
          "/home/web_user/.config/besprited/besprited.ini":
            "[editor]\nzoom_from_center_with_wheel = true\n",
        });

        await reopened.goto(baseUrl);
        const baseImg = await waitForOpenCapture(reopened);
        const baseSprite = measureSpriteBounds(baseImg);
        const baseCyan = measureColorBounds(baseImg, CYAN);

        // Hover on the off-center cyan marker, then wheel UP once:
        // With zoom_from_center_with_wheel=true, sprite CENTER stays anchored while off-center cyan shifts away from pointer
        await reopened.mouse.move(baseCyan.centerX, baseCyan.centerY);
        await reopened.waitForTimeout(40);
        await reopened.mouse.wheel(0, -100);
        await reopened.waitForTimeout(120);
        const centeredImg = await capturePng(reopened);
        const centeredSprite = measureSpriteBounds(centeredImg);
        const centeredCyan = measureColorBounds(centeredImg, CYAN);

        assert.ok(centeredCyan && centeredCyan.width > baseCyan.width, "zoom_from_center_with_wheel still zooms in");
        // Unclipped upper-left of the sprite expands equally in X and Y from the sprite center (625, 361),
        // shifting the off-center cyan landmark up-left away from the mouse pointer (unlike pointer-centered zoom in Test 1).
        const scaleRatio = centeredCyan.width / baseCyan.width;
        const trueBaseSpriteSize = (128 / 8) * baseCyan.width;
        const expectedHalfGrowth = Math.round((trueBaseSpriteSize * (scaleRatio - 1)) / 2);
        assert.ok(
          Math.abs(baseSprite.minX - centeredSprite.minX - expectedHalfGrowth) <= 4 &&
            Math.abs(baseSprite.minY - centeredSprite.minY - expectedHalfGrowth) <= 4,
          `Expected zoom from center to expand upper-left symmetrically by ~${expectedHalfGrowth}px, got (${baseSprite.minX - centeredSprite.minX}, ${baseSprite.minY - centeredSprite.minY})`
        );
        assert.ok(
          baseCyan.centerX - centeredCyan.centerX >= 20 && baseCyan.centerY - centeredCyan.centerY >= 20,
          "Expected off-center cyan marker to move outward from center instead of staying pinned to pointer"
        );
        console.log("Explicit zoom_from_center_with_wheel preference override passed");
      } finally {
        await centerZoomContext.close();
      }
    }

    // 4. FRACTIONAL & HIDPI DPR (1.5x and 2.0x): single-notch unmodified wheel zoom
    //    triggers cleanly and stays centered on the CSS pointer in the main editor.
    for (const dpr of [1.5, 2]) {
      const hiDpiContext = await browser.newContext({
        viewport: { width: 920, height: 560 },
        deviceScaleFactor: dpr,
      });
      try {
        const dprPage = await hiDpiContext.newPage();
        await dprPage.goto(baseUrl);
        const baseImg = await waitForOpenCapture(dprPage);
        assert.equal(baseImg.width, Math.floor(920 * dpr), `DPR ${dpr} backing width`);
        assert.equal(baseImg.height, Math.floor(560 * dpr), `DPR ${dpr} backing height`);
        // Exclude the bottom-right Preview mini-window when measuring the main canvas landmark
        const mainRegion = {
          x0: 0,
          y0: 0,
          x1: Math.floor(baseImg.width * 0.62),
          y1: Math.floor(baseImg.height * 0.72),
        };
        const baseCyan = measureColorBounds(baseImg, CYAN, mainRegion);
        assert.ok(baseCyan, `DPR ${dpr} capture found main-editor cyan landmark`);
        const cssPerSurfaceX = 920 / baseImg.width;
        const cssPerSurfaceY = 560 / baseImg.height;
        await dprPage.mouse.move(
          baseCyan.centerX * cssPerSurfaceX,
          baseCyan.centerY * cssPerSurfaceY
        );
        await dprPage.waitForTimeout(60);
        await dprPage.mouse.wheel(0, -100);
        await dprPage.waitForTimeout(140);
        const zoomedImg = await capturePng(dprPage);
        const zoomedCyan = measureColorBounds(zoomedImg, CYAN, mainRegion);
        assert.ok(
          zoomedCyan && zoomedCyan.width > baseCyan.width,
          `DPR ${dpr} single-notch unmodified wheel up zoomed in (width ${baseCyan.width} -> ${zoomedCyan?.width})`
        );
        const tol = Math.ceil(zoomedCyan.width / 8) + 3;
        assert.ok(
          baseCyan.centerX >= zoomedCyan.minX - tol &&
            baseCyan.centerX <= zoomedCyan.maxX + tol &&
            baseCyan.centerY >= zoomedCyan.minY - tol &&
            baseCyan.centerY <= zoomedCyan.maxY + tol,
          `DPR ${dpr} pointer-centered zoom drifted: pointer=(${baseCyan.centerX},${baseCyan.centerY}) zoomed=[${zoomedCyan.minX}..${zoomedCyan.maxX},${zoomedCyan.minY}..${zoomedCyan.maxY}]`
        );
        console.log(`DPR ${dpr}x single-notch pointer-centered wheel zoom passed`);
      } finally {
        await hiDpiContext.close();
      }
    }
  } finally {
    if (browser) await browser.close();
    server.closeAllConnections?.();
    server.close();
    fs.rmSync(tmp, { recursive: true, force: true });
  }
})().catch((err) => {
  console.error(err);
  process.exitCode = 1;
});
