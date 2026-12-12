import type { BillCycle, BillingMode, Currency } from "./types";
import { common } from "./i18n/common";

export function fmtBytes(bytes = 0): string {
  if (!bytes || bytes < 1) return "0 B";
  const units = ["B", "KiB", "MiB", "GiB", "TiB"];
  let v = bytes;
  let i = 0;
  while (v >= 1024 && i < units.length - 1) {
    v /= 1024;
    i++;
  }
  return `${v >= 100 ? v.toFixed(0) : v.toFixed(1)} ${units[i]}`;
}

const BYTE_UNITS = ["B", "KiB", "MiB", "GiB", "TiB", "PiB"];

/** A byte total as [digits, unit] to three significant figures, for figures set in fixed-width boxes. */
export function bytesParts(bytes = 0): [string, string] {
  let v = Math.max(0, bytes);
  let i = 0;
  while (v >= 1024 && i < BYTE_UNITS.length - 1) {
    v /= 1024;
    i++;
  }
  if (i === 0) return [String(Math.round(v)), BYTE_UNITS[0]];
  return [v >= 100 ? v.toFixed(0) : v >= 10 ? v.toFixed(1) : v.toFixed(2), BYTE_UNITS[i]];
}

export function fmtGiB(gb = 0): string {
  if (gb >= 1024) return `${(gb / 1024).toFixed(1)} TiB`;
  return `${gb.toFixed(gb >= 100 ? 0 : 1)} GiB`;
}

export function fmtUptime(sec = 0): string {
  if (!sec) return common().offline;
  const d = Math.floor(sec / 86400);
  const h = Math.floor((sec % 86400) / 3600);
  const m = Math.floor((sec % 3600) / 60);
  return common().fmt.uptimeLong(d, h, m);
}

export function billingLabel(mode: BillingMode): string {
  const t = common().billMode;
  return t[mode] ?? t.both;
}

const RATE_UNITS = ["B/s", "KiB/s", "MiB/s", "GiB/s"];

/**
 * Unit for a live rate, sticky around the boundary: once a value is shown in MiB/s it stays there
 * between 0.85 and 1200, so a rate hovering near 1024 does not flip units on every tick.
 */
export function rateUnit(bps: number, prev?: number): number {
  if (prev !== undefined) {
    const x = bps / 1024 ** prev;
    if ((x >= 0.85 || prev === 0) && x < 1200) return prev;
  }
  let i = 0;
  let v = bps;
  while (v >= 1024 && i < RATE_UNITS.length - 1) { v /= 1024; i++; }
  return i;
}

export const rateUnitLabel = (unit: number): string => RATE_UNITS[unit];

/** Digits for a rate in a fixed unit; three significant figures so the width barely changes. */
export function rateDigits(bps: number, unit: number): string {
  const v = Math.max(0, bps) / 1024 ** unit;
  if (unit === 0 || v >= 100) return v.toFixed(0);
  return v >= 10 ? v.toFixed(1) : v.toFixed(2);
}

const CYCLE_MONTHS: Record<BillCycle, number> = { month: 1, quarter: 3, halfyear: 6, year: 12, "2year": 24, "3year": 36, once: 0 };

const CURRENCY_SYMBOL: Record<Currency, string> = {
  USD: "$",
  CNY: "¥",
  EUR: "€",
  GBP: "£",
  JPY: "¥"
};
const NUM_FMT_0 = new Intl.NumberFormat("en-US", { minimumFractionDigits: 0, maximumFractionDigits: 0 });
const NUM_FMT_2 = new Intl.NumberFormat("en-US", { minimumFractionDigits: 2, maximumFractionDigits: 2 });

/** Uniform single-glyph currency formatting independent of browser CLDR locale prefixes (no US$/JP¥). */
export function fmtMoney(amount: number, currency: Currency = "USD"): string {
  const sym = CURRENCY_SYMBOL[currency] ?? "$";
  const fmt = currency === "JPY" || Number.isInteger(amount) ? NUM_FMT_0 : NUM_FMT_2;
  const sign = amount < 0 ? "-" : "";
  return `${sign}${sym}${fmt.format(Math.abs(amount))}`;
}

/** "€7.50 / mo", "¥1,200 one-time"; empty when the node has no price. */
export function fmtPrice(price: number | undefined, currency: Currency | undefined, cycle: BillCycle): string {
  if (!price) return "";
  const m = fmtMoney(price, currency);
  const f = common().fmt;
  return cycle === "once" ? f.priceOnce(m) : f.pricePer(m, f.cycle[cycle] ?? f.cycle.month);
}

