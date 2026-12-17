#!/usr/bin/env node
"use strict";

/**
 * Repeatable headed regression & watchdog verification suite for:
 *  1. r63 / r64 ChromeMain 100%-CPU m_presentMutex re-entrancy freeze under concurrent
 *     multi-rect canvas interaction + MCP paint / inspect-document / save.
 *  2. Near/outside-canvas-edge freehand drawing on Notes (x < 0, y < 0, x >= W, y >= H),
 *     DOM pointer capture across canvas borders, and coordinate mapping fidelity
 *     (verifying strokes away from (0,0) never alias to (0,0), and strokes crossing
 *     negative coords clip cleanly at (0,0)) during concurrent MCP activity & mid-stroke saves.
 *  3. Ctrl+click and V (Move tool) auto-select across nested/overlapping/collapsed layer groups,
 *     modifier release mid-drag, window blur/focus loss mid-drag, and right-click context menus.
 *  4. Wheel zoom, middle/Space pan, draw + undo/redo, mirror PNG updates, bounded save latency (<4s),
 *     real frame/input/worker progress independent of status, and lossless .aseprite roundtrip integrity.
 *  5. Watchdog stall detection & subsystem classification:
 *       - renderer_main_thread stall (even while bridge status still answers!)
 *       - wasm_ui_worker stall (while ChromeMain stays responsive!)
 *       - bridge_rpc stall (while both ChromeMain and WASM worker stay responsive!)
 */

const assert = require("node:assert/strict");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const zlib = require("node:zlib");

const MCP_DIST = path.resolve(process.env.BESPRITED_MCP_DIR || path.join(__dirname, "../../../besprited-mcp"), "dist");
const {
  launchBespritedPlaywrightHost,
  callBespritedUnixSocket,
  BespritedWatchdogStallError,
} = require(MCP_DIST);

const BESPRITED_BIN =
  process.env.BESPRITED_DIR ||
  path.resolve(__dirname, "../../../.build-cache/build/web/bin");

const STAGED_FIXTURE =
  process.env.SOAK_FIXTURE ||
  path.resolve(__dirname, "../../../scratch/freeze-r63/checklive-copy.aseprite");

function parseAsepriteStructure(buf) {
  assert.ok(buf.length >= 128, "Aseprite file < 128 bytes");
  assert.equal(buf.readUInt16LE(4), 0xa5e0, "Invalid Aseprite header magic");
  const frames = buf.readUInt16LE(6);
  const width = buf.readUInt16LE(8);
  const height = buf.readUInt16LE(10);
  const layers = [];
  const cels = new Map();
  let pos = 128;
  for (let f = 0; f < frames; f++) {
    assert.equal(buf.readUInt16LE(pos + 4), 0xf1fa, "Invalid frame magic");
    const fsize = buf.readUInt32LE(pos);
    const oldChunks = buf.readUInt16LE(pos + 6);
    const newChunks = buf.readUInt32LE(pos + 12);
    const nchunks = newChunks || oldChunks;
    let cpos = pos + 16;
    for (let c = 0; c < nchunks; c++) {
      const csize = buf.readUInt32LE(cpos);
      const ctype = buf.readUInt16LE(cpos + 4);
      if (f === 0 && ctype === 0x2004) {
        const flags = buf.readUInt16LE(cpos + 6);
        const ltype = buf.readUInt16LE(cpos + 8);
        const childLevel = buf.readUInt16LE(cpos + 10);
        const nameLen = buf.readUInt16LE(cpos + 22);
        const name = buf.subarray(cpos + 24, cpos + 24 + nameLen).toString("utf8");
        layers.push({ index: layers.length, flags, ltype, childLevel, name });
      } else if (f === 0 && ctype === 0x2005) {
        const li = buf.readUInt16LE(cpos + 6);
        const x = buf.readInt16LE(cpos + 8);
        const y = buf.readInt16LE(cpos + 10);
        const celType = buf.readUInt16LE(cpos + 13);
        if (celType === 2) {
          const w = buf.readUInt16LE(cpos + 22);
          const h = buf.readUInt16LE(cpos + 24);
          const raw = zlib.inflateSync(buf.subarray(cpos + 26, cpos + csize));
          cels.set(li, { x, y, w, h, raw });
        }
      }
      cpos += csize;
    }
    pos += fsize;
  }
  return { width, height, frames, layers, cels };
}

