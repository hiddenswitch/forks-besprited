// End-to-end Playwright + WASM verification of native Layer Groups:
// - Native read-write open (no conversion-required) for nested .aseprite groups
// - Timeline UI (Tab): indented tree rows, disclosure chevron click collapse/expand,
//   group eye icon hiding descendants, Ctrl+G (GroupLayers) & Ctrl+Shift+G (UngroupLayers)
// - MessagePort / MCP operations: list-layers, set-layer-visibility, paint by nested layerPath,
//   transactional undo, and pixel-perfect lossless .aseprite roundtrip vs Aseprite CLI.
"use strict";

const assert = require("node:assert/strict");
const { execFileSync } = require("node:child_process");
const fs = require("node:fs");
const http = require("node:http");
const os = require("node:os");
const path = require("node:path");
const zlib = require("node:zlib");

const extraModules = path.resolve(__dirname, "../../../besprited-mcp/node_modules");
if (fs.existsSync(extraModules) && !module.paths.includes(extraModules)) {
  module.paths.push(extraModules);
}

let chromium;
try {
  ({ chromium } = require("playwright"));
} catch {
  ({ chromium } = require("playwright-core"));
}
const { PNG } = require("pngjs");

const webDir = path.resolve(
  process.argv[2] || path.resolve(__dirname, "../../../.build-cache/build/web/bin")
);
const screenshotOutDir = process.env.SCREENSHOT_DIR || "";
const aseprite = process.env.ASEPRITE || "/home/administrator/.local/bin/aseprite";
const chromeExecutable =
  process.env.CHROMIUM || (fs.existsSync("/usr/bin/google-chrome") ? "/usr/bin/google-chrome" : undefined);

const NAVY = [24, 34, 62, 255];
const CYAN = [18, 224, 198, 255];
const GOLD = [255, 210, 64, 255];
const MAGENTA = [255, 40, 200, 255];

function makeLayerChunk({ flags = 3, layerType = 0, childLevel = 0, blendMode = 0, opacity = 255, name }) {
  const nameBuf = Buffer.from(name, "utf8");
  const size = 6 + 16 + 2 + nameBuf.length;
  const buf = Buffer.alloc(size);
  buf.writeUInt32LE(size, 0);
  buf.writeUInt16LE(0x2004, 4);
  buf.writeUInt16LE(flags, 6);
  buf.writeUInt16LE(layerType, 8);
  buf.writeUInt16LE(childLevel, 10);
  buf.writeUInt16LE(0, 12);
  buf.writeUInt16LE(0, 14);
  buf.writeUInt16LE(blendMode, 16);
  buf.writeUInt8(opacity, 18);
  nameBuf.copy(buf, 24);
  buf.writeUInt16LE(nameBuf.length, 22);
  return buf;
}

function makeCompressedCelChunk({ layerIndex, x = 0, y = 0, width, height, rgbaPixels, opacity = 255 }) {
  const compressed = zlib.deflateSync(rgbaPixels);
  const size = 6 + 16 + 4 + compressed.length;
  const buf = Buffer.alloc(size);
  buf.writeUInt32LE(size, 0);
  buf.writeUInt16LE(0x2005, 4);
  buf.writeUInt16LE(layerIndex, 6);
  buf.writeInt16LE(x, 8);
  buf.writeInt16LE(y, 10);
  buf.writeUInt8(opacity, 12);
  buf.writeUInt16LE(2, 13); // Compressed Image
  buf.writeInt16LE(0, 15);
  buf.writeUInt16LE(width, 22);
  buf.writeUInt16LE(height, 24);
  compressed.copy(buf, 26);
  return buf;
}

