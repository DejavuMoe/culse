import assert from "node:assert/strict";
import { test } from "node:test";
import { STRIP_SLOTS, latencyGrid } from "../../src/latency.ts";

const TARGETS = [{ id: 1, name: "a" }, { id: 2, name: "b" }];
/** 24h of history whose hub clock sits 100 s into a 3600-second slot. */
const NOW = 3600 * 1000 + 100;
const hist = (pings, range = "24h") => ({ node_id: "n", range, now: NOW, fine: true, metrics: [], pings });

test("latencyGrid: 24 slots on whole multiples of the slot length, the last holding now", () => {
  const g = latencyGrid(hist([]), TARGETS);
  assert.equal(g.slot, 3600);
  assert.equal(g.start, 3600 * 1001 - 86400);
  assert.ok(g.start + (STRIP_SLOTS - 1) * g.slot <= NOW && NOW < g.start + STRIP_SLOTS * g.slot);
  assert.equal(g.rows.length, 2);
  for (const r of g.rows) {
    assert.equal(r.slots.length, STRIP_SLOTS);
    assert.deepEqual(r.all, { rtt: null, loss: 0, n: 0 });
  }
});

test("latencyGrid: a bucket's latency counts by the share of probes that answered", () => {
  const g0 = latencyGrid(hist([]), TARGETS);
  const ts = g0.start + 5 * g0.slot + 10;
  const g = latencyGrid(hist([
    { ts, target_id: 1, rtt_ms: 100, loss: 0 },
    { ts: ts + 60, target_id: 1, rtt_ms: 200, loss: 50 },
    { ts: ts + 120, target_id: 1, rtt_ms: 0, loss: 100 }
  ]), TARGETS);
  const s = g.rows[0].slots[5];
  assert.equal(s.n, 3);
  assert.equal(s.loss, 50);
  assert.ok(Math.abs(s.rtt - (100 * 1 + 200 * 0.5) / 1.5) < 1e-9, `weighted mean, a fully lost bucket ignored: ${s.rtt}`);
  assert.deepEqual(g.rows[0].all, s);
  assert.equal(g.rows[1].all.n, 0, "other targets are untouched");
});

test("latencyGrid: a slot whose buckets were all lost has no latency, and unknown targets or out-of-range buckets are ignored", () => {
  const g0 = latencyGrid(hist([]), TARGETS);
  const g = latencyGrid(hist([
    { ts: g0.start + 10, target_id: 2, rtt_ms: 0, loss: 100 },
    { ts: g0.start - 10, target_id: 2, rtt_ms: 50, loss: 0 },
    { ts: g0.start + 20, target_id: 9, rtt_ms: 50, loss: 0 }
  ]), TARGETS);
  assert.deepEqual(g.rows[1].slots[0], { rtt: null, loss: 100, n: 1 });
  assert.deepEqual(g.rows[1].all, { rtt: null, loss: 100, n: 1 });
});

test("latencyGrid: without the hub's now, the wall clock is used", () => {
  const g = latencyGrid({ ...hist([]), now: 0 }, TARGETS, NOW * 1000);
  assert.equal(g.now, NOW);
});

test("latencyGrid: a bucket without rtt_ms (the hub's fully lost bucket) counts as all lost", () => {
  const g0 = latencyGrid(hist([]), TARGETS);
  const ts = g0.start + 3 * g0.slot;
  const g = latencyGrid(hist([
    { ts, target_id: 1, loss: 100 },
    { ts: ts + 60, target_id: 1, rtt_ms: 80, loss: 0 },
    { ts: ts + 120, target_id: 2 }
  ]), TARGETS);
  assert.deepEqual(g.rows[0].slots[3], { rtt: 80, loss: 50, n: 2 });
  assert.deepEqual(g.rows[1].slots[3], { rtt: null, loss: 100, n: 1 });
});