/** Price normalised to one month, or null for one-off purchases and monthly plans. */
export function monthlyPrice(price: number | undefined, cycle: BillCycle): number | null {
  const months = CYCLE_MONTHS[cycle];
  if (!price || months <= 1) return null;
  return price / months;
}

/** Whole days until the end of the expiry date (local time); null when unset or unparsable. */
export function daysLeft(expiresAt: string | undefined, now = Date.now()): number | null {
  if (!expiresAt) return null;
  const m = /^(\d{4})-(\d{2})-(\d{2})$/.exec(expiresAt);
  if (!m) return null;
  const end = new Date(Number(m[1]), Number(m[2]) - 1, Number(m[3]), 23, 59, 59).getTime();
  return Math.floor((end - now) / 86400000);
}

export function fmtDaysLeft(days: number): string {
  return common().fmt.daysLeft(days);
}

export function cyclePct(usedBytes: number, quotaGb: number): number {
  if (!quotaGb || quotaGb <= 0) return 0;
  const quotaBytes = quotaGb * 1024 * 1024 * 1024;
  return Math.min(100, Math.round((usedBytes * 100) / quotaBytes));
}

export function zramRatio(origMb = 0, comprMb = 0): string {
  if (!origMb || !comprMb) return "—";
  return `${(origMb / comprMb).toFixed(2)}×`;
}

/**
 * "1.2 / 2.0 GiB" — one unit for the pair so the eye compares digits, not units. A null use is not
 * known (the node is offline): "— / 2.0 GiB".
 */
export function fmtMemPair(usedMb: number | null = 0, totalMb = 0): string {
  const big = totalMb >= 1024;
  const f = (mb: number) => (big ? (mb / 1024).toFixed(1) : String(Math.round(mb)));
  return `${usedMb === null ? "—" : f(usedMb)} / ${f(totalMb)} ${big ? "GiB" : "MiB"}`;
}

/** The offline pill: "离线 3 小时" when the hub knows when the node last reported, else just "离线". */
export function fmtOffline(lastSeen: number | undefined, now: number): string {
  const c = common();
  if (!lastSeen || !now || now < lastSeen) return c.offline;
  const s = now - lastSeen;
  return c.fmt.offlineFor(Math.floor(s / 86400), Math.floor(s / 3600), Math.max(1, Math.floor(s / 60)));
}

export function fmtDiskPair(usedGb = 0, totalGb = 0): string {
  if (totalGb >= 1024) return `${(usedGb / 1024).toFixed(2)} / ${(totalGb / 1024).toFixed(2)} TiB`;
  const d = totalGb >= 100 ? 0 : 1;
  return `${usedGb.toFixed(d)} / ${totalGb.toFixed(d)} GiB`;
}

export function fmtUptimeShort(sec = 0): string {
  if (!sec) return "—";
  return common().fmt.uptimeShort(Math.floor(sec / 86400), Math.floor(sec / 3600), Math.max(1, Math.floor(sec / 60)));
}

export type PingGrade = "g" | "m" | "b" | "x";
/** Latency grade for colouring: good < 120 ms, fair < 220 ms, slow beyond, x = timeout. */
export function pingGrade(rtt: number): PingGrade {
  if (rtt < 0) return "x";
  return rtt < 120 ? "g" : rtt < 220 ? "m" : "b";
}

const GRADE_RANK: Record<PingGrade, number> = { g: 0, m: 1, b: 2, x: 3 };

/**
 * Grade of a stretch of probes: its mean latency, raised by its loss. From 1% loss it is at least
 * fair, from 5% slow, and from half of the probes lost it counts as down, like a single timeout.
 */
export function spanGrade(rtt: number | null, lossPct: number): PingGrade {
  if (rtt === null || lossPct >= 50) return "x";
  const g = pingGrade(rtt);
  const floor: PingGrade = lossPct >= 5 ? "b" : lossPct >= 1 ? "m" : "g";
  return GRADE_RANK[floor] > GRADE_RANK[g] ? floor : g;
}

/** Loss as a short percentage: "<0.1%", "0.4%", "12%". */
export function fmtLoss(pct: number): string {
  if (pct < 0.1) return "<0.1%";
  return pct >= 10 ? `${Math.round(pct)}%` : `${pct.toFixed(1)}%`;
}
