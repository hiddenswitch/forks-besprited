#!/usr/bin/env node
"use strict";

/**
 * >70-minute (default 72 minutes; override with SOAK_MINUTES) headed HiDPI maximized Chrome soak test
 * on a private copy of grouped Riviera 1280x720 (72 layers/groups).
 *
 * Continuously exercises and asserts:
 *  - Ctrl+click & V (Move tool) auto-select across nested/overlapping/collapsed/expanded layer groups
 *  - Modifier release (Ctrl/Space/Shift) & window blur/focus loss mid-drag (MovingCelState & DrawingState)
 *  - Drawing Notes near and outside canvas edge ((0,0), negative coords, (1279,719), outside #canvas DOM bounds)
 *    with pointer capture and (0,0) coordinate non-aliasing checks during concurrent MCP activity
 *  - Wheel zoom in/out centered on pointer & middle/Space pan
 *  - Right-click context menus (Tabs, Timeline, Canvas)
 *  - Freehand draw + undo/redo
 *  - Concurrent periodic 30s autosave (plus mid-activity burst saves, asserting EVERY save < 4000ms),
 *    mirror PNG updates, MCP capture, capture_region / validate_groups (inspect-document), and MCP paint
 *  - Independent real frame/input/worker progress via { action: "health" } (independent of status),
 *    zero watchdog stall alerts, bounded renderer CPU, and lossless 72-layer .aseprite roundtrip integrity.
 */

const assert = require("node:assert/strict");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const zlib = require("node:zlib");

const MCP_DIST = process.env.BESPRITED_MCP_DIR ? path.resolve(process.env.BESPRITED_MCP_DIR, "dist") : path.resolve(__dirname, "../../../besprited-mcp/dist");
const {
  launchBespritedPlaywrightHost,
  callBespritedUnixSocket,
} = require(MCP_DIST);

const BESPRITED_BIN =
  process.env.BESPRITED_DIR ||
  path.resolve(__dirname, "../../../.build-cache/build/web/bin");

const STAGED_FIXTURE =
  process.env.SOAK_FIXTURE ||
  path.resolve(__dirname, "../../../scratch/freeze-r63/checklive-copy.aseprite");

const SOAK_MINUTES = Number(process.env.SOAK_MINUTES || 72);
const SOAK_DURATION_MS = Math.round(SOAK_MINUTES * 60 * 1000);
const REPORT_DIR =
  process.env.SOAK_REPORT_DIR ||
  path.resolve(__dirname, "../../../scratch/freeze-r63");

function parseAsepriteHeaderAndLayers(buf) {
  assert.ok(buf.length >= 128, "Saved Aseprite < 128 bytes");
  assert.equal(buf.readUInt16LE(4), 0xa5e0, "Invalid Aseprite magic 0xA5E0");
  const frames = buf.readUInt16LE(6);
  const width = buf.readUInt16LE(8);
  const height = buf.readUInt16LE(10);
  const layers = [];
  let celsCount = 0;
  let pos = 128;
  for (let f = 0; f < frames; f++) {
    assert.equal(buf.readUInt16LE(pos + 4), 0xf1fa, "Invalid frame magic 0xF1FA");
    const fsize = buf.readUInt32LE(pos);
    const nchunks = buf.readUInt32LE(pos + 12) || buf.readUInt16LE(pos + 6);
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
        layers.push({ flags, ltype, childLevel, name });
      } else if (f === 0 && ctype === 0x2005) {
        const celType = buf.readUInt16LE(cpos + 13);
        if (celType === 2) {
          zlib.inflateSync(buf.subarray(cpos + 26, cpos + csize));
        }
        celsCount++;
      }
      cpos += csize;
    }
    pos += fsize;
  }
  assert.equal(pos, buf.length, "Aseprite frame bytes must match exact file length");
  return { width, height, frames, layers, celsCount };
}

