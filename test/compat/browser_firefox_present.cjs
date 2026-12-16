// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
// Run under a timeout. A regression can block Firefox's content thread.
// xvfb-run -a node browser_firefox_present.cjs WEB_BIN MCP_DIST BOARD [OTHER_ASE ...]
"use strict";

const assert = require("node:assert/strict");
const fs = require("node:fs");
const http = require("node:http");
const path = require("node:path");
const { createHash } = require("node:crypto");
const { inflateSync } = require("node:zlib");

// A checkpoint interleaves cached cels and fresh compressed data. The worker
// must fix up every enclosing length, including frames after the first one.
function checkpointDigest(bytes) {
  // A cache eviction can change the compression level. Compare decompressed
  // pixels and metadata, validating the resulting lengths independently.
  const hash = createHash("sha256").update(bytes.subarray(4, 128));
  const depth = bytes.readUInt16LE(12) / 8;
  let frame = 128;
  for (let i = 0; i < bytes.readUInt16LE(6); i++) {
    assert.equal(bytes.readUInt16LE(frame + 4), 0xf1fa);
    hash.update(bytes.subarray(frame + 4, frame + 16));
    const end = frame + bytes.readUInt32LE(frame);
    assert.ok(end <= bytes.length);
    const chunks = bytes.readUInt32LE(frame + 12) || bytes.readUInt16LE(frame + 6);
    let pos = frame + 16;
    for (let j = 0; j < chunks; j++) {
      const next = pos + bytes.readUInt32LE(pos);
      assert.ok(next >= pos + 6 && next <= end);
      if (bytes.readUInt16LE(pos + 4) === 0x2005 && bytes.readUInt16LE(pos + 13) === 2) {
        const area = bytes.readUInt16LE(pos + 22) * bytes.readUInt16LE(pos + 24);
        const pixels = inflateSync(bytes.subarray(pos + 26, next));
        assert.equal(pixels.length, area * depth);
        hash.update(bytes.subarray(pos + 4, pos + 26)).update(pixels);
      } else hash.update(bytes.subarray(pos, next));
      pos = next;
    }
    assert.equal(pos, end);
    frame = end;
  }
  assert.equal(frame, bytes.length);
  return hash.digest("hex");
}

const [web, dist, ...files] = process.argv.slice(2);
assert.ok(files.length, "Supply a web bundle, bridge directory and private ASE copies");
module.paths.push(path.resolve(dist, "../node_modules"));
const { firefox } = require("playwright-core");
const names = ["/besprited.html", "/besprited.js", "/besprited.wasm", "/besprited.data"];
const types = ["text/html", "text/javascript", "application/wasm", "application/octet-stream"];
const assets = new Map(names.map((name, i) => [name, [types[i], path.join(web, name)]]));
assets.set("/bridge.js", ["text/javascript", path.join(dist, "browser.js")]);
const host = http.createServer((req, res) => {
  res.setHeader("Cross-Origin-Opener-Policy", "same-origin");
  res.setHeader("Cross-Origin-Embedder-Policy", "require-corp");
  if (req.url === "/") {
    res.setHeader("Content-Type", "text/html");
    return res.end(
      "<!doctype html><style>*{margin:0}iframe{border:0;width:100vw;height:100vh}</style>" +
        '<script>var exports={}</script><script src="/bridge.js"></script>'
    );
  }
  if (!assets.has(req.url)) return res.writeHead(404).end();
  const [mime, file] = assets.get(req.url);
  res.setHeader("Content-Type", mime);
  fs.createReadStream(file)
    .on("error", () => res.destroy())
    .pipe(res);
});

