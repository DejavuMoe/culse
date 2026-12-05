import type { BillingMode } from "./types";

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
  if (mb >= 1024) return `${(mb / 1024).toFixed(1)}G`;
  return `${Math.round(mb)}M`;
}

export function fmtGiB(gb = 0): string {
  if (gb >= 1024) return `${(gb / 1024).toFixed(1)}T`;
  return `${gb.toFixed(gb >= 100 ? 0 : 1)}G`;
}

export function fmtUptime(sec = 0): string {
  if (!sec) return "OFFLINE";
  const d = Math.floor(sec / 86400);
  const h = Math.floor((sec % 86400) / 3600);
  const m = Math.floor((sec % 3600) / 60);
  if (d > 0) return `${d}d ${String(h).padStart(2, "0")}h`;
  return `${h}h ${String(m).padStart(2, "0")}m`;
}

export function billingLabel(mode: BillingMode): string {
  if (mode === "outbound") return "出站";
  if (mode === "max") return "取大";
  return "双向";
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
