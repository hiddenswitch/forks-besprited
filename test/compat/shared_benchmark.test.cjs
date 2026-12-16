// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
"use strict";
const { test } = require("node:test");
const assert = require("node:assert/strict");
const { checkRefresh } = require("./shared_benchmark.cjs");

test("Check both display readings and keep unpaced trials unmeasured", async () => {
  const fast = { medianRafHz: 119.98, p95IntervalMs: 8.34 };
  const slow = { medianRafHz: 60.01, p95IntervalMs: 16.67 };
  assert.equal(await checkRefresh(null, null), null);
  for (const start of [fast, slow]) {
    for (const end of [fast, slow]) {
      const result = await checkRefresh({ evaluate: async () => end }, start);
      assert.deepEqual(result, { ...start, end, supports120Hz: start === fast && end === fast });
    }
  }
});
