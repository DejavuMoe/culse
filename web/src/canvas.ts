/**
 * Shared CSS-token palette reader and Canvas2D helpers for Spark, Globe and ScopeCharts.
 * Reads tokens from <html> once per theme change; zero hardcoded colors (CHK-WEB-01).
 */
export interface CanvasPalette {
  theme: string;
  bg: string;
  surface: string;
  ink: string;
  ink2: string;
  ink3: string;
  bar: string;
  line: string;
  line2: string;
  ok: string;
  warn: string;
  err: string;
  rx: string;
  tx: string;
  /** the TCPing history's series colours, --s1 to --s8 */
  series: string[];
  globeHi: string;
  globeLo: string;
  globeDot: string;
  mono: string;
}

let cached: CanvasPalette | null = null;

export function getCanvasPalette(): CanvasPalette {
  const root = document.documentElement;
  const theme = root.dataset.theme || "dark";
  if (cached && cached.theme === theme) return cached;
  const cs = getComputedStyle(root);
  const g = (k: string) => cs.getPropertyValue(k).trim();
  cached = {
    theme,
    bg: g("--bg"),
    surface: g("--surface"),
    ink: g("--ink"),
    ink2: g("--ink-2"),
    ink3: g("--ink-3"),
    bar: g("--bar"),
    line: g("--line"),
    line2: g("--line-2"),
    ok: g("--ok"),
    warn: g("--warn"),
    err: g("--err"),
    rx: g("--rx"),
    tx: g("--tx"),
    series: [1, 2, 3, 4, 5, 6, 7, 8].map((i) => g(`--s${i}`)),
    globeHi: g("--globe-hi"),
    globeLo: g("--globe-lo"),
    globeDot: g("--globe-dot"),
    mono: g("--mono")
  };
  return cached;
}

export function withAlpha(color: string, a: number): string {
  const hex6 = color.match(/^#([0-9a-f]{6})$/i);
  if (hex6) {
    const n = parseInt(hex6[1], 16);
    return `rgba(${(n >> 16) & 255},${(n >> 8) & 255},${n & 255},${a})`;
  }
  const hex3 = color.match(/^#([0-9a-f]{3})$/i);
  if (hex3) {
    const r = parseInt(hex3[1][0], 16) * 17;
    const g = parseInt(hex3[1][1], 16) * 17;
    const b = parseInt(hex3[1][2], 16) * 17;
    return `rgba(${r},${g},${b},${a})`;
  }
  const rgb = color.match(/^rgba?\(\s*([\d.]+)[,\s]+([\d.]+)[,\s]+([\d.]+)/i);
  if (rgb) return `rgba(${rgb[1]},${rgb[2]},${rgb[3]},${a})`;
  return color;
}

/**
 * Sizes the canvas bitmap to its CSS box at the device pixel ratio. The bitmap itself is compared
 * too, not only the cached box: a cache that outlives its element (a chart unmounted while loading
 * and mounted again) would otherwise leave the new canvas at its default bitmap, stretched and blurred.
 */
export function syncCanvasSize(
  cv: HTMLCanvasElement,
  cur: { w: number; h: number; dpr: number },
  maxDpr = 3
): boolean {
  const w = cv.clientWidth;
  const h = cv.clientHeight;
  if (w <= 0 || h <= 0) return false;
  const dpr = Math.min(window.devicePixelRatio || 1, maxDpr);
  const bw = Math.max(1, Math.round(w * dpr));
  const bh = Math.max(1, Math.round(h * dpr));
  if (w === cur.w && h === cur.h && dpr === cur.dpr && cv.width === bw && cv.height === bh) return false;
  cur.w = w;
  cur.h = h;
  cur.dpr = dpr;
  cv.width = bw;
  cv.height = bh;
  return true;
}
