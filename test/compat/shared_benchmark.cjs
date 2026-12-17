// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
// Start an isolated authority for a benchmark. Never accept a deployed URL or credentials.
"use strict";
const fs = require("node:fs");
const path = require("node:path");
const { spawn } = require("node:child_process");
const { createHash, randomBytes } = require("node:crypto");

exports.start = async function (dir, source, origin) {
  const mcp = path.resolve(process.env.BESPRITED_MCP_DIR, "dist");
  const { createDocumentBackend } = require(mcp);
  const bridge = fs.readFileSync(path.join(mcp, "browser.js"), "utf8");
  const board = path.join(dir, "workload.aseprite");
  fs.writeFileSync(board, source);
  const port = Number(process.env.TEST_DOCUMENT_PORT || 28796);
  const config = { documents: { board }, origins: [origin], principals: {} };
  // Saturate the isolated worker. Cached captures can exceed the production
  // limit of 120 requests/s even with only one operation in flight.
  config.requestsPerSecond = 4096;
  const endpoint = (name) => {
    const token = randomBytes(32).toString("hex");
    config.principals[createHash("sha256").update(token).digest("hex")] = {
      name,
      access: { board: ["read", "edit", "export"] },
    };
    return { token, document: "board", url: "ws://127.0.0.1:" + port };
  };
  const editor = endpoint("editor"),
    agent = endpoint("agent");
  const cfg = path.join(dir, "private.json");
  fs.writeFileSync(cfg, JSON.stringify(config), { mode: 0o600 });
  const proc = spawn(
    "python3",
    [
      "-B",
      path.resolve(__dirname, "../../server/documents.py"),
      process.env.DOCUMENT_WORKER,
      cfg,
      path.join(dir, "state"),
      "--port",
      String(port),
    ],
    { stdio: "inherit" },
  );
  let backend;
  try {
    for (let i = 0; i < 50; i++) {
      try {
        backend = await createDocumentBackend(agent);
        break;
      } catch (e) {
        if (proc.exitCode !== null || i === 49) throw e;
        await new Promise((r) => setTimeout(r, 100));
      }
    }
    return {
      async attach(page) {
        await page.addScriptTag({ content: "var exports={};\n" + bridge });
        await page.evaluate(async (endpoint) => {
          window.failures = [];
          const session = (window.session = await exports.connectDocumentIframe(
            document.querySelector("iframe"),
            {
              transport: "network",
              endpoint,
              onError: (error) => window.failures.push(error.message),
            },
          ));
          window.__op = (body) => session.editor.executeOperation(body);
          window.__ready = true;
        }, editor);
      },
      async execute(action) {
        return backend.executeOperation(action);
      },
      async close() {
        await backend.close();
        proc.kill();
      },
    };
  } catch (e) {
    proc.kill();
    throw e;
  }
};

// Measure browser scheduling separately from actual changes to the canvas.
exports.measureDisplay = async function (page) {
  return page.evaluate(async () => {
    const intervals = [];
    const complete = await new Promise((resolve) => {
      let last, frame;
      const timeout = setTimeout(() => {
        cancelAnimationFrame(frame);
        resolve(false);
      }, 5000);
      function sample(now) {
        if (last !== undefined) intervals.push(now - last);
        last = now;
        if (intervals.length === 120) {
          clearTimeout(timeout);
          resolve(true);
        } else frame = requestAnimationFrame(sample);
      }
      frame = requestAnimationFrame(sample);
    });
    if (!complete) return { timedOut: true, samples: intervals.length };
    intervals.sort((a, b) => a - b);
    return {
      medianRafHz: Number((1000 / intervals[60]).toFixed(2)),
      p95IntervalMs: Number(intervals[113].toFixed(2)),
    };
  });
};

// A display mode change can invalidate a paced trial even if its input timer
// kept dispatching 120 samples per second. Retain both readings for diagnosis.
exports.checkRefresh = async function (page, start) {
  if (!start) return null;
  const end = await exports.measureDisplay(page);
  // A nominal 120 Hz mode can still stall for hundreds of milliseconds.
  const supports120Hz = [start, end].every(
    ({ medianRafHz, p95IntervalMs }) => medianRafHz >= 119 && p95IntervalMs <= 1000 / 119
  );
  if (!supports120Hz) {
    console.warn("Display cadence failed the 120 Hz check. Exclude this trial from 120 Hz results.", { start, end });
  }
  return { ...start, end, supports120Hz };
};
