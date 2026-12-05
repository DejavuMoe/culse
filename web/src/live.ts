import type { HubState } from "./types";

/**
 * Client-side rolling history built from /ws/live ticks (hub broadcasts every ~1.5s).
 * Nothing here is persisted; it only exists so the board can draw short live traces.
 */
export interface NodeTrail {
  rx: number[];
  tx: number[];
  /** per ping target: rtt in ms, or -1 for a timed-out probe */
  ping: Map<number, number[]>;
  /** bumps whenever rx/tx get a new sample, so a trace knows when to scroll */
  n: number;
}

export interface LiveTrail {
  lastTs: number;
  rx: number[];
  tx: number[];
  nodes: Map<string, NodeTrail>;
  /** bumps on every accepted sample so memoised views can re-render */
  seq: number;
}

export const HERO_POINTS = 60;
export const NODE_POINTS = 32;
export const PING_POINTS = 24;

const push = (arr: number[], v: number, cap: number) => {
  arr.push(v);
  if (arr.length > cap) arr.splice(0, arr.length - cap);
};

export function createTrail(): LiveTrail {
  return { lastTs: 0, rx: [], tx: [], nodes: new Map(), seq: 0 };
}

export function recordState(trail: LiveTrail, hub: HubState): void {
  if (hub.server_ts && hub.server_ts === trail.lastTs) return;
  trail.lastTs = hub.server_ts;
  let rx = 0;
  let tx = 0;
  const validTargets = new Set((hub.ping_targets || []).map((p) => p.id));
  for (const n of hub.nodes) {
    let t = trail.nodes.get(n.id);
    if (!t) {
      t = { rx: [], tx: [], ping: new Map(), n: 0 };
      trail.nodes.set(n.id, t);
    }
    for (const tid of t.ping.keys()) {
      if (!validTargets.has(tid)) t.ping.delete(tid);
    }
    if (!n.online) continue;
    rx += n.rx_bps || 0;
    tx += n.tx_bps || 0;
    push(t.rx, n.rx_bps || 0, NODE_POINTS);
    push(t.tx, n.tx_bps || 0, NODE_POINTS);
    t.n++;
    for (const p of n.pings || []) {
      let arr = t.ping.get(p.target_id);
      if (!arr) {
        arr = [];
        t.ping.set(p.target_id, arr);
      }
      const v = p.ok ? p.rtt_ms : -1;
      // Probes run every ~30s while state ticks every ~1.5s: only keep new results.
      if (arr.length === 0 || arr[arr.length - 1] !== v) push(arr, v, PING_POINTS);
    }
  }
  push(trail.rx, rx, HERO_POINTS);
  push(trail.tx, tx, HERO_POINTS);
  trail.seq++;
}
