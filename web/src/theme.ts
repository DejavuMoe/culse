import type { SiteTheme, ThemeId } from "./types";

/** Visitor preference. "site" defers to the hub's configured default. */
export type ThemePref = "site" | SiteTheme;

const PREF_KEY = "culse.theme";
const LAST_KEY = "culse.theme.last";

export function storageGet(key: string): string | null {
  try { return localStorage.getItem(key); } catch { return null; }
}

export function storageSet(key: string, val: string): void {
  try { localStorage.setItem(key, val); } catch { /* ignore restricted storage */ }
}

export function storageDel(key: string): void {
  try { localStorage.removeItem(key); } catch { /* ignore restricted storage */ }
}

const isSiteTheme = (v: unknown): v is SiteTheme => v === "auto" || v === "light" || v === "dark";
const isThemeId = (v: unknown): v is ThemeId => v === "light" || v === "dark";

export function loadPref(): ThemePref {
  const v = storageGet(PREF_KEY);
  return isSiteTheme(v) ? v : "site";
}

export function savePref(p: ThemePref): void {
  if (p === "site") storageDel(PREF_KEY);
  else storageSet(PREF_KEY, p);
}

export function systemPrefersLight(): boolean {
  return typeof window.matchMedia === "function" && window.matchMedia("(prefers-color-scheme: light)").matches;
}

/** The mode the visitor effectively chose (site default folded in). */
export function effectiveMode(pref: ThemePref, site: SiteTheme | undefined): SiteTheme {
  if (pref !== "site") return pref;
  return isSiteTheme(site) ? site : "auto";
}

export function resolveTheme(mode: SiteTheme, sysLight: boolean): ThemeId {
  if (mode === "auto") return sysLight ? "light" : "dark";
  return mode;
}

/** auto → light → dark → auto */
export function nextMode(m: SiteTheme): SiteTheme {
  return m === "auto" ? "light" : m === "light" ? "dark" : "auto";
}

export const MODE_LABEL: Record<SiteTheme, string> = { auto: "跟随系统", light: "浅色", dark: "深色" };

export function applyTheme(id: ThemeId): void {
  const root = document.documentElement;
  root.dataset.theme = id;
  root.style.colorScheme = id;
  storageSet(LAST_KEY, id);
}

/** Runs before first render (CSP forbids inline scripts) so the page never flashes the wrong scheme. */
export function bootTheme(): void {
  const pref = loadPref();
  const last = storageGet(LAST_KEY);
  let id: ThemeId;
  if (pref === "light" || pref === "dark") id = pref;
  else if (pref === "auto") id = systemPrefersLight() ? "light" : "dark";
  else id = isThemeId(last) ? last : systemPrefersLight() ? "light" : "dark";
  applyTheme(id);
}
