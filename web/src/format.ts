import type { BillCycle, BillingMode, Currency } from "./types";

export function fmtRate(bps = 0): string {
  if (!bps || bps < 1) return "0 B/s";
  const units = ["B/s", "KiB/s", "MiB/s", "GiB/s"];
  let v = bps;
  let i = 0;
  while (v >= 1024 && i < units.length - 1) {
    v /= 1024;
    i++;
  }
  return `${v >= 100 ? v.toFixed(0) : v.toFixed(1)} ${units[i]}`;
}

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

export function fmtMiB(mb = 0): string {
  if (mb >= 1024) return `${(mb / 1024).toFixed(1)} GiB`;
  return `${Math.round(mb)} MiB`;
}

export function fmtGiB(gb = 0): string {
  if (gb >= 1024) return `${(gb / 1024).toFixed(1)} TiB`;
  return `${gb.toFixed(gb >= 100 ? 0 : 1)} GiB`;
}

export function fmtUptime(sec = 0): string {
  if (!sec) return "离线";
  const d = Math.floor(sec / 86400);
  const h = Math.floor((sec % 86400) / 3600);
  const m = Math.floor((sec % 3600) / 60);
  if (d > 0) return `${d} 天 ${h} 时`;
  return `${h} 时 ${m} 分`;
}

export function billingLabel(mode: BillingMode): string {
  if (mode === "outbound") return "仅上传";
  if (mode === "max") return "取较大值";
  return "上传 + 下载";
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

export const CYCLE_LABEL: Record<BillCycle, string> = {
  month: "月", quarter: "季", halfyear: "半年", year: "年", "2year": "两年", "3year": "三年", once: "一次性"
};
const CYCLE_MONTHS: Record<BillCycle, number> = { month: 1, quarter: 3, halfyear: 6, year: 12, "2year": 24, "3year": 36, once: 0 };

export function fmtMoney(amount: number, currency: Currency = "USD"): string {
  const digits = currency === "JPY" || Number.isInteger(amount) ? 0 : 2;
  return new Intl.NumberFormat("zh-CN", { style: "currency", currency, minimumFractionDigits: digits, maximumFractionDigits: digits }).format(amount);
}

/** "€7.50 / 月", "¥1,200 一次性"; empty when the node has no price. */
export function fmtPrice(price: number | undefined, currency: Currency | undefined, cycle: BillCycle): string {
  if (!price) return "";
  const m = fmtMoney(price, currency);
  return cycle === "once" ? `${m} 一次性` : `${m} / ${CYCLE_LABEL[cycle]}`;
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
  if (days < 0) return `已过期 ${-days} 天`;
  if (days === 0) return "今天到期";
  return `剩 ${days} 天`;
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

/** "1.2 / 2.0 GiB" — one unit for the pair so the eye compares digits, not units. */
export function fmtMemPair(usedMb = 0, totalMb = 0): string {
  if (totalMb >= 1024) return `${(usedMb / 1024).toFixed(1)} / ${(totalMb / 1024).toFixed(1)} GiB`;
  return `${Math.round(usedMb)} / ${Math.round(totalMb)} MiB`;
}

export function fmtDiskPair(usedGb = 0, totalGb = 0): string {
  if (totalGb >= 1024) return `${(usedGb / 1024).toFixed(2)} / ${(totalGb / 1024).toFixed(2)} TiB`;
  const d = totalGb >= 100 ? 0 : 1;
  return `${usedGb.toFixed(d)} / ${totalGb.toFixed(d)} GiB`;
}

/** Split "12.4 MiB/s" into ["12.4", "MiB/s"] for display with a de-emphasised unit. */
export function rateParts(bps = 0): [string, string] {
  const s = fmtRate(bps);
  const i = s.indexOf(" ");
  return i < 0 ? [s, ""] : [s.slice(0, i), s.slice(i + 1)];
}

export function fmtUptimeShort(sec = 0): string {
  if (!sec) return "—";
  const d = Math.floor(sec / 86400);
  if (d > 0) return `${d} 天`;
  const h = Math.floor(sec / 3600);
  if (h > 0) return `${h} 小时`;
  return `${Math.max(1, Math.floor(sec / 60))} 分钟`;
}

export type PingGrade = "g" | "m" | "b" | "x";
/** Latency grade for colouring: good < 120 ms, fair < 220 ms, slow beyond, x = timeout. */
export function pingGrade(rtt: number): PingGrade {
  if (rtt < 0) return "x";
  return rtt < 120 ? "g" : rtt < 220 ? "m" : "b";
}
