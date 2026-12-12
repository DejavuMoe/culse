import type { HistoryRange, NodeHistoryResponse, PingTarget } from "./types";

/** The latency strip always has this many bars, whatever the range: each is a 24th of it. */
export const STRIP_SLOTS = 24;
export const SLOT_IDX = Array.from({ length: STRIP_SLOTS }, (_, i) => i);
/** Each range's length in seconds, as the hub cuts it. */
export const RANGE_SPAN: Record<HistoryRange, number> = { "1h": 3600, "24h": 86400, "7d": 604800, "30d": 2592000, "1y": 366 * 86400 };

/** A stretch of one target's probes: mean latency of the probes that answered (null if none did), mean loss in %, buckets seen. */
export interface Span { rtt: number | null; loss: number; n: number }
export interface LatRow { id: number; name: string; slots: Span[]; all: Span }
export interface LatGrid { range: HistoryRange; start: number; slot: number; now: number; rows: LatRow[] }

/**
 * Lays a range's ping buckets on a grid of 24 equal slots ending with the one that holds the hub's
 * "now". Slots sit on whole multiples of their length, so a refresh only moves the bars when a slot
 * fills up. A bucket's latency counts by the share of its probes that answered.
 */
export function latencyGrid(h: NodeHistoryResponse, targets: PingTarget[], wallNow = Date.now()): LatGrid {
  const span = RANGE_SPAN[h.range] ?? RANGE_SPAN["24h"];
  const slot = span / STRIP_SLOTS;
  const now = h.now > 0 ? h.now : Math.floor(wallNow / 1000);
  const end = (Math.floor(now / slot) + 1) * slot;
  const start = end - span;

  type Sum = { w: number; rw: number; loss: number; n: number };
  const blank = (): Sum => ({ w: 0, rw: 0, loss: 0, n: 0 });
  const sums = new Map<number, { slots: Sum[]; all: Sum }>();
  for (const t of targets) sums.set(t.id, { slots: SLOT_IDX.map(blank), all: blank() });
  for (const p of h.pings || []) {
    const s = sums.get(p.target_id);
    if (!s || p.ts < start || p.ts >= end) continue;
    // A bucket without a latency lost every probe, whatever its loss says
    const loss = p.rtt_ms === undefined ? 100 : Math.min(100, Math.max(0, p.loss || 0));
    const w = 1 - loss / 100;
    for (const a of [s.slots[Math.floor((p.ts - start) / slot)], s.all]) {
      a.n++;
      a.loss += loss;
      if (w > 0) { a.w += w; a.rw += p.rtt_ms! * w; }
    }
  }
  const done = (a: Sum): Span => ({ rtt: a.w > 0 ? a.rw / a.w : null, loss: a.n > 0 ? a.loss / a.n : 0, n: a.n });
  const rows = targets.map((t) => {
    const s = sums.get(t.id)!;
    return { id: t.id, name: t.name, slots: s.slots.map(done), all: done(s.all) };
  });
  return { range: h.range, start, slot, now, rows };
}

const p2 = (n: number) => String(n).padStart(2, "0");
const hhmm = (d: Date) => `${p2(d.getHours())}:${p2(d.getMinutes())}`;
const mmdd = (d: Date) => `${p2(d.getMonth() + 1)}-${p2(d.getDate())}`;

/** The time a slot covers; the slot still filling ends at "now". */
export function slotWindow(g: LatGrid, i: number): string {
  const from = g.start + i * g.slot;
  const a = new Date(from * 1000);
  const b = new Date(Math.min(from + g.slot, g.now) * 1000);
  if (g.range === "1y") return `${mmdd(a)} – ${mmdd(b)}`;
  if (g.range === "1h" || g.range === "24h") return `${hhmm(a)} – ${hhmm(b)}`;
  return mmdd(a) === mmdd(b) ? `${mmdd(a)} ${hhmm(a)} – ${hhmm(b)}` : `${mmdd(a)} ${hhmm(a)} – ${mmdd(b)} ${hhmm(b)}`;
}