async function run() {
  await new Promise((resolve) => host.listen(0, "127.0.0.1", resolve));
  const browser = await firefox.launch({
    headless: false,
    firefoxUserPrefs: { "webgl.force-enabled": true },
  });
  try {
    const page = await browser.newPage({
      viewport: { width: 1260, height: 790 },
      deviceScaleFactor: Number(process.env.FIREFOX_DPR || 1),
    });
    page.on("console", (m) => console.log(m.text().slice(0, 160)));
    page.on("pageerror", (error) => console.error(error.message));
    await page.goto("http://127.0.0.1:" + host.address().port + "/");
    await page.evaluate(() => {
      window.tabs = [];
      window.show = (i) =>
        tabs.forEach((tab, n) => {
          tab.frame.hidden = i !== n;
        });
      window.exercise = async (index, action) => {
        const tab = tabs[index],
          start = performance.now();
        const result = await tab.editor.executeOperation({ action });
        if (!result.bytes?.byteLength) throw Error("Missing operation image");
        return Math.round(performance.now() - start);
      };
    });
    console.log("Firefox", browser.version());
    for (const file of files) {
      const bytes = fs.readFileSync(file);
      await page.evaluate(async (base64) => {
        show(-1);
        const frame = document.createElement("iframe");
        const loaded = new Promise((resolve) => (frame.onload = resolve));
        frame.src = "/besprited.html";
        document.body.append(frame);
        await loaded;
        const tab = { frame, uploads: 0, saves: 0 };
        tabs.push(tab);
        tab.editor = exports.connectBespritedIframe(frame, {
          initial: Uint8Array.from(atob(base64), (c) => c.charCodeAt(0)).buffer,
          operationTimeoutMs: 10000,
          onSave: ({ bytes }) => {
            const view = new DataView(bytes);
            if (
              view.byteLength < 128 ||
              view.getUint16(4, true) !== 0xa5e0 ||
              view.getUint32(0, true) !== bytes.byteLength
            )
              throw Error("Invalid ASE checkpoint");
            tab.checkpoint = bytes;
            return { revision: ++tab.saves };
          },
        });
        await tab.editor.waitUntilReady();
        for (let i = 0; ; i++) {
          try {
            await tab.editor.executeOperation({ action: "list-layers" });
            break;
          } catch (e) {
            if (i >= 100 || !/Activate the project|not open yet/i.test(String(e))) throw e;
            await new Promise((resolve) => setTimeout(resolve, 50));
          }
        }
        const w = frame.contentWindow;
        for (const prototype of [
          w.WebGLRenderingContext?.prototype,
          w.WebGL2RenderingContext?.prototype,
        ]) {
          if (!prototype) continue;
          const upload = prototype.texSubImage2D;
          prototype.texSubImage2D = function (...args) {
            tab.uploads++;
            if (tab.arm) {
              tab.arm = false;
              // The outer native presentation still owns the mutex here.
              // Model delivery of a queued worker callback in this window.
              console.log("Nested presentation requested");
              w.Module._scheduleImmediatePresent();
              tab.returned = true;
              console.log("Nested callback returned");
            }
            return upload.apply(this, args);
          };
        }
      }, bytes.toString("base64"));
    }
    const uploads = () => page.evaluate(() => tabs.map((t) => t.uploads));
    await page.waitForTimeout(600);
    const before = await uploads();
    await page.waitForTimeout(1500);
    console.log(
      "Idle uploads",
      (await uploads()).map((v, i) => v - before[i])
    );
    for (let i = 0; i < files.length; i++) {
      await page.evaluate((i) => show(i), i);
      const canvas = page.frameLocator("iframe").nth(i).locator("#canvas");
      await canvas.focus();
      if (fs.readFileSync(files[i]).readUInt16LE(6) > 1) {
        await page.keyboard.press("Enter");
        await page.waitForTimeout(1300);
        await page.keyboard.press("Enter");
      }
      await page.mouse.move(550, 350);
      if (!i)
        await page.evaluate(() => {
          tabs[0].arm = true;
        });
      await page.mouse.down({ button: "middle" });
      await page.mouse.move(620, 390, { steps: 16 });
      await page.mouse.up({ button: "middle" });
      await page.mouse.wheel(0, 90);
      await page.mouse.move(570, 365);
      await page.mouse.down();
      await page.mouse.move(590, 371, { steps: 8 });
      await page.mouse.up();
      const capture = await page.evaluate((i) => exercise(i, "capture"), i);
      const save = await page.evaluate((i) => exercise(i, "save"), i);
      const checkpoint = () => page.evaluate(async (i) => {
        const reader = new FileReader();
        const ready = new Promise((resolve, reject) => {
          reader.onload = () => resolve(reader.result.split(",")[1]);
          reader.onerror = () => reject(reader.error);
        });
        reader.readAsDataURL(new Blob([tabs[i].checkpoint]));
        return ready;
      }, i);
      const first = Buffer.from(await checkpoint(), "base64");
      const expected = checkpointDigest(first);
      const repeat = await page.evaluate((i) => exercise(i, "save"), i);
      const cached = Buffer.from(await checkpoint(), "base64");
      assert.equal(checkpointDigest(cached), expected, "Repeated save changed document content");
      const info = await page.evaluate(
        (i) => ({ saves: tabs[i].saves, returned: tabs[0].returned, uploads: tabs[i].uploads }),
        i
      );
      console.log(JSON.stringify({ i, capture, save, repeat, ...info }));
      assert.ok(info.returned && info.saves && info.uploads, "No callback, save or upload");
      assert.ok(save < 4000 && capture < 4000, "Slow capture or save");
    }
  } finally {
    await browser.close();
  }
}
run()
  .catch((e) => {
    console.error(e);
    process.exitCode = 1;
  })
  .finally(() => host.close());