function buildNestedGroupAseprite(width = 64, height = 64) {
  const fillRect = (rgba, rx, ry, rw, rh, color) => {
    for (let y = ry; y < ry + rh; y++) {
      for (let x = rx; x < rx + rw; x++) {
        const idx = (y * width + x) * 4;
        rgba[idx] = color[0];
        rgba[idx + 1] = color[1];
        rgba[idx + 2] = color[2];
        rgba[idx + 3] = color[3];
      }
    }
  };

  const basePixels = Buffer.alloc(width * height * 4);
  fillRect(basePixels, 0, 0, width, height, NAVY);

  const cyanPixels = Buffer.alloc(width * height * 4);
  fillRect(cyanPixels, 8, 8, 16, 16, CYAN);

  const goldPixels = Buffer.alloc(width * height * 4);
  fillRect(goldPixels, 32, 32, 16, 16, GOLD);

  const topPixels = Buffer.alloc(width * height * 4);
  fillRect(topPixels, 2, 2, 4, 4, [240, 240, 250, 255]);

  // Pre-order file layer indices:
  // 0: Base (lvl 0, image)
  // 1: Outlines (lvl 0, group, op=0 with header flag 0x2 unset)
  // 2: Child Cyan (lvl 1, image)
  // 3: Subgroup (lvl 1, group, op=0)
  // 4: Deep Gold (lvl 2, image)
  // 5: Top (lvl 0, image)
  const chunks = [
    makeLayerChunk({ flags: 3, layerType: 0, childLevel: 0, opacity: 255, name: "Base" }),
    makeLayerChunk({ flags: 3, layerType: 1, childLevel: 0, opacity: 0, name: "Outlines" }),
    makeLayerChunk({ flags: 3, layerType: 0, childLevel: 1, opacity: 255, name: "Child Cyan" }),
    makeLayerChunk({ flags: 3, layerType: 1, childLevel: 1, opacity: 0, name: "Subgroup" }),
    makeLayerChunk({ flags: 3, layerType: 0, childLevel: 2, opacity: 255, name: "Deep Gold" }),
    makeLayerChunk({ flags: 3, layerType: 0, childLevel: 0, opacity: 255, name: "Top" }),
    makeCompressedCelChunk({ layerIndex: 0, width, height, rgbaPixels: basePixels }),
    makeCompressedCelChunk({ layerIndex: 2, width, height, rgbaPixels: cyanPixels }),
    makeCompressedCelChunk({ layerIndex: 4, width, height, rgbaPixels: goldPixels }),
    makeCompressedCelChunk({ layerIndex: 5, width, height, rgbaPixels: topPixels }),
  ];

  const chunksBody = Buffer.concat(chunks);
  const frameSize = 16 + chunksBody.length;
  const frameHeader = Buffer.alloc(16);
  frameHeader.writeUInt32LE(frameSize, 0);
  frameHeader.writeUInt16LE(0xf1fa, 4);
  frameHeader.writeUInt16LE(chunks.length, 6);
  frameHeader.writeUInt16LE(100, 8);
  frameHeader.writeUInt32LE(chunks.length, 12);

  const fileSize = 128 + frameSize;
  const header = Buffer.alloc(128);
  header.writeUInt32LE(fileSize, 0);
  header.writeUInt16LE(0xa5e0, 4);
  header.writeUInt16LE(1, 6); // 1 frame
  header.writeUInt16LE(width, 8);
  header.writeUInt16LE(height, 10);
  header.writeUInt16LE(32, 12); // RGBA
  header.writeUInt32LE(1, 14); // flag 1 = layer opacity valid (flag 2 group opacity UNSET)
  header.writeUInt16LE(100, 18);
  header.writeUInt8(1, 32); // pixel ratio 1:1
  header.writeUInt8(1, 33);

  return Buffer.concat([header, frameHeader, chunksBody]);
}

function countColorInPng(pngBuf, target, tol = 2, minX = 140) {
  const png = PNG.sync.read(pngBuf);
  let count = 0;
  for (let y = 0; y < png.height; y++) {
    for (let x = minX; x < png.width; x++) {
      const i = (y * png.width + x) * 4;
      if (
        Math.abs(png.data[i] - target[0]) <= tol &&
        Math.abs(png.data[i + 1] - target[1]) <= tol &&
        Math.abs(png.data[i + 2] - target[2]) <= tol
      ) {
        count++;
      }
    }
  }
  return count;
}