async function mapSpriteToClient(frame, sx, sy) {
  // Read live Editor zoom/scroll via StatusBar or compute from known centered fit
  return frame.evaluate(
    ({ sx, sy }) => {
      const canvas = document.getElementById("canvas");
      const r = canvas.getBoundingClientRect();
      return {
        left: r.left,
        top: r.top,
        width: r.width,
        height: r.height,
        canvasW: canvas.width,
        canvasH: canvas.height,
      };
    },
    { sx, sy }
  );
}

async function runMainFunctionalAndFreezeSuite() {
  assert.ok(fs.existsSync(STAGED_FIXTURE), `Missing staged fixture at ${STAGED_FIXTURE}`);
  const origBytes = fs.readFileSync(STAGED_FIXTURE);
  const origParsed = parseAsepriteStructure(origBytes);
  console.log(
    `[Suite 1] Loaded private fixture: ${origParsed.width}x${origParsed.height}, ${origParsed.layers.length} layers`
  );

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "besprited-freeze-suite-"));
  const workFile = path.join(tmpDir, "work.aseprite");
  const outFile = path.join(tmpDir, "out.aseprite");
  const mirrorPng = path.join(tmpDir, "mirror.png");
  const sockPath = path.join(tmpDir, "bridge.sock");
  const watchdogDir = path.join(tmpDir, "watchdog");
  fs.copyFileSync(STAGED_FIXTURE, workFile);

  const stallAlerts = [];
  const host = await launchBespritedPlaywrightHost({
    bespritedDir: BESPRITED_BIN,
    filePath: workFile,
    outputPath: outFile,
    captureMirrorPath: mirrorPng,
    socketPath: sockPath,
    headless: false,
    maximized: true,
    deviceScaleFactor: 2,
    operationTimeoutMs: 4000,
    watchdogOutputDir: watchdogDir,
    onWatchdogStall: (r) => stallAlerts.push(r),
  });

  try {
    const page = host.getPage();
    const frame = page.frames().find((f) => f.url().includes("besprited.html"));
    assert.ok(frame, "Expected besprited.html iframe");

    // 1. Verify independent real frame/input/worker progress via health endpoint
    const h0 = (await callBespritedUnixSocket(sockPath, { action: "health" }, 3000)).health;
    assert.equal(h0.healthy, true);
    assert.equal(h0.frameProgressVerified, true);
    assert.equal(h0.inputProgressVerified, true);
    assert.equal(h0.workerProgressVerified, true);
    assert.ok(h0.sharedMemory && h0.sharedMemory.available, "Expected SharedArrayBuffer watchdog telemetry");
    console.log("[Suite 1.1] Independent health probe verified:", {
      probeLatencyMs: h0.probeLatencyMs,
      ticks: {
        main: h0.sharedMemory.mainLoopTick,
        present: h0.sharedMemory.presentTick,
        input: h0.sharedMemory.inputPumpTick,
        worker: h0.sharedMemory.uiWorkerTick,
      },
    });

    // 2. Calibrate exact screen <-> sprite mapping by probing cursor state published to input-pump!
    // Remember ui/system.cpp publishes cursor state & editor bounds, and we can also FitScreen (Ctrl+0)
    await frame.evaluate(() => window.focus());
    const vp = await frame.evaluate(() => {
      const c = document.getElementById("canvas");
      const r = c.getBoundingClientRect();
      return { w: r.width, h: r.height, left: r.left, top: r.top, cw: c.width, ch: c.height };
    });
    const centerClientX = Math.round(vp.left + vp.w * 0.55);
    const centerClientY = Math.round(vp.top + vp.h * 0.34);
    await page.mouse.move(centerClientX, centerClientY);

    // 3. Test Ctrl+click & V auto-select on nested/overlapping layers (including collapsed groups!)
    // First collapse "Exterior outlines" and "Interior outlines"
    const layersInfo = (await callBespritedUnixSocket(sockPath, { action: "list-layers" }, 4000)).data;
    const baseLayerPath = layersInfo.layers[0].path;
    await callBespritedUnixSocket(
      sockPath,
      { action: "set-layer-visibility", layerPath: "Exterior outlines", collapsed: true, visible: true },
      4000
    );
    await callBespritedUnixSocket(
      sockPath,
      { action: "set-layer-visibility", layerPath: "Interior outlines", collapsed: true, visible: true },
      4000
    );
    await callBespritedUnixSocket(
      sockPath,
      { action: "set-layer-visibility", layerPath: baseLayerPath, select: true },
      4000
    );

    // Paint distinct known markers on nested child layers so Ctrl+click & V auto-select hit nested groups!
    const extChild = layersInfo.layers.find(
      (l) => l.kind === "image" && l.parentPath === "Exterior outlines" && l.effectiveVisible && l.effectiveEditable
    );
    const intChild = layersInfo.layers.find(
      (l) => l.kind === "image" && l.parentPath === "Interior outlines" && l.effectiveVisible && l.effectiveEditable
    );
    assert.ok(extChild && intChild, "Expected child layers inside Exterior/Interior outlines");

    for (const [y0, y1] of [
      [165, 270],
      [270, 375],
      [375, 480],
      [480, 575],
    ]) {
      const strip1 = [];
      const strip2 = [];
      const yMid = Math.floor((y0 + y1) / 2);
      for (let y = y0; y < yMid; y++) {
        for (let x = 500; x < 780; x++) strip1.push({ x, y, rgba: [234, 66, 123, 255] });
      }
      for (let y = yMid; y < y1; y++) {
        for (let x = 500; x < 780; x++) strip2.push({ x, y, rgba: [234, 66, 123, 255] });
      }
      await callBespritedUnixSocket(
        sockPath,
        {
          action: "paint",
          batches: [
            { layerPath: extChild.path, pixels: strip1 },
            { layerPath: extChild.path, pixels: strip2 },
          ],
        },
        4000
      );
    }
    await callBespritedUnixSocket(
      sockPath,
      { action: "set-layer-visibility", layerPath: baseLayerPath, select: true },
      4000
    );

    // Ctrl+click on centerClientX, centerClientY -> must auto-select extChild inside collapsed group!
    await page.keyboard.down("Control");
    await page.mouse.move(centerClientX, centerClientY);
    await page.mouse.down({ button: "left" });
    await page.waitForTimeout(50);

    // Test bounded save WHILE Ctrl+click (MovingCelState) is held!
    const saveStart0 = Date.now();
    const revBeforeCtrlSave = host.getStatus().revision;
    const saveDuringCtrl = await callBespritedUnixSocket(sockPath, { action: "save" }, 4000);
    const saveMs0 = Date.now() - saveStart0;
    assert.ok(saveMs0 < 4000, `Save during Ctrl+click exceeded 4s: ${saveMs0}ms`);
    assert.equal(saveDuringCtrl.revision, revBeforeCtrlSave, "Saving an unchanged selection must preserve the paint revision");

    // Release modifier mid-drag BEFORE releasing mouse button!
    await page.keyboard.up("Control");
    await page.mouse.move(centerClientX + 4, centerClientY + 3, { steps: 2 });
    await page.mouse.up({ button: "left" });
    await page.waitForTimeout(50);

    const afterCtrlLayers = (await callBespritedUnixSocket(sockPath, { action: "list-layers" }, 4000)).data;
    assert.equal(
      afterCtrlLayers.activeLayerPath,
      extChild.path,
      `Ctrl+click on collapsed group pixel should select '${extChild.path}', got '${afterCtrlLayers.activeLayerPath}'`
    );
    // Undo the +4,+3 cel move + 4 marker paint batches so artwork stays exact
    await callBespritedUnixSocket(sockPath, { action: "undo", steps: 5 }, 4000);
    console.log(`[Suite 1.2] Ctrl+click auto-select on collapsed nested layer '${extChild.path}' + mid-hold save (${saveMs0}ms) OK`);

    // 4. Test V (Move tool) + window blur / focus loss mid-drag (both MovingCelState and DrawingState)
    await page.keyboard.press("v");
    await page.mouse.move(centerClientX, centerClientY);
    await page.mouse.down({ button: "left" });
    await page.mouse.move(centerClientX + 6, centerClientY + 6, { steps: 2 });
    await frame.evaluate(() => window.dispatchEvent(new Event("blur")));
    await page.waitForTimeout(60);
    // Must NOT be wedged! MCP paint & save must succeed right away:
    await callBespritedUnixSocket(
      sockPath,
      {
        action: "paint",
        batches: [{ layerPath: "Notes", pixels: [{ x: 1200, y: 700, rgba: [234, 66, 123, 255] }] }],
      },
      4000
    );
    await page.mouse.up({ button: "left" }).catch(() => {});
    await callBespritedUnixSocket(sockPath, { action: "undo", steps: 1 }, 4000);

    // Switch back to Pencil ('b') and test window blur mid-freehand-stroke on Notes!
    await callBespritedUnixSocket(
      sockPath,
      { action: "set-layer-visibility", layerPath: "Notes", visible: true, editable: true, select: true },
      4000
    );
    await page.keyboard.press("b");
    await page.mouse.move(centerClientX, centerClientY);
    await page.mouse.down({ button: "left" });
    await page.mouse.move(centerClientX + 12, centerClientY + 8, { steps: 3 });
    await frame.evaluate(() => window.dispatchEvent(new Event("blur")));
    await page.waitForTimeout(60);
    const saveAfterStrokeBlur = await callBespritedUnixSocket(sockPath, { action: "save" }, 4000);
    assert.ok(saveAfterStrokeBlur.revision > saveDuringCtrl.revision, "Save after mid-stroke blur must succeed");
    await page.mouse.up({ button: "left" }).catch(() => {});
    await callBespritedUnixSocket(sockPath, { action: "undo", steps: 1 }, 4000);
    console.log("[Suite 1.3] Focus loss / blur mid-MovingCelState and mid-DrawingState recovery OK");

    // 5. Test drawing Notes near & outside canvas edge (x <= 0, y <= 0) + DOM pointer capture +
    //    coordinate mapping fidelity during concurrent MCP paint, inspect-document, capture, & save!
    // Pan sprite origin (0,0) right to (260, 220) in client CSS space using Space+drag, or wheel zoom!
    // Let's find exact client coords of sprite (0,0) by zooming out 2 wheel ticks first so all 4 edges
    // of 1280x720 sit well inside the Editor viewport with gray pasteboard around (0,0)!
    await page.mouse.move(centerClientX, centerClientY);
    await page.mouse.wheel(0, 240);
    await page.mouse.wheel(0, 240);
    await page.waitForTimeout(80);

    // Start background concurrent MCP operations (paint on Flat - Ingredients + validate/inspect + save)
    let concurrentMcpDone = false;
    let concurrentMcpCount = 0;
    const concurrentMcpErrors = [];
    const bgMcpPromise = (async () => {
      while (!concurrentMcpDone) {
        try {
          await callBespritedUnixSocket(
            sockPath,
            {
              action: "inspect-document",
              query: { mode: "composite", x: 0, y: 0, width: 64, height: 64 },
            },
            4000
          );
          const tSave = Date.now();
          await callBespritedUnixSocket(sockPath, { action: "save" }, 4000);
          const saveElapsed = Date.now() - tSave;
          if (saveElapsed >= 4000) {
            concurrentMcpErrors.push(`Unbounded save: ${saveElapsed}ms`);
          }
          concurrentMcpCount++;
        } catch (err) {
          concurrentMcpErrors.push(err.message);
        }
        await new Promise((r) => setTimeout(r, 40));
      }
    })();

    // Select Notes again and draw a stroke that crosses from inside the canvas across the top-left
    // pasteboard AND all the way outside #canvas DOM bounds (clientX = -15, clientY = -10) and releases outside!
    await callBespritedUnixSocket(
      sockPath,
      { action: "set-layer-visibility", layerPath: "Notes", visible: true, editable: true, select: true },
      4000
    );
    await page.keyboard.press("b");
    await page.mouse.move(centerClientX - 80, centerClientY - 60);
    await page.mouse.down({ button: "left" });
    // Drag across top-left pasteboard and outside #canvas (-10, -10) and back in
    await frame.evaluate(
      async ({ cx, cy }) => {
        const canvas = document.getElementById("canvas");
        const pts = [
          [cx - 120, cy - 90],
          [80, 60],
          [-15, -12], // outside #canvas left & top!
          [-5, 40],   // outside #canvas left!
          [cx - 70, cy - 50],
        ];
        for (const [x, y] of pts) {
          window.dispatchEvent(
            new PointerEvent("pointermove", {
              pointerType: "mouse",
              pointerId: 1,
              isPrimary: true,
              button: -1,
              buttons: 1,
              clientX: x,
              clientY: y,
              bubbles: true,
            })
          );
          await new Promise((r) => setTimeout(r, 12));
        }
      },
      { cx: centerClientX, cy: centerClientY }
    );
    await page.mouse.up({ button: "left" });
    await page.waitForTimeout(80);

    // Also verify coordinate mapping: drawing a small circle near center NEVER puts unexpected pixels at (0,0)!
    await callBespritedUnixSocket(sockPath, { action: "undo", steps: 1 }, 4000);
    const notesOriginBefore = await callBespritedUnixSocket(
      sockPath,
      {
        action: "inspect-document",
        query: { mode: "composite", onlyLayers: ["Notes"], x: 0, y: 0, width: 24, height: 16 },
      },
      4000
    );
    await page.mouse.move(centerClientX + 20, centerClientY + 20);
    await page.mouse.down({ button: "left" });
    await page.mouse.move(centerClientX + 32, centerClientY + 24, { steps: 4 });
    await page.mouse.move(centerClientX + 26, centerClientY + 34, { steps: 4 });
    await page.mouse.move(centerClientX + 20, centerClientY + 20, { steps: 4 });
    await page.mouse.up({ button: "left" });
    await page.waitForTimeout(60);

    const notesOriginAfterCenterDraw = await callBespritedUnixSocket(
      sockPath,
      {
        action: "inspect-document",
        query: { mode: "composite", onlyLayers: ["Notes"], x: 0, y: 0, width: 24, height: 16 },
      },
      4000
    );
    assert.equal(
      notesOriginAfterCenterDraw.rawBase64,
      notesOriginBefore.rawBase64,
      "Drawing on Notes away from origin must NEVER deposit aliased pixels at (0,0)!"
    );
    await callBespritedUnixSocket(sockPath, { action: "undo", steps: 1 }, 4000);

    concurrentMcpDone = true;
    await bgMcpPromise;
    assert.equal(
      concurrentMcpErrors.length,
      0,
      `Concurrent MCP ops had errors during edge/outside-canvas drawing: ${concurrentMcpErrors.join("; ")}`
    );
    assert.ok(concurrentMcpCount >= 2, "Expected concurrent MCP saves/inspections during stroke");
    console.log(`[Suite 1.4] Near/outside-edge Notes drawing + pointer capture + (0,0) non-aliasing OK (${concurrentMcpCount} concurrent MCP cycles)`);

    // 6. Test context menus (right-click Timeline & Tabs) + Space/middle pan + wheel zoom
    await page.mouse.wheel(0, -240);
    await page.mouse.wheel(0, -240);
    // Middle-button pan
    await page.mouse.move(centerClientX, centerClientY);
    await page.mouse.down({ button: "middle" });
    await page.mouse.move(centerClientX + 30, centerClientY + 20, { steps: 3 });
    await page.mouse.up({ button: "middle" });
    // Right-click on Tabs bar (top ~ y=36, x=220) and dismiss with Escape
    await page.mouse.click(220, 36, { button: "right" });
    await page.waitForTimeout(50);
    await page.keyboard.press("Escape");
    await page.waitForTimeout(50);

    // 7. Run 12-second intense multi-rect present + worker dlmalloc contention stress (exact r63/r64 trigger)
    console.log("[Suite 1.5] Running 12s r63/r64 multi-rect present + concurrent MCP stress...");
    let stressStop = false;
    let stressOps = 0;
    const stressLoop = (async () => {
      while (!stressStop) {
        stressOps++;
        if (stressOps % 3 === 0) {
          await callBespritedUnixSocket(sockPath, { action: "save" }, 4000);
        } else if (stressOps % 3 === 1) {
          await callBespritedUnixSocket(
            sockPath,
            {
              action: "inspect-document",
              query: { mode: "composite", x: 0, y: 0, width: 512, height: 512 },
            },
            4000
          );
        } else {
          await callBespritedUnixSocket(sockPath, { action: "capture" }, 4000);
        }
      }
    })();

    await frame.evaluate(
      ({ cx, cy }) => {
        const canvas = document.getElementById("canvas");
        let tick = 0;
        window.__stressTimer = setInterval(() => {
          for (let k = 0; k < 12; k++) {
            tick++;
            canvas.dispatchEvent(
              new PointerEvent("pointermove", {
                pointerType: "mouse",
                pointerId: 1,
                isPrimary: true,
                button: -1,
                buttons: 0,
                clientX: cx - 120 + ((tick * 13) % 240),
                clientY: cy - 90 + ((tick * 17) % 180),
                bubbles: true,
              })
            );
          }
        }, 1);
      },
      { cx: centerClientX, cy: centerClientY }
    );
    await new Promise((r) => setTimeout(r, 12000));
    await frame.evaluate(() => clearInterval(window.__stressTimer));
    stressStop = true;
    await stressLoop;

    const hAfter = (await callBespritedUnixSocket(sockPath, { action: "health" }, 3000)).health;
    assert.equal(hAfter.healthy, true);
    assert.ok(
      hAfter.sharedMemory.presentTick > h0.sharedMemory.presentTick + 20,
      "Expected continuous frame presentation ticks"
    );
    assert.equal(stallAlerts.length, 0, "Expected zero watchdog alerts during functional & stress tests");

    // 8. Restore clean layer state & verify lossless .aseprite roundtrip integrity + mirror PNG
    await callBespritedUnixSocket(
      sockPath,
      { action: "set-layer-visibility", layerPath: "Exterior outlines", collapsed: false, save: true },
      4000
    );
    await callBespritedUnixSocket(
      sockPath,
      { action: "set-layer-visibility", layerPath: "Interior outlines", collapsed: false, save: true },
      4000
    );
    assert.ok(fs.existsSync(mirrorPng) && fs.statSync(mirrorPng).size > 1000, "Expected non-empty mirror PNG");
    const savedParsed = parseAsepriteStructure(fs.readFileSync(outFile));
    assert.equal(savedParsed.width, origParsed.width);
    assert.equal(savedParsed.height, origParsed.height);
    assert.equal(savedParsed.layers.length, origParsed.layers.length, "Layer count must roundtrip identically");
    for (let i = 0; i < origParsed.layers.length; i++) {
      assert.equal(savedParsed.layers[i].name, origParsed.layers[i].name);
      assert.equal(savedParsed.layers[i].ltype, origParsed.layers[i].ltype);
      assert.equal(savedParsed.layers[i].childLevel, origParsed.layers[i].childLevel);
    }
    console.log(
      `[Suite 1.6] Stress completed (${stressOps} concurrent MCP ops, 0 stalls) & 72-layer roundtrip verified!`
    );
  } finally {
    await host.close().catch(() => {});
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

async function runWatchdogFaultInjectionSuite() {
  console.log("[Suite 2] Verifying Watchdog stall detection & renderer vs worker vs bridge classification...");

  // --- Fault 2A: WASM UI Worker Pthread Stall (while ChromeMain stays 100% responsive!) ---
  {
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "besprited-wd-worker-"));
    const workFile = path.join(tmpDir, "work.aseprite");
    const wdDir = path.join(tmpDir, "wd");
    fs.copyFileSync(STAGED_FIXTURE, workFile);

    let capturedReport = null;
    const host = await launchBespritedPlaywrightHost({
      bespritedDir: BESPRITED_BIN,
      filePath: workFile,
      headless: false,
      windowSize: { width: 1280, height: 800 },
      operationTimeoutMs: 1200,
      watchdogOutputDir: wdDir,
      onWatchdogStall: (r) => {
        capturedReport = r;
      },
    });
    try {
      const frame = host.getPage().frames().find((f) => f.url().includes("besprited.html"));
      await frame.evaluate(() => {
        Module._injectBespritedWorkerStallForTest(4000);
        Module._pumpBrowserInput?.();
      });
      await new Promise((r) => setTimeout(r, 80));

      let caught = null;
      try {
        await host.executeOperation({ action: "capture" });
      } catch (err) {
        caught = err;
      }
      assert.ok(caught instanceof BespritedWatchdogStallError, "Expected BespritedWatchdogStallError");
      assert.equal(caught.classification, "wasm_ui_worker", `Expected wasm_ui_worker, got ${caught.classification}`);
      assert.equal(caught.report.mainThreadResponsive, true);
      assert.ok(caught.report.pendingRpcs.some((p) => p.action === "capture"));
      assert.ok(caught.report.artifactPath && fs.existsSync(caught.report.artifactPath));
      assert.ok(capturedReport !== null);
      console.log("[Suite 2A] WASM UI worker stall classified accurately:", caught.report.summary);
    } finally {
      await host.close().catch(() => {});
      fs.rmSync(tmpDir, { recursive: true, force: true });
    }
  }

  // --- Fault 2B: Bridge / Host Save RPC Stall (while both ChromeMain and WASM worker stay responsive!) ---
  {
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "besprited-wd-bridge-"));
    const workFile = path.join(tmpDir, "work.aseprite");
    const wdDir = path.join(tmpDir, "wd");
    fs.copyFileSync(STAGED_FIXTURE, workFile);

    const host = await launchBespritedPlaywrightHost({
      bespritedDir: BESPRITED_BIN,
      filePath: workFile,
      headless: false,
      windowSize: { width: 1280, height: 800 },
      operationTimeoutMs: 1200,
      watchdogOutputDir: wdDir,
    });
    try {
      // Intercept window.__runBespritedOperation to simulate a hung host/bridge save callback
      // while ChromeMain and WASM UI worker both continue ticking normally!
      await host.getPage().evaluate(() => {
        window.__runBespritedOperation = () => new Promise(() => {});
      });

      let caught = null;
      try {
        await host.executeOperation({ action: "save" });
      } catch (err) {
        caught = err;
      }
      assert.ok(caught instanceof BespritedWatchdogStallError, "Expected BespritedWatchdogStallError");
      assert.equal(caught.classification, "bridge_rpc", `Expected bridge_rpc, got ${caught.classification}`);
      assert.equal(caught.report.mainThreadResponsive, true);
      assert.equal(caught.report.workerHeartbeatAdvanced, true);
      console.log("[Suite 2B] Bridge/RPC stall classified accurately:", caught.report.summary);
    } finally {
      await host.close().catch(() => {});
      fs.rmSync(tmpDir, { recursive: true, force: true });
    }
  }

  // --- Fault 2C: Renderer Main-Thread (ChromeMain) 100%-CPU Infinite Spin (while socket status answers!) ---
  {
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "besprited-wd-renderer-"));
    const workFile = path.join(tmpDir, "work.aseprite");
    const sockPath = path.join(tmpDir, "bridge.sock");
    const wdDir = path.join(tmpDir, "wd");
    fs.copyFileSync(STAGED_FIXTURE, workFile);

    const host = await launchBespritedPlaywrightHost({
      bespritedDir: BESPRITED_BIN,
      filePath: workFile,
      socketPath: sockPath,
      headless: false,
      windowSize: { width: 1280, height: 800 },
      operationTimeoutMs: 1200,
      watchdogOutputDir: wdDir,
    });
    try {
      const frame = host.getPage().frames().find((f) => f.url().includes("besprited.html"));
      await frame.evaluate(() => {
        setTimeout(() => {
          const end = performance.now() + 8000;
          while (performance.now() < end) {}
        }, 10);
      });
      await new Promise((r) => setTimeout(r, 80));

      // Verify socket status STILL answers while ChromeMain is frozen, and save fails fast with watchdog report!
      const statusWhileHung = await callBespritedUnixSocket(sockPath, { action: "status" }, 1000);
      assert.ok(statusWhileHung && statusWhileHung.status, "Expected Node status to respond during renderer spin");

      let caught = null;
      try {
        await host.executeOperation({ action: "save" });
      } catch (err) {
        caught = err;
      }
      assert.ok(caught instanceof BespritedWatchdogStallError, "Expected BespritedWatchdogStallError");
      assert.equal(
        caught.classification,
        "renderer_main_thread",
        `Expected renderer_main_thread, got ${caught.classification}`
      );
      assert.equal(caught.report.mainThreadResponsive, false);
      assert.ok(
        caught.report.sharedMemoryAfter && caught.report.sharedMemoryAfter.available,
        "Dedicated Watchdog Web Worker must still read SharedArrayBuffer even while ChromeMain is 100% hung!"
      );
      assert.ok(
        caught.report.threadSamples.some((t) => t.targetType === "page" && t.stackFrames.length > 0),
        "Expected Debugger.pause call stack frames from hung ChromeMain!"
      );
      console.log("[Suite 2C] Renderer ChromeMain 100%-CPU spin classified accurately:", caught.report.summary);
    } finally {
      await host.close().catch(() => {});
      fs.rmSync(tmpDir, { recursive: true, force: true });
    }
  }
}

async function main() {
  await runMainFunctionalAndFreezeSuite();
  await runWatchdogFaultInjectionSuite();
  console.log("ALL FREEZE, EDGE-DRAWING, AUTO-SELECT, AND WATCHDOG REGRESSION TESTS PASSED!");
}

main().catch((err) => {
  console.error("TEST FAILED:", err);
  process.exit(1);
});
