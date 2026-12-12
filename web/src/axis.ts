import type { HistoryRange } from "./types";

/**
 * Axis arithmetic for the history charts: time ticks on round local times, and value scales whose
 * top is a gridline. Pure functions, so they can be tested without a page.
 */

const MIN = 60;

/** Local time ticks from fine to coarse, each list on round times between t0 and t1 (unix seconds). */
export function timeTickSets(t0: number, t1: number, range: HistoryRange): number[][] {
  if (!(t1 > t0)) return [];
  if (range === "1h") return [10, 15, 20, 30].map((m) => minuteTicks(t0, t1, m));
  if (range === "24h") return [4, 6, 8, 12].map((h) => hourTicks(t0, t1, h));
  if (range === "7d") return [1, 2].map((d) => dayTicks(t0, t1, d));
  if (range === "30d") return [1, 2, 5, 10, 15].map((d) => dayTicks(t0, t1, d));
  return [1, 2, 3, 6].map((m) => monthTicks(t0, t1, m));
}

/** The finest tick set whose labels all fit: `fits` gets each candidate in turn. Falls back to the coarsest. */
export function pickTicks(sets: number[][], fits: (ticks: number[]) => boolean): number[] {
  for (const s of sets) if (fits(s)) return s;
  return sets.length > 0 ? sets[sets.length - 1] : [];
}

const sec = (d: Date) => Math.floor(d.getTime() / 1000);

/** Every `step` minutes on the local clock (:00, :10, :20 …). */
function minuteTicks(t0: number, t1: number, step: number): number[] {
  const d = new Date(Math.ceil(t0 / MIN) * MIN * 1000);
  const out: number[] = [];
  for (let i = 0; i < 2000 && sec(d) <= t1; i++) {
    if (d.getMinutes() % step === 0 && sec(d) >= t0) out.push(sec(d));
    d.setMinutes(d.getMinutes() + 1);
  }
  return out;
}

/** On the hour, every `step` hours counted from local midnight (00:00, 04:00, 08:00 …). */
function hourTicks(t0: number, t1: number, step: number): number[] {
  const d = new Date(t0 * 1000);
  d.setMinutes(0, 0, 0);
  if (sec(d) < t0) d.setHours(d.getHours() + 1);
  const out: number[] = [];
  for (let i = 0; i < 2000 && sec(d) <= t1; i++) {
    if (d.getHours() % step === 0 && d.getMinutes() === 0) out.push(sec(d));
    d.setHours(d.getHours() + 1);
  }
  return out;
}

/**
 * Local midnights on days 1, 1+step, 1+2·step … of each month. A day too close to the next month's
 * first (fewer than `step` days before it) is left out, so ticks never crowd at a month's end.
 */
function dayTicks(t0: number, t1: number, step: number): number[] {
  const d = new Date(t0 * 1000);
  d.setHours(0, 0, 0, 0);
  if (sec(d) < t0) d.setDate(d.getDate() + 1);
  const out: number[] = [];
  for (let i = 0; i < 400 && sec(d) <= t1; i++) {
    const day = d.getDate();
    const monthDays = new Date(d.getFullYear(), d.getMonth() + 1, 0).getDate();
    if ((day - 1) % step === 0 && (step === 1 || day - 1 + step <= monthDays)) out.push(sec(d));
    d.setDate(day + 1);
  }
  return out;
}

/** Local month starts, every `step` months counted from January. */
function monthTicks(t0: number, t1: number, step: number): number[] {
  const s = new Date(t0 * 1000);
  const d = new Date(s.getFullYear(), s.getMonth(), 1);
  if (sec(d) < t0) d.setMonth(d.getMonth() + 1);
  const out: number[] = [];
  for (let i = 0; i < 400 && sec(d) <= t1; i++) {
    if (d.getMonth() % step === 0) out.push(sec(d));
    d.setMonth(d.getMonth() + 1);
  }
  return out;
}

/** A value axis: 0 to cap in steps of step; cap is always a gridline. */
export interface ValueAxis { cap: number; step: number }
/** A rate axis also names its unit: 0 B/s, 1 KiB/s, 2 MiB/s, 3 GiB/s. */
export interface RateAxis extends ValueAxis { unit: number }

/** Head room so a peak never touches the top gridline. */
const ROOM = 1.05;

/** Percent: the smallest of 10, 20, 30, 40, 50 above the peak with some room, else 0–100. */
export function pctAxis(peak: number): ValueAxis {
  const cap = [10, 20, 30, 40, 50].find((c) => c >= peak * ROOM);
  return cap === undefined ? { cap: 100, step: 25 } : { cap, step: cap <= 20 ? 5 : 10 };
}

/** Bytes per second on binary steps (… 256 KiB, 512 KiB, 1 MiB, 2 MiB …), at most five intervals, in the unit of the top. */
export function rateAxis(peak: number): RateAxis {
  const top = Math.max(1024, peak * ROOM);
  const step = 2 ** Math.ceil(Math.log2(top / 5));
  const cap = Math.ceil(top / step) * step;
  const unit = Math.min(3, Math.max(0, Math.floor(Math.log2(cap) / 10)));
  return { cap, step, unit };
}

/** A decimal scale (1, 2, 2.5, 5 × 10ⁿ steps), at most five intervals. */
export function decimalAxis(peak: number): ValueAxis {
  const top = Math.max(1, peak * ROOM);
  const raw = top / 5;
  const pow = 10 ** Math.floor(Math.log10(raw));
  const step = ([1, 2, 2.5, 5, 10].find((m) => m * pow >= raw) ?? 10) * pow;
  return { cap: Math.ceil(top / step - 1e-9) * step, step };
}

/** A tick value of a rate axis in its unit: "0", "256", "0.5", "1.25". */
export function rateTickLabel(v: number, unit: number): string {
  const x = v / 1024 ** unit;
  return String(Number(x.toFixed(3)));
}

/** Ticks of a value axis, bottom to top. */
export function axisTicks(a: ValueAxis): number[] {
  const n = Math.round(a.cap / a.step);
  return Array.from({ length: n + 1 }, (_, i) => i * a.step);
}
