import assert from "node:assert/strict";
import { test } from "node:test";
import { PING_POINTS, createTrail, recordState, ringAt } from "../../src/live.ts";

const ring = (r) => Array.from({ length: r.len }, (_, i) => ringAt(r, i));

/** A hub state with one node and one 30-second ping target; `hist` makes it look like /api/state. */
function state(ts, { rtt = 40, ok = true, hist, online = true, rx = 1000, tx = 500 } = {}) {
  return {
    is_admin: false,
    server_ts: ts,
    site: { title: "t", theme: "auto", globe_open: true },
    ping_targets: [{ id: 1, name: "a", interval_sec: 30 }],
    nodes: [{
      id: "n1", name: "n1", online, rx_bps: rx, tx_bps: tx,
      pings: [{ target_id: 1, rtt_ms: rtt, ok, ...(hist ? { hist } : {}) }]
    }]
  };
}

test("recordState seeds the ping strip from /api/state history, newest last, capped", () => {
  const trail = createTrail();
  const hist = Array.from({ length: PING_POINTS + 6 }, (_, i) => i);
  recordState(trail, state(6000, { hist }));
  const p = trail.nodes.get("n1").ping.get(1);
  assert.deepEqual(ring(p.buf), hist.slice(-PING_POINTS));
  assert.equal(p.lastVal, 40);
  assert.deepEqual(ring(trail.nodes.get("n1").rx), [1000]);
});

test("recordState hydrates history on a repeated timestamp without a second traffic sample", () => {
  const trail = createTrail();
  recordState(trail, state(6000));
  const seq = trail.seq;
  recordState(trail, state(6000, { hist: [10, 20, -1] }));
  const t = trail.nodes.get("n1");
  assert.deepEqual(ring(t.ping.get(1).buf), [10, 20, -1]);
  assert.equal(t.rx.len, 1, "the same snapshot must not add a traffic sample");
  assert.equal(trail.rx.len, 1);
  assert.equal(trail.seq, seq + 1);
  // the same timestamp without history changes nothing
  recordState(trail, state(6000));
  assert.equal(trail.seq, seq + 1);
});

test("recordState updates the current minute in place and adds a bar when a minute rolls over", () => {
  const trail = createTrail();
  recordState(trail, state(6000, { rtt: 40 }));
  recordState(trail, state(6002, { rtt: 44 }));
  const p = trail.nodes.get("n1").ping.get(1);
  assert.deepEqual(ring(p.buf), [44], "a new reading within the minute replaces its bar");
  recordState(trail, state(6062, { rtt: 50 }));
  assert.deepEqual(ring(p.buf), [44, 50], "the next minute starts a bar");
  recordState(trail, state(6124, { ok: false }));
  assert.deepEqual(ring(p.buf), [44, 50, -1], "a timeout is -1");
});

test("recordState keeps an offline node's strip but takes no traffic sample from it", () => {
  const trail = createTrail();
  recordState(trail, state(6000, { hist: [10, 20] }));
  recordState(trail, state(6070, { online: false, rx: 0, tx: 0 }));
  const t = trail.nodes.get("n1");
  assert.deepEqual(ring(t.ping.get(1).buf), [10, 20]);
  assert.equal(t.rx.len, 1);
  assert.deepEqual(ring(trail.rx), [1000, 0]);
});
