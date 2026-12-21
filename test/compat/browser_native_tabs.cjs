// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
// Run under an external timeout. Pass WEB_BIN, WORKER, MCP_DIR, SCRATCH.
"use strict";
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const { execFileSync } = require("node:child_process");
const [bundle, worker, mcp, scratch] = process.argv.slice(2).map((p) => path.resolve(p));
const { chromium } = require(require.resolve("playwright-core", { paths: [mcp] }));
const dir = fs.mkdtempSync(path.join(scratch, "native-tabs-"));

function link(name, readOnly) {
  const options = {
    file: path.join(dir, name),
    width: 32,
    height: 32,
    actor: "browser",
    frontend: true,
    readOnly,
    bundle,
    worker,
    bridge: path.join(mcp, "dist/browser.js"),
  };
  const result = execFileSync(
    "python3",
    ["-B", path.resolve(__dirname, "../../server/managed.py")],
    {
      input: JSON.stringify(options),
      timeout: 15000,
      env: {
        ...process.env,
        BESPRITED_STATE_DIR: path.join(dir, "state"),
        BESPRITED_IDLE_SECONDS: "10",
      },
    },
  );
  const { origin, document, token } = JSON.parse(result);
  return origin + "/local#" + new URLSearchParams({ document, name, token });
}

async function run() {
  const browser = await chromium.launch({
    executablePath: process.env.CHROMIUM || "/usr/bin/google-chrome",
    args: ["--use-angle=swiftshader", "--enable-webgl"],
  });
  try {
    const page = await browser.newPage({ viewport: { width: 1140, height: 760 } });
    page.setDefaultTimeout(12000);
    const ready = async (name) => {
      await page.waitForFunction(
        (name) =>
          sessions.get(active)?.opened &&
          document.title.startsWith(name) &&
          document.querySelector("header").hasAttribute("native"),
        name,
      );
      await page.waitForTimeout(300);
    };
    await page.goto(link("Board.aseprite", false));
    await ready("Board");
    const second = link("Components.aseprite", true);
    page.once("dialog", (d) => d.accept(second));
    await page.keyboard.press("Shift+F10");
    await page.click("#join");
    await ready("Components");
    assert.deepEqual(
      await page.evaluate(() => Array.from(sessions.values(), (entry) => entry.canEdit)),
      [true, false],
    );
    const strip = async (name) =>
      page.screenshot({
        path: path.join(dir, name + ".png"),
        clip: { x: 0, y: 0, width: 1140, height: 90 },
      });
    await strip("readonly");
    await page.mouse.click(80, 42);
    await ready("Board");
    await strip("writable");
    await page.evaluate(async () => {
      const tab = sessions.get(active);
      await tab.session.submit({
        action: "paint",
        native: true,
        frame: 0,
        pixels: [[0, 3, 4, 0xff332211]],
      });
    });
    await page.keyboard.press("Control+s");
    await page.waitForFunction(() => sessions.get(active).progress.saved === 1);
    assert.equal(await page.evaluate(() => sessions.get(active).progress.pending), 0);
    await page.mouse.click(390, 42, { button: "right" });
    await ready("Components");
    await page.waitForSelector("header.popup");
    await page.keyboard.press("Escape");
    await page.mouse.click(390, 42, { button: "middle" });
    await ready("Board");
    assert.deepEqual(
      await page.evaluate(() => [sessions.size, sessions.get(active).session.editor.getRevision()]),
      [1, 1],
    );
    console.log(
      "Native tab selection, Ctrl+S export, menu, middle close and retained editor passed",
      dir,
    );
  } finally {
    await browser.close();
  }
}
run().catch((e) => {
  console.error(
    e.message.split("\n")[0],
    e.stack.split("\n").filter((line) => line.includes("browser_native_tabs.cjs")),
  );
  process.exitCode = 1;
});
