import type { HubState } from "./types";

/**
 * Fixed-capacity ring buffer backed by a Float64Array so 1.5s live ticks never allocate or splice.
 */
export interface RingBuf {
  readonly buf: Float64Array;
  readonly cap: number;
  head: number;
  len: number;
}

function ringCreate(cap: number): RingBuf {
  return { buf: new Float64Array(cap), cap, head: 0, len: 0 };
}

function ringPush(r: RingBuf, v: number): void {
  if (r.len < r.cap) {
    r.buf[(r.head + r.len) % r.cap] = v;
    r.len++;
  } else {
    r.buf[r.head] = v;
    r.head = (r.head + 1) % r.cap;
  }
}

export function ringAt(r: RingBuf, index: number): number {
  return r.buf[(r.head + index) % r.cap];
}

function ringClear(r: RingBuf): void {
  r.head = 0;
  r.len = 0;
}

export function ringMax(r: RingBuf): number {
  let m = 0;
  for (let i = 0; i < r.len; i++) {
    const v = r.buf[(r.head + i) % r.cap];
    if (v > m) m = v;
  }
  return m;
}

export const EMPTY_RING: RingBuf = ringCreate(1);

interface PingTrail {
  buf: RingBuf;
  lastVal: number;
  lastTs: number;
}

/**
 * Client-side rolling history built from /ws/live ticks (hub broadcasts every ~1.5s).
 * Nothing here is persisted; it only exists so the board can draw short live traces.
 */
export interface NodeTrail {
  rx: RingBuf;
  tx: RingBuf;
  /** per ping target: rtt in ms, or -1 for a timed-out probe */
  ping: Map<number, PingTrail>;
  /** bumps whenever rx/tx get a new sample, so a trace knows when to scroll */
  n: number;
}

export interface LiveTrail {
  lastTs: number | null;
  rx: RingBuf;
  tx: RingBuf;
  nodes: Map<string, NodeTrail>;
  /** bumps on every accepted sample so memoised views can re-render */
  seq: number;
}

export const HERO_POINTS = 60;
export const NODE_POINTS = 32;
export const PING_POINTS = 24;

export function createTrail(): LiveTrail {
  return {
    lastTs: null,
    rx: ringCreate(HERO_POINTS),
    tx: ringCreate(HERO_POINTS),
    nodes: new Map(),
    seq: 0
  };
}

export function resetTrail(trail: LiveTrail): void {
  trail.lastTs = null;
  ringClear(trail.rx);
  ringClear(trail.tx);
  trail.nodes.clear();
  trail.seq++;
}

export function recordState(trail: LiveTrail, hub: HubState): void {
  if (trail.lastTs !== null && hub.server_ts === trail.lastTs) return;
  const ts = hub.server_ts || Math.floor(Date.now() / 1000);
  trail.lastTs = hub.server_ts;

  let rx = 0;
  let tx = 0;
  const targetIv = new Map<number, number>();
  for (const p of hub.ping_targets || []) {
    targetIv.set(p.id, Math.max(5, p.interval_sec || 30));
  }
  const activeNodes = new Set<string>();

  for (const n of hub.nodes) {
    activeNodes.add(n.id);
    let t = trail.nodes.get(n.id);
    if (!t) {
      t = { rx: ringCreate(NODE_POINTS), tx: ringCreate(NODE_POINTS), ping: new Map(), n: 0 };
      trail.nodes.set(n.id, t);
    }
    for (const tid of t.ping.keys()) {
      if (!targetIv.has(tid)) t.ping.delete(tid);
    }
    if (!n.online) continue;
    const nRx = n.rx_bps || 0;
    const nTx = n.tx_bps || 0;
    rx += nRx;
    tx += nTx;
    ringPush(t.rx, nRx);
    ringPush(t.tx, nTx);
    t.n++;
    for (const p of n.pings || []) {
      let pt = t.ping.get(p.target_id);
      if (!pt) {
        pt = { buf: ringCreate(PING_POINTS), lastVal: NaN, lastTs: 0 };
        t.ping.set(p.target_id, pt);
      }
      const v = p.ok ? p.rtt_ms : -1;
      const iv = targetIv.get(p.target_id) ?? 30;
      // Probes run every ~interval_sec while state ticks every ~1.5s: record when the reading
      // changes OR once per probe interval so repeated timeouts still fill the strip.
      if (pt.buf.len === 0 || pt.lastVal !== v || ts - pt.lastTs >= iv) {
        ringPush(pt.buf, v);
        pt.lastVal = v;
        pt.lastTs = ts;
      }
    }
  }

  // Prune deleted or newly-hidden nodes so trail.nodes never leaks.
  for (const id of trail.nodes.keys()) {
    if (!activeNodes.has(id)) trail.nodes.delete(id);
  }

  ringPush(trail.rx, rx);
  ringPush(trail.tx, tx);
  trail.seq++;
}
