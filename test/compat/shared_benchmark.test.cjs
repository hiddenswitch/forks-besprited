// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
"use strict";
const { test } = require("node:test");
const assert = require("node:assert/strict");
const { checkRefresh } = require("./shared_benchmark.cjs");

test("Check both display readings and keep unpaced trials unmeasured", async () => {
  const fast = { medianRafHz: 119.98, p95IntervalMs: 8.34 };
  const slow = { medianRafHz: 60.01, p95IntervalMs: 16.67 };
  const readings = [
    fast,
    slow,
    { medianRafHz: 119.98, p95IntervalMs: 416.7 },
    { timedOut: true, samples: 15 },
  ];
  assert.equal(await checkRefresh(null, null), null);
  for (const start of readings) {
    for (const end of readings) {
      const result = await checkRefresh({ evaluate: async () => end }, start);
      assert.deepEqual(result, { ...start, end, supports120Hz: start === fast && end === fast });
    }
  }
});

test("Stop sampling a stalled display and cancel its outstanding frame", async () => {
  const { runInNewContext } = require("node:vm");
  const { measureDisplay } = require("./shared_benchmark.cjs");
  let frame, expire, cancelled;
  const reading = measureDisplay({
    evaluate: (fn) =>
      runInNewContext(`(${fn})()`, {
        requestAnimationFrame(callback) {
          frame = callback;
          return 13;
        },
        cancelAnimationFrame(id) {
          cancelled = id;
        },
        setTimeout(callback) {
          expire = callback;
        },
      }),
  });
  frame(0);
  frame(8.33);
  expire();
  assert.deepEqual({ ...(await reading) }, { timedOut: true, samples: 1 });
  assert.equal(cancelled, 13);
});