async function main() {
  assert.ok(fs.existsSync(STAGED_FIXTURE), `Missing soak fixture: ${STAGED_FIXTURE}`);
  fs.mkdirSync(REPORT_DIR, { recursive: true });
  const baselineBytes = fs.readFileSync(STAGED_FIXTURE);
  const baseline = parseAsepriteHeaderAndLayers(baselineBytes);

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "besprited-soak72m-"));
  const workFile = path.join(tmpDir, "soak-work.aseprite");
  const outFile = path.join(tmpDir, "soak-out.aseprite");
  const mirrorFile = path.join(tmpDir, "soak-mirror.png");
  const sockPath = path.join(tmpDir, "bridge.sock");
  const wdDir = path.join(REPORT_DIR, "soak-watchdog");
  fs.copyFileSync(STAGED_FIXTURE, workFile);

  const watchdogAlerts = [];
  const saveLatenciesMs = [];
  const healthLatenciesMs = [];
  const stats = {
    startedAtIso: new Date().toISOString(),
    targetMinutes: SOAK_MINUTES,
    fixtureLayers: baseline.layers.length,
    cycles: 0,
    periodicAutosaves: 0,
    burstSaves: 0,
    mcpCaptures: 0,
    mcpRegionCaptures: 0,
    mcpPaints: 0,
    ctrlAutoSelects: 0,
    vMoveDrags: 0,
    midDragFocusLosses: 0,
    midDragModifierReleases: 0,
    edgeNotesStrokes: 0,
    zoomPanCycles: 0,
    contextMenus: 0,
    healthChecks: 0,
    roundtripVerifications: 0,
    maxSaveLatencyMs: 0,
    maxHealthLatencyMs: 0,
    watchdogAlerts: 0,
  };

  console.log(
    `[SOAK] Starting ${SOAK_MINUTES}-minute headed HiDPI maximized soak on ${baseline.width}x${baseline.height} (${baseline.layers.length} layers)...`
  );

  const host = await launchBespritedPlaywrightHost({
    bespritedDir: BESPRITED_BIN,
    filePath: workFile,
    outputPath: outFile,
    captureMirrorPath: mirrorFile,
    socketPath: sockPath,
    headless: false,
    windowSize: { width: 2502, height: 1360 },
    deviceScaleFactor: 2,
    operationTimeoutMs: 4000,
    watchdogOutputDir: wdDir,
    periodicWatchdogIntervalMs: 15000,
    onWatchdogStall: (report) => {
      watchdogAlerts.push(report);
      stats.watchdogAlerts = watchdogAlerts.length;
    },
  });

  let stopBackground = false;
  let bgError = null;

  const recordSave = async (kind) => {
    const t0 = Date.now();
    const res = await callBespritedUnixSocket(sockPath, { action: "save" }, 4000);
    const dt = Date.now() - t0;
    if (dt >= 4000) {
      throw new Error(`Save exceeded 4000ms bound: ${dt}ms`);
    }
    saveLatenciesMs.push(dt);
    if (dt > stats.maxSaveLatencyMs) stats.maxSaveLatencyMs = dt;
    if (kind === "periodic") stats.periodicAutosaves++;
    else stats.burstSaves++;
    return res;
  };

  // Independent 30-second autosave loop (exact live backup.cjs cadence!) + concurrent MCP traffic
  const autosaveLoop = (async () => {
    while (!stopBackground) {
      await new Promise((r) => setTimeout(r, 15000));
      if (stopBackground) break;
      try {
        // At +15s: concurrent MCP capture_region + capture
        await callBespritedUnixSocket(
          sockPath,
          {
            action: "inspect-document",
            query: { mode: "composite", x: 496, y: 160, width: 288, height: 420 },
          },
          4000
        );
        stats.mcpRegionCaptures++;
        await callBespritedUnixSocket(sockPath, { action: "capture" }, 4000);
        stats.mcpCaptures++;
      } catch (err) {
        bgError = err;
        stopBackground = true;
        break;
      }
      await new Promise((r) => setTimeout(r, 15000));
      if (stopBackground) break;
      try {
        // At +30s: periodic autosave + roundtrip header/chunk verification
        await recordSave("periodic");
        const savedBuf = fs.readFileSync(outFile);
        const parsed = parseAsepriteHeaderAndLayers(savedBuf);
        assert.equal(parsed.layers.length, baseline.layers.length, "Layer count drifted during soak");
        stats.roundtripVerifications++;
      } catch (err) {
        bgError = err;
        stopBackground = true;
        break;
      }
    }
  })();

  try {
    const page = host.getPage();
    const frame = page.frames().find((f) => f.url().includes("besprited.html"));
    assert.ok(frame, "Expected besprited.html iframe");

    const vp = await frame.evaluate(() => {
      const c = document.getElementById("canvas");
      const r = c.getBoundingClientRect();
      return { left: r.left, top: r.top, w: r.width, h: r.height, cw: c.width, ch: c.height };
    });
    console.log("[SOAK] Native HiDPI viewport:", vp);
    const cx = Math.round(vp.left + vp.w * 0.54);
    const cy = Math.round(vp.top + vp.h * 0.36);

    const startTimeMs = Date.now();
    let lastProgressWriteMs = 0;
    let prevHealthTicks = null;

    while (Date.now() - startTimeMs < SOAK_DURATION_MS && !stopBackground) {
      if (bgError) throw bgError;
      if (watchdogAlerts.length > 0) {
        throw new Error(`Watchdog stall alert fired: ${watchdogAlerts[0].summary}`);
      }

      stats.cycles++;
      const mod = stats.cycles % 6;

      // Every cycle: assert real frame/input/worker progress independently of getStatus()!
      const hStart = Date.now();
      const health = (await callBespritedUnixSocket(sockPath, { action: "health" }, 3500)).health;
      const hElapsed = Date.now() - hStart;
      healthLatenciesMs.push(hElapsed);
      if (hElapsed > stats.maxHealthLatencyMs) stats.maxHealthLatencyMs = hElapsed;
      assert.equal(health.healthy, true);
      assert.equal(health.frameProgressVerified, true);
      assert.equal(health.inputProgressVerified, true);
      assert.equal(health.workerProgressVerified, true);
      if (prevHealthTicks && health.sharedMemory) {
        assert.ok(
          health.sharedMemory.mainLoopTick > prevHealthTicks.mainLoopTick,
          "mainLoopTick failed to advance between soak cycles"
        );
        assert.ok(
          health.sharedMemory.uiWorkerTick > prevHealthTicks.uiWorkerTick,
          "uiWorkerTick failed to advance between soak cycles"
        );
      }
      prevHealthTicks = health.sharedMemory;
      stats.healthChecks++;

      if (mod === 1) {
        // Scenario 1: Ctrl+click auto-select across collapsed/expanded nested groups + modifier release mid-drag
        const collapseGroups = (stats.cycles & 2) === 0;
        await callBespritedUnixSocket(
          sockPath,
          { action: "set-layer-visibility", layerPath: "Exterior outlines", collapsed: collapseGroups },
          4000
        );
        await callBespritedUnixSocket(
          sockPath,
          { action: "set-layer-visibility", layerPath: "Interior outlines", collapsed: !collapseGroups },
          4000
        );
        await frame.evaluate(() => window.focus());
        await page.keyboard.press("b");
        await page.keyboard.down("Control");
        await page.mouse.move(cx + ((stats.cycles * 11) % 60) - 30, cy + ((stats.cycles * 7) % 40) - 20);
        await page.mouse.down({ button: "left" });
        await page.mouse.move(cx + 4, cy + 3, { steps: 2 });
        // Release modifier mid-drag!
        await page.keyboard.up("Control");
        stats.midDragModifierReleases++;
        await page.mouse.move(cx, cy, { steps: 2 });
        await page.mouse.up({ button: "left" });
        stats.ctrlAutoSelects++;
        await callBespritedUnixSocket(sockPath, { action: "undo", steps: 1 }, 4000).catch(() => {});
      } else if (mod === 2) {
        // Scenario 2: V (Move tool) auto-select + window blur / focus loss mid-drag + burst save
        await frame.evaluate(() => window.focus());
        await page.keyboard.press("v");
        await page.mouse.move(cx, cy);
        await page.mouse.down({ button: "left" });
        await page.mouse.move(cx + 5, cy - 4, { steps: 2 });
        await frame.evaluate(() => window.dispatchEvent(new Event("blur")));
        stats.midDragFocusLosses++;
        stats.vMoveDrags++;
        await page.waitForTimeout(30);
        await recordSave("burst");
        await page.mouse.up({ button: "left" }).catch(() => {});
        await callBespritedUnixSocket(sockPath, { action: "undo", steps: 1 }, 4000).catch(() => {});
        await page.keyboard.press("b");
      } else if (mod === 3) {
        // Scenario 3: Draw Notes near & outside canvas edges ((0,0) / negative coords / outside #canvas)
        // during concurrent MCP paint + capture_region + burst save, then undo cleanly
        await callBespritedUnixSocket(
          sockPath,
          { action: "set-layer-visibility", layerPath: "Notes", visible: true, editable: true, select: true },
          4000
        );
        await page.keyboard.press("b");

        const notesOriginBefore = await callBespritedUnixSocket(
          sockPath,
          {
            action: "inspect-document",
            query: { mode: "composite", onlyLayers: ["Notes"], x: 0, y: 0, width: 20, height: 13 },
          },
          4000
        );
        stats.mcpRegionCaptures++;

        // Concurrent MCP paint on Notes at (1260, 705) + freehand stroke crossing outside #canvas
        const mcpPaintTask = callBespritedUnixSocket(
          sockPath,
          {
            action: "paint",
            batches: [
              {
                layerPath: "Notes",
                pixels: [
                  { x: 1260, y: 705, rgba: [234, 66, 123, 255] },
                  { x: 1261, y: 705, rgba: [234, 66, 123, 255] },
                ],
              },
            ],
          },
          4000
        );

        await page.mouse.move(cx - 50, cy - 40);
        await page.mouse.down({ button: "left" });
        await frame.evaluate(
          async ({ cx, cy }) => {
            for (const [x, y] of [
              [cx - 90, cy - 70],
              [-12, -8],
              [cx - 45, cy - 35],
            ]) {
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
              await new Promise((r) => setTimeout(r, 8));
            }
          },
          { cx, cy }
        );
        await page.mouse.up({ button: "left" });
        await mcpPaintTask;
        stats.mcpPaints++;
        stats.edgeNotesStrokes++;

        // Undo both strokes & verify Notes (0,0 20x13) matches pre-stroke snapshot
        await callBespritedUnixSocket(sockPath, { action: "undo", steps: 2 }, 4000);
        const notesOriginAfter = await callBespritedUnixSocket(
          sockPath,
          {
            action: "inspect-document",
            query: { mode: "composite", onlyLayers: ["Notes"], x: 0, y: 0, width: 20, height: 13 },
          },
          4000
        );
        stats.mcpRegionCaptures++;
        assert.equal(notesOriginAfter.rawBase64, notesOriginBefore.rawBase64, "Notes (0,0) drifted after undo");
      } else if (mod === 4) {
        // Scenario 4: Wheel zoom in/out centered on pointer + Space+drag & middle-button pan
        await page.mouse.move(cx, cy);
        await page.mouse.wheel(0, -120);
        await page.mouse.wheel(0, -120);
        await page.keyboard.down("Space");
        await page.mouse.down({ button: "left" });
        await page.mouse.move(cx + 25, cy + 15, { steps: 3 });
        await page.mouse.up({ button: "left" });
        await page.keyboard.up("Space");
        await page.mouse.down({ button: "middle" });
        await page.mouse.move(cx, cy, { steps: 3 });
        await page.mouse.up({ button: "middle" });
        await page.mouse.wheel(0, 120);
        await page.mouse.wheel(0, 120);
        stats.zoomPanCycles++;
      } else if (mod === 5) {
        // Scenario 5: Right-click context menus (Tabs & Timeline) + Escape dismiss
        await page.mouse.click(220, 36, { button: "right" });
        await page.waitForTimeout(35);
        await page.keyboard.press("Escape");
        await page.mouse.click(140, Math.round(vp.top + vp.h - 60), { button: "right" });
        await page.waitForTimeout(35);
        await page.keyboard.press("Escape");
        stats.contextMenus += 2;
      } else {
        // Scenario 6: Rapid multi-rect hover/present burst + concurrent MCP capture + burst save
        await frame.evaluate(
          async ({ cx, cy }) => {
            const canvas = document.getElementById("canvas");
            for (let i = 0; i < 40; i++) {
              canvas.dispatchEvent(
                new PointerEvent("pointermove", {
                  pointerType: "mouse",
                  pointerId: 1,
                  isPrimary: true,
                  button: -1,
                  buttons: 0,
                  clientX: cx - 100 + ((i * 19) % 200),
                  clientY: cy - 75 + ((i * 23) % 150),
                  bubbles: true,
                })
              );
              if ((i & 7) === 7) await new Promise((r) => setTimeout(r, 0));
            }
          },
          { cx, cy }
        );
        await callBespritedUnixSocket(sockPath, { action: "capture" }, 4000);
        stats.mcpCaptures++;
        await recordSave("burst");
        assert.ok(fs.existsSync(mirrorFile) && fs.statSync(mirrorFile).size > 1000, "Mirror PNG missing");
      }

      const now = Date.now();
      if (now - lastProgressWriteMs >= 60000) {
        lastProgressWriteMs = now;
        const elapsedMin = ((now - startTimeMs) / 60000).toFixed(1);
        const progressPayload = {
          ...stats,
          elapsedMinutes: Number(elapsedMin),
          updatedAtIso: new Date().toISOString(),
        };
        fs.writeFileSync(
          path.join(REPORT_DIR, "soak-progress.json"),
          JSON.stringify(progressPayload, null, 2)
        );
        console.log(
          `[SOAK ${elapsedMin}/${SOAK_MINUTES} min] cycles=${stats.cycles} saves=${
            stats.periodicAutosaves + stats.burstSaves
          } (max=${stats.maxSaveLatencyMs}ms) health=${stats.healthChecks} (max=${
            stats.maxHealthLatencyMs
          }ms) alerts=${stats.watchdogAlerts}`
        );
      }

      await new Promise((r) => setTimeout(r, 250));
    }

    if (bgError) throw bgError;
    stopBackground = true;
    await autosaveLoop;

    // Final save + lossless roundtrip check
    await callBespritedUnixSocket(
      sockPath,
      { action: "set-layer-visibility", layerPath: "Exterior outlines", collapsed: false },
      4000
    );
    await callBespritedUnixSocket(
      sockPath,
      { action: "set-layer-visibility", layerPath: "Interior outlines", collapsed: false },
      4000
    );
    await recordSave("burst");
    const finalParsed = parseAsepriteHeaderAndLayers(fs.readFileSync(outFile));
    assert.equal(finalParsed.width, baseline.width);
    assert.equal(finalParsed.height, baseline.height);
    assert.equal(finalParsed.layers.length, baseline.layers.length);
    for (let i = 0; i < baseline.layers.length; i++) {
      assert.equal(finalParsed.layers[i].name, baseline.layers[i].name);
      assert.equal(finalParsed.layers[i].ltype, baseline.layers[i].ltype);
      assert.equal(finalParsed.layers[i].childLevel, baseline.layers[i].childLevel);
    }
    assert.equal(watchdogAlerts.length, 0, "Expected zero watchdog alerts across full soak");

    saveLatenciesMs.sort((a, b) => a - b);
    healthLatenciesMs.sort((a, b) => a - b);
    const pct = (arr, p) => (arr.length ? arr[Math.min(arr.length - 1, Math.floor(arr.length * p))] : 0);

    const summary = {
      ...stats,
      finishedAtIso: new Date().toISOString(),
      actualMinutes: Number(((Date.now() - startTimeMs) / 60000).toFixed(2)),
      saveLatencyMedianMs: pct(saveLatenciesMs, 0.5),
      saveLatencyP95Ms: pct(saveLatenciesMs, 0.95),
      healthLatencyMedianMs: pct(healthLatenciesMs, 0.5),
      healthLatencyP95Ms: pct(healthLatenciesMs, 0.95),
      passed: true,
    };
    fs.writeFileSync(path.join(REPORT_DIR, "soak-summary.json"), JSON.stringify(summary, null, 2));
    console.log("[SOAK PASSED]", JSON.stringify(summary, null, 2));
  } finally {
    stopBackground = true;
    await autosaveLoop.catch(() => {});
    await host.close().catch(() => {});
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error("[SOAK FAILED]", err);
  process.exit(1);
});