async function main() {
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "besprited-layer-groups-"));
  const fixturePath = path.join(tmp, "nested-groups.aseprite");
  const savedPath = path.join(tmp, "saved.aseprite");
  const refPngPath = path.join(tmp, "ref.png");
  const savedPngPath = path.join(tmp, "saved.png");

  const initialBytes = buildNestedGroupAseprite(64, 64);
  fs.writeFileSync(fixturePath, initialBytes);
  execFileSync(aseprite, ["-b", fixturePath, "--save-as", refPngPath]);
  const refPng = PNG.sync.read(fs.readFileSync(refPngPath));

  const hostHtml = `<!doctype html><style>*{margin:0}iframe{width:100vw;height:100vh;border:0;display:block}</style>
<iframe id="ed" src="/besprited.html"></iframe>
<script>
const iframe = document.getElementById("ed");
window.__conversionRequired = false;
window.__saves = [];
iframe.onload = () => {
  const { port1, port2 } = new MessageChannel();
  window.__op = (body) => new Promise((resolve, reject) => {
    const id = crypto.randomUUID();
    const timer = setTimeout(() => reject(new Error("Timed out awaiting " + body.action)), 20000);
    function receive({ data }) {
      if (!data || data.id !== id) return;
      clearTimeout(timer);
      port1.removeEventListener("message", receive);
      if (data.type === "operation-frame") {
        resolve({ type: "frame", bytes: Array.from(new Uint8Array(data.bytes)), data: data.data });
      } else if (data.type === "operation-result") {
        resolve({ type: "result", data: data.data });
      } else {
        reject(new Error(data.message || "Operation failed"));
      }
    }
    port1.addEventListener("message", receive);
    port1.postMessage({ type: "editor-operation", id, ...body });
  });
  port1.onmessage = ({ data }) => {
    if (data.type === "ready") {
      const raw = new Uint8Array(${JSON.stringify(Array.from(initialBytes))}).buffer;
      port1.postMessage({ type: "open", bytes: raw }, [raw]);
      window.__ready = true;
    } else if (data.type === "conversion-required") {
      window.__conversionRequired = true;
    } else if (data.type === "save" || data.type === "save-copy") {
      window.__saves.push({ kind: data.type, bytes: Array.from(new Uint8Array(data.bytes)) });
      port1.postMessage({ type: "saved", id: data.id });
    }
  };
  iframe.contentWindow.postMessage({ type: "besprited:connect" }, location.origin, [port2]);
};
</script>`;

  const mime = {
    ".html": "text/html; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".wasm": "application/wasm",
    ".data": "application/octet-stream",
  };
  const server = http.createServer((req, res) => {
    res.setHeader("Cross-Origin-Opener-Policy", "same-origin");
    res.setHeader("Cross-Origin-Embedder-Policy", "require-corp");
    if (req.url === "/") {
      res.setHeader("Content-Type", "text/html; charset=utf-8");
      res.end(hostHtml);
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

  const browser = await chromium.launch({
    headless: true,
    ...(chromeExecutable ? { executablePath: chromeExecutable } : {}),
    args: ["--disable-dev-shm-usage", "--enable-unsafe-swiftshader", "--use-gl=angle", "--use-angle=swiftshader"],
  });

  try {
    const page = await browser.newPage({ viewport: { width: 1280, height: 800 } });
    await page.goto(`http://127.0.0.1:${port}/`, { waitUntil: "domcontentloaded" });
    await page.waitForFunction(() => window.__ready === true, null, { timeout: 20000 });

    // Wait until document activates
    let initialCap;
    for (let i = 0; i < 50; i++) {
      try {
        initialCap = await page.evaluate(() => window.__op({ action: "capture" }));
        break;
      } catch {
        await page.waitForTimeout(100);
      }
    }
    assert.ok(initialCap, "Document failed to activate");
    assert.equal(await page.evaluate(() => window.__conversionRequired), false, "Must open in native save mode");

    // 1. Inspect nested layer tree
    const treeRes = await page.evaluate(() => window.__op({ action: "list-layers" }));
    const tree = treeRes.data;
    assert.equal(tree.layerCount, 6);
    assert.deepEqual(
      tree.layers.map((l) => `${l.kind}:${l.depth}:${l.path}`),
      [
        "image:0:Base",
        "image:1:Outlines/Child Cyan",
        "image:2:Outlines/Subgroup/Deep Gold",
        "group:1:Outlines/Subgroup",
        "group:0:Outlines",
        "image:0:Top",
      ]
    );

    const capBuf0 = Buffer.from(initialCap.bytes);
    const cyanCount0 = countColorInPng(capBuf0, CYAN);
    const goldCount0 = countColorInPng(capBuf0, GOLD);
    assert.ok(cyanCount0 > 50, `Expected visible CYAN square on canvas (got ${cyanCount0})`);
    assert.ok(goldCount0 > 50, `Expected visible GOLD square on canvas (got ${goldCount0})`);

    // 2. Press Tab to open the Timeline UI and verify visual disclosure chevron + eye clicks!
    const iframeEl = await page.locator("#ed").elementHandle();
    const frame = await iframeEl.contentFrame();
    await frame.locator("#canvas").click({ position: { x: 640, y: 300 } });
    await page.keyboard.press("Tab");
    await page.waitForTimeout(200);

    // At 1280x800 DPR=1, uiScale=2 -> ColorBar occupies x=0..138, Timeline starts at x=138.
    // Eye column: x=138..162 (center 150); depth-0 disclosure chevron: x=210..228 (center 219).
    // Scroll Timeline rows to top first so 'Outlines' row is completely visible.
    await page.mouse.move(219, 680);
    await page.mouse.wheel(0, -240);
    await page.waitForTimeout(80);

    const openTimelineCap = await page.evaluate(() => window.__op({ action: "capture" }));
    if (screenshotOutDir) {
      fs.mkdirSync(screenshotOutDir, { recursive: true });
      fs.writeFileSync(path.join(screenshotOutDir, "timeline-nested-open.png"), Buffer.from(openTimelineCap.bytes));
    }

    let collapsedByClick = false;
    let outlinesRowY = -1;
    for (const y of [684, 690, 696]) {
      await frame.locator("#canvas").hover({ position: { x: 219, y } });
      await page.waitForTimeout(40);
      if (y === 690 && screenshotOutDir) {
        const hoverCap = await page.evaluate(() => window.__op({ action: "capture" }));
        fs.writeFileSync(path.join(screenshotOutDir, "timeline-hover-chevron.png"), Buffer.from(hoverCap.bytes));
      }
      await frame.locator("#canvas").click({ position: { x: 219, y } });
      await page.waitForTimeout(60);
      const check = (await page.evaluate(() => window.__op({ action: "list-layers" }))).data;
      const outlines = check.layers.find((l) => l.path === "Outlines");
      if (outlines.collapsed) {
        collapsedByClick = true;
        outlinesRowY = y;
        break;
      }
    }
    assert.ok(collapsedByClick, "Clicking 'Outlines' disclosure chevron in Timeline UI must collapse the group!");

    const collapsedTimelineCap = await page.evaluate(() => window.__op({ action: "capture" }));
    if (screenshotOutDir) {
      fs.writeFileSync(
        path.join(screenshotOutDir, "timeline-nested-collapsed.png"),
        Buffer.from(collapsedTimelineCap.bytes)
      );
    }

    // Click the same disclosure chevron again to expand "Outlines"!
    await frame.locator("#canvas").click({ position: { x: 219, y: outlinesRowY } });
    await page.waitForTimeout(60);
    const afterExpand = (await page.evaluate(() => window.__op({ action: "list-layers" }))).data;
    assert.equal(
      afterExpand.layers.find((l) => l.path === "Outlines").collapsed,
      false,
      "Clicking disclosure chevron again must expand 'Outlines'"
    );

    // Click the eye icon (x=150) on the exact same "Outlines" row -> hides both Child Cyan and Subgroup/Deep Gold!
    await frame.locator("#canvas").click({ position: { x: 150, y: outlinesRowY } });
    await page.waitForTimeout(80);
    const afterEyeOffCap = await page.evaluate(() => window.__op({ action: "capture" }));
    const afterEyeOffTree = (await page.evaluate(() => window.__op({ action: "list-layers" }))).data;
    assert.equal(afterEyeOffTree.layers.find((l) => l.path === "Outlines").visible, false);
    assert.equal(afterEyeOffTree.layers.find((l) => l.path === "Outlines/Subgroup/Deep Gold").effectiveVisible, false);
    assert.equal(
      countColorInPng(Buffer.from(afterEyeOffCap.bytes), CYAN),
      0,
      "Hiding 'Outlines' group via Timeline eye click must hide Child Cyan on canvas"
    );
    assert.equal(
      countColorInPng(Buffer.from(afterEyeOffCap.bytes), GOLD),
      0,
      "Hiding 'Outlines' group via Timeline eye click must hide nested Subgroup/Deep Gold on canvas"
    );

    // Click the eye icon again to unhide "Outlines"!
    await frame.locator("#canvas").click({ position: { x: 150, y: outlinesRowY } });
    await page.waitForTimeout(80);
    const afterEyeOnCap = await page.evaluate(() => window.__op({ action: "capture" }));
    assert.ok(countColorInPng(Buffer.from(afterEyeOnCap.bytes), GOLD) > 50);

    // 3. Test Ctrl+G (GroupLayers) and Ctrl+Shift+G (UngroupLayers) in the browser editor!
    await page.evaluate(() => window.__op({ action: "set-layer-visibility", layerPath: "Top", select: true }));
    await frame.locator("#canvas").focus();
    await page.keyboard.down("Control");
    await page.keyboard.press("KeyG");
    await page.keyboard.up("Control");
    await page.waitForTimeout(100);
    const afterCtrlG = (await page.evaluate(() => window.__op({ action: "list-layers" }))).data;
    assert.equal(afterCtrlG.layerCount, 7, "Ctrl+G must wrap 'Top' in a new layer group");
    assert.ok(
      afterCtrlG.layers.some((l) => l.kind === "group" && l.name === "Group 1"),
      "Expected 'Group 1' created by Ctrl+G"
    );
    assert.ok(afterCtrlG.layers.some((l) => l.path === "Group 1/Top"));

    await page.keyboard.down("Control");
    await page.keyboard.down("Shift");
    await page.keyboard.press("KeyG");
    await page.keyboard.up("Shift");
    await page.keyboard.up("Control");
    await page.waitForTimeout(100);
    const afterUngroup = (await page.evaluate(() => window.__op({ action: "list-layers" }))).data;
    assert.equal(afterUngroup.layerCount, 6, "Ctrl+Shift+G must ungroup 'Group 1' back to 6 layers");
    assert.ok(afterUngroup.layers.some((l) => l.path === "Top"));

    // Undo both Group + Ungroup so undo stack returns to initial clean state
    await page.evaluate(() => window.__op({ action: "undo", steps: 2 }));

    // 4. Test nested paint by layerPath ("Outlines/Subgroup/Deep Gold") + save + undo roundtrip
    await page.evaluate((magenta) =>
      window.__op({
        action: "paint",
        layerPath: "Outlines/Subgroup/Deep Gold",
        pixels: [
          { x: 35, y: 35, rgba: magenta },
          { x: 36, y: 35, rgba: magenta },
        ],
      }),
      MAGENTA
    );
    const lastPaintSave = await page.evaluate(() => window.__saves.at(-1));
    assert.equal(lastPaintSave.kind, "save");
    fs.writeFileSync(savedPath, Buffer.from(lastPaintSave.bytes));
    execFileSync(aseprite, ["-b", savedPath, "--save-as", savedPngPath]);
    const paintedPng = PNG.sync.read(fs.readFileSync(savedPngPath));
    const p35 = (35 * 64 + 35) * 4;
    assert.deepEqual([...paintedPng.data.subarray(p35, p35 + 4)], MAGENTA);

    // Undo the paint and verify 0 differing pixels vs reference PNG
    await page.evaluate(() => window.__op({ action: "undo", steps: 1 }));
    const undoneSave = await page.evaluate(() => window.__saves.at(-1));
    assert.equal(undoneSave.kind, "save");
    fs.writeFileSync(savedPath, Buffer.from(undoneSave.bytes));
    execFileSync(aseprite, ["-b", savedPath, "--save-as", savedPngPath]);
    const undonePng = PNG.sync.read(fs.readFileSync(savedPngPath));
    let diff = 0;
    for (let i = 0; i < refPng.data.length; i++) {
      if (refPng.data[i] !== undonePng.data[i]) diff++;
    }
    assert.equal(diff, 0, "Expected 0 byte differences in rendered RGBA output after nested group roundtrip");
    console.log("browser_layer_groups.cjs: ALL NESTED GROUP UI, KEYBOARD, MCP & ROUNDTRIP TESTS PASSED");
  } finally {
    await browser.close();
    server.close();
    fs.rmSync(tmp, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
