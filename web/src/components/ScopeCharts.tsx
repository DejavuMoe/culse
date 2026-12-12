import { useEffect, useMemo, useRef, useState } from "preact/hooks";
import { getCanvasPalette, syncCanvasSize, withAlpha, type CanvasPalette } from "../canvas";
import type { HistoryRange, NodeHistoryResponse, PingTarget, ThemeId } from "../types";
import {
  axisTicks, decimalAxis, pctAxis, pickTicks, rateAxis, rateTickLabel, timeTickSets, type ValueAxis
} from "../axis";
import { rateDigits, rateUnit, rateUnitLabel } from "../format";
import { RANGE_SPAN } from "../latency";
import { lang, monthName } from "../i18n";
import { common } from "../i18n/common";
import { detail } from "../i18n/detail";

export type ChartViewState =
  | { kind: "loading" }
  /** stale: the previous range, kept on screen while the chosen one loads */
  | { kind: "ready"; history: NodeHistoryResponse; stale?: boolean }
  | { kind: "failed"; message: string };

interface ScopeChartsProps {
  state: ChartViewState;
  pingTargets: PingTarget[];
  theme: ThemeId;
  onRetry: () => void;
}

/** A series colour: a theme token, or s1..s8, the TCPing chart's own categorical series */
type Tok = "bar" | "ink3" | "rx" | "tx" | "warn" | `s${number}`;

interface SeriesSpec {
  label: string;
  tok: Tok;
  values: Array<number | null>;
  dash?: boolean;
  fill?: boolean;
  /** Envelope boundary series: participates in band fill without legend or thick stroke. */
  bound?: boolean;
  /** Points where nothing answered: no value (a gap in the line), a tick on the baseline, "timeout" in the readout. */
  lost?: boolean[];
}

interface BandSpec {
  high: number;
  low: number;
  tok: Tok;
  alpha?: number;
}

/** The value scale of one chart: its gridlines and how a gridline and a hover value are written. */
interface YScale {
  axis: ValueAxis;
  tick: (v: number) => string;
  read: (v: number) => string;
}

const PAD_L = 48;
const PAD_R = 16;
const PAD_T = 8;
const PAD_B = 22;
/** Height of the baseline mark under a bucket that lost every probe. */
const LOST_TICK = 6;
/** Clear space between two time labels. */
const LABEL_GAP = 14;
/** Two points further apart than this many typical steps have no data between them: the line breaks. */
const GAP_STEPS = 2.5;
const DAY = 86400;
const p2 = (n: number) => String(n).padStart(2, "0");

function fmtTickX(ts: number, range: HistoryRange): string {
  const d = new Date(ts * 1000);
  if (range === "1y") return d.getMonth() === 0 ? String(d.getFullYear()) : monthName(d.getMonth(), "short");
  const day = `${p2(d.getMonth() + 1)}-${p2(d.getDate())}`;
  if (range === "7d" || range === "30d") return day;
  return d.getHours() === 0 && d.getMinutes() === 0 ? day : `${p2(d.getHours())}:${p2(d.getMinutes())}`;
}

function fmtHoverTime(ts: number, span: number): string {
  const d = new Date(ts * 1000);
  const hm = `${p2(d.getHours())}:${p2(d.getMinutes())}`;
  if (span <= DAY) return hm;
  return `${p2(d.getMonth() + 1)}-${p2(d.getDate())} ${hm}`;
}

function nearestIdx(ts: number[], target: number): number {
  let lo = 0, hi = ts.length - 1;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (ts[mid] < target) lo = mid + 1;
    else hi = mid;
  }
  if (lo > 0 && Math.abs(ts[lo - 1] - target) <= Math.abs(ts[lo] - target)) return lo - 1;
  return lo;
}

/** The typical distance between neighbouring points (their median), 0 with fewer than two. */
function typicalStep(ts: number[]): number {
  if (ts.length < 2) return 0;
  const d = ts.slice(1).map((t, i) => t - ts[i]).sort((a, b) => a - b);
  return d[d.length >> 1];
}

function tokColor(p: CanvasPalette, tok: Tok): string {
  return tok[0] === "s" ? p.series[Number(tok.slice(1)) - 1] ?? p.ink3 : p[tok as Exclude<Tok, `s${number}`>];
}

function Chart({ title, ts, series, bands = [], y, range, domain, theme, viewState, hoverTs, onHover, onRetry }: {
  title: string;
  ts: number[];
  series: SeriesSpec[];
  bands?: BandSpec[];
  y: YScale;
  range: HistoryRange;
  /** the requested range, ending at the hub's now: the same for every chart, so they line up */
  domain: [number, number];
  theme: ThemeId;
  viewState: ChartViewState;
  hoverTs: number | null;
  onHover: (t: number | null) => void;
  onRetry: () => void;
}) {
  const cvRef = useRef<HTMLCanvasElement | null>(null);
  const sizeRef = useRef({ w: 0, h: 0, dpr: 1 });
  const hasPoints = viewState.kind === "ready" && ts.length >= 2 && series.length > 0;
  const legend = useMemo(() => series.filter((s) => !s.bound), [series]);
  const step = useMemo(() => typicalStep(ts), [ts]);

  // The point nearest the pointer, if one lies within a step of it (none inside a gap)
  let hoverIdx = -1;
  if (hasPoints && hoverTs !== null) {
    const i = nearestIdx(ts, hoverTs);
    if (Math.abs(ts[i] - hoverTs) <= step) hoverIdx = i;
  }

  const drawRef = useRef<() => void>(() => {});
  drawRef.current = () => {
    const cv = cvRef.current;
    if (!cv || !hasPoints) return;
    syncCanvasSize(cv, sizeRef.current, 3);
    const { w, h, dpr } = sizeRef.current;
    if (!w || !h) return;
    const ctx = cv.getContext("2d");
    if (!ctx) return;

    const pal = getCanvasPalette();
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, w, h);

    const pw = Math.max(1, w - PAD_L - PAD_R);
    const ph = Math.max(1, h - PAD_T - PAD_B);
    const [t0, t1] = domain;
    const span = Math.max(1, t1 - t0);
    const yCap = y.axis.cap;
    const xOf = (t: number) => PAD_L + ((t - t0) / span) * pw;
    const yOf = (v: number) => PAD_T + ph - (Math.min(yCap, Math.max(0, v)) / yCap) * ph;

    // Grid & Y labels: the top gridline is the axis' cap
    ctx.font = `11px ${pal.mono}`;
    ctx.strokeStyle = pal.line;
    ctx.lineWidth = 1;
    ctx.fillStyle = pal.ink3;
    ctx.textAlign = "right";
    ctx.textBaseline = "middle";
    for (const v of axisTicks(y.axis)) {
      const yy = Math.round(yOf(v)) + 0.5;
      ctx.beginPath();
      ctx.moveTo(PAD_L, yy);
      ctx.lineTo(PAD_L + pw, yy);
      ctx.stroke();
      ctx.fillText(y.tick(v), PAD_L - 8, yy);
    }

    // X ticks on round local times: the finest set whose labels keep clear of each other
    const ticks = pickTicks(timeTickSets(t0, t1, range), (set) => {
      let widest = 0;
      for (const t of set) widest = Math.max(widest, ctx.measureText(fmtTickX(t, range)).width);
      for (let i = 1; i < set.length; i++) if (xOf(set[i]) - xOf(set[i - 1]) < widest + LABEL_GAP) return false;
      return true;
    });
    ctx.textAlign = "center";
    ctx.textBaseline = "top";
    for (const t of ticks) {
      const x = xOf(t);
      const gx = Math.round(x) + 0.5;
      if (gx > PAD_L + 1 && gx < PAD_L + pw - 1) {
        ctx.beginPath();
        ctx.moveTo(gx, PAD_T);
        ctx.lineTo(gx, PAD_T + ph);
        ctx.stroke();
      }
      const label = fmtTickX(t, range);
      const half = ctx.measureText(label).width / 2;
      ctx.fillText(label, Math.min(w - half - 1, Math.max(half + 1, x)), PAD_T + ph + 7);
    }

    // Clip plot area for bands & lines
    ctx.save();
    ctx.beginPath();
    ctx.rect(PAD_L, PAD_T - 1, pw, ph + 2);
    ctx.clip();

    // Runs of points to join: a missing value or a stretch without data ends one
    const gap = step * GAP_STEPS;
    const runs = (has: (i: number) => boolean): Array<[number, number]> => {
      const out: Array<[number, number]> = [];
      let start = -1;
      for (let i = 0; i <= ts.length; i++) {
        const ok = i < ts.length && has(i);
        const brk = ok && start >= 0 && ts[i] - ts[i - 1] > gap;
        if (start >= 0 && (!ok || brk)) { out.push([start, i]); start = -1; }
        if (ok && start < 0) start = i;
      }
      return out;
    };

    // Envelope bands
    for (const b of bands) {
      const hi = series[b.high]?.values;
      const lo = series[b.low]?.values;
      if (!hi || !lo) continue;
      ctx.fillStyle = withAlpha(tokColor(pal, b.tok), b.alpha ?? 0.09);
      for (const [a, e] of runs((i) => hi[i] !== null && lo[i] !== null)) {
        if (e - a < 2) continue;
        ctx.beginPath();
        for (let k = a; k < e; k++) {
          const x = xOf(ts[k]), yy = yOf(hi[k]!);
          if (k === a) ctx.moveTo(x, yy); else ctx.lineTo(x, yy);
        }
        for (let k = e - 1; k >= a; k--) ctx.lineTo(xOf(ts[k]), yOf(lo[k]!));
        ctx.closePath();
        ctx.fill();
      }
    }

    // Series fills & strokes
    for (const s of series) {
      const col = tokColor(pal, s.tok);
      const vals = s.values;
      const segs = runs((i) => vals[i] !== null);
      if (s.fill) {
        ctx.fillStyle = withAlpha(col, 0.08);
        for (const [a, e] of segs) {
          if (e - a < 2) continue;
          ctx.beginPath();
          ctx.moveTo(xOf(ts[a]), PAD_T + ph);
          for (let k = a; k < e; k++) ctx.lineTo(xOf(ts[k]), yOf(vals[k]!));
          ctx.lineTo(xOf(ts[e - 1]), PAD_T + ph);
          ctx.closePath();
          ctx.fill();
        }
      }

      ctx.beginPath();
      for (const [a, e] of segs) {
        ctx.moveTo(xOf(ts[a]), yOf(vals[a]!));
        for (let k = a + 1; k < e; k++) ctx.lineTo(xOf(ts[k]), yOf(vals[k]!));
      }
      ctx.strokeStyle = s.bound ? withAlpha(col, 0.28) : col;
      ctx.lineWidth = s.bound ? 1 : 1.5;
      ctx.lineJoin = "round";
      ctx.setLineDash(s.dash ? [4, 4] : []);
      ctx.stroke();
      ctx.setLineDash([]);
    }

    // Buckets in which every probe was lost: a short tick on the baseline, under the gap in the line
    ctx.fillStyle = pal.err;
    for (const s of legend) {
      if (!s.lost) continue;
      for (let i = 0; i < ts.length; i++) {
        if (s.lost[i]) ctx.fillRect(Math.round(xOf(ts[i])) - 1, PAD_T + ph - LOST_TICK, 2, LOST_TICK);
      }
    }

    // Synced hover crosshair + points
    if (hoverIdx >= 0 && hoverIdx < ts.length) {
      const hx = Math.round(xOf(ts[hoverIdx])) + 0.5;
      ctx.beginPath();
      ctx.strokeStyle = pal.line2;
      ctx.lineWidth = 1;
      ctx.setLineDash([3, 3]);
      ctx.moveTo(hx, PAD_T);
      ctx.lineTo(hx, PAD_T + ph);
      ctx.stroke();
      ctx.setLineDash([]);

      for (const s of legend) {
        const v = s.values[hoverIdx];
        if (v === null) continue;
        const py = yOf(v);
        ctx.fillStyle = pal.surface;
        ctx.beginPath();
        ctx.arc(hx, py, 3.8, 0, Math.PI * 2);
        ctx.fill();
        ctx.fillStyle = tokColor(pal, s.tok);
        ctx.beginPath();
        ctx.arc(hx, py, 2.6, 0, Math.PI * 2);
        ctx.fill();
      }
    }

    ctx.restore();
  };

  useEffect(() => {
    const cv = cvRef.current;
    if (!cv || !hasPoints) return;
    const ro = new ResizeObserver(() => drawRef.current());
    ro.observe(cv);
    drawRef.current();
    return () => ro.disconnect();
  }, [hasPoints]);

  useEffect(() => {
    drawRef.current();
  }, [ts, series, bands, y, domain, theme, hoverIdx, hasPoints]);

  const onMove = (e: PointerEvent) => {
    const cv = cvRef.current;
    if (!cv || !hasPoints) return;
    const rc = cv.getBoundingClientRect();
    const pw = Math.max(1, rc.width - PAD_L - PAD_R);
    const ratio = Math.max(0, Math.min(1, (e.clientX - rc.left - PAD_L) / pw));
    onHover(domain[0] + ratio * (domain[1] - domain[0]));
  };

  let readout: string | null = null;
  if (hoverIdx >= 0) {
    const parts = legend
      .map((s) => {
        if (s.lost?.[hoverIdx]) return `${s.label} ${common().timeout}`;
        const v = s.values[hoverIdx];
        return v === null ? null : `${s.label} ${y.read(v)}`;
      })
      .filter(Boolean);
    const at = fmtHoverTime(ts[hoverIdx], domain[1] - domain[0]);
    readout = parts.length > 0 ? `${at} · ${parts.join(" · ")}` : at;
  }

  return (
    <div class="chart">
      <div class="chart-h">
        <span class="t">{title}</span>
        {readout ? (
          <span class="chart-ro">{readout}</span>
        ) : (
          <span class="lg">
            {legend.map((s) => (
              <span key={s.label}><i class={s.dash ? "d" : ""} style={{ color: `var(--${s.tok === "ink3" ? "ink-3" : s.tok})` }} />{s.label}</span>
            ))}
          </span>
        )}
      </div>
      {hasPoints ? (
        <div class={`chart-cv${viewState.kind === "ready" && viewState.stale ? " stale" : ""}`} onPointerMove={onMove} onPointerLeave={() => onHover(null)}>
          <canvas ref={cvRef} />
        </div>
      ) : viewState.kind === "failed" ? (
        <div class="nodata">
          <span>{detail().loadFailed(viewState.message)}</span>
          <button type="button" class="btn sm" onClick={onRetry}>{common().retry}</button>
        </div>
      ) : (
        <div class="nodata">{viewState.kind === "loading" ? detail().loading : detail().noData}</div>
      )}
    </div>
  );
}

/** The largest value any series of a chart reaches. */
function peak(series: SeriesSpec[]): number {
  let m = 0;
  for (const s of series) for (const v of s.values) if (v !== null && v > m) m = v;
  return m;
}

const pctScale = (series: SeriesSpec[]): YScale => ({ axis: pctAxis(peak(series)), tick: (v) => `${v}`, read: (v) => `${Math.round(v)}%` });
const msScale = (series: SeriesSpec[]): YScale => ({
  axis: decimalAxis(peak(series)),
  tick: (v) => String(Number(v.toFixed(2))),
  read: (v) => `${Math.round(v)}`
});
/** Rates: gridlines on binary steps in the unit of the top one (named in the title); the readout picks its own unit. */
function rateScale(series: SeriesSpec[]): YScale & { unit: number } {
  const axis = rateAxis(peak(series));
  return {
    axis,
    unit: axis.unit,
    tick: (v) => rateTickLabel(v, axis.unit),
    read: (v) => { const u = rateUnit(v); return `${rateDigits(v, u)} ${rateUnitLabel(u)}`; }
  };
}

/** The TCPing series in this order; from the sixth target on the lines are dashed as well. */
const PING_TOKS: Tok[] = ["s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8"];
const EMPTY_TS: number[] = [];

export function ScopeCharts({ state, pingTargets, theme, onRetry }: ScopeChartsProps) {
  const [hoverTs, setHoverTs] = useState<number | null>(null);
  const history = state.kind === "ready" ? state.history : null;
  const targetKey = pingTargets.map((t) => `${t.id}:${t.name}`).join("|");
  const curLang = lang();
  const L = detail();
  const S = L.series;

  const d = useMemo(() => {
    if (!history) {
      const none: SeriesSpec[] = [];
      return {
        range: "24h" as HistoryRange,
        domain: [0, 1] as [number, number],
        ts: EMPTY_TS,
        cpuSeries: [{ label: S.avg, tok: "bar" as Tok, values: [], fill: true }],
        cpuBands: [] as BandSpec[],
        cpuY: pctScale(none),
        memSeries: [
          { label: S.mem, tok: "bar" as Tok, values: [], fill: true },
          { label: "ZRAM", tok: "rx" as Tok, values: [] },
          { label: "Swap", tok: "warn" as Tok, values: [], dash: true }
        ],
        memBands: [] as BandSpec[],
        memY: pctScale(none),
        netSeries: [
          { label: S.down, tok: "rx" as Tok, values: [], fill: true },
          { label: S.up, tok: "tx" as Tok, values: [], dash: true }
        ],
        netBands: [] as BandSpec[],
        netY: rateScale(none),
        pTs: EMPTY_TS,
        pingSeries: [] as SeriesSpec[],
        pingBands: [] as BandSpec[],
        pingY: msScale(none)
      };
    }

    // Every chart spans the requested range up to the hub's now, so they line up and missing edges show as gaps
    const range = history.range;
    const pts = history.metrics || [];
    const end = history.now > 0 ? history.now : Math.max(pts[pts.length - 1]?.ts ?? 0, ...(history.pings || []).map((p) => p.ts));
    const domain: [number, number] = [end - (RANGE_SPAN[range] ?? RANGE_SPAN["24h"]), end];
    const ts = pts.map((p) => p.ts);

    const hasCpuEnv = pts.some((p) => p.cpu_max !== undefined || p.cpu_min !== undefined);
    const cpuSeries: SeriesSpec[] = hasCpuEnv
      ? [
          { label: S.avg, tok: "bar", values: pts.map((p) => p.cpu), fill: true },
          { label: S.peak, tok: "ink3", values: pts.map((p) => p.cpu_max ?? p.cpu), dash: true },
          { label: S.low, tok: "ink3", values: pts.map((p) => p.cpu_min ?? p.cpu), bound: true }
        ]
      : [{ label: S.avg, tok: "bar", values: pts.map((p) => p.cpu), fill: true }];
    const cpuBands: BandSpec[] = hasCpuEnv ? [{ high: 1, low: 2, tok: "bar", alpha: 0.09 }] : [];

    const hasMemEnv = pts.some((p) => p.mem_max !== undefined || p.mem_min !== undefined);
    const memSeries: SeriesSpec[] = [
      { label: S.mem, tok: "bar", values: pts.map((p) => p.mem), fill: true },
      { label: "ZRAM", tok: "rx", values: pts.map((p) => p.zram) },
      { label: "Swap", tok: "warn", values: pts.map((p) => p.swap), dash: true },
      ...(hasMemEnv
        ? [
            { label: S.memPeak, tok: "bar" as Tok, values: pts.map((p) => p.mem_max ?? p.mem), bound: true },
            { label: S.memLow, tok: "bar" as Tok, values: pts.map((p) => p.mem_min ?? p.mem), bound: true }
          ]
        : [])
    ];
    const memBands: BandSpec[] = hasMemEnv ? [{ high: 3, low: 4, tok: "bar", alpha: 0.08 }] : [];

    const hasNetEnv = pts.some((p) => p.rx_max !== undefined || p.tx_max !== undefined);
    const netSeries: SeriesSpec[] = [
      { label: S.down, tok: "rx", values: pts.map((p) => p.rx), fill: true },
      { label: S.up, tok: "tx", values: pts.map((p) => p.tx), dash: true },
      ...(hasNetEnv
        ? [
            { label: S.downPeak, tok: "rx" as Tok, values: pts.map((p) => p.rx_max ?? p.rx), bound: true },
            { label: S.upPeak, tok: "tx" as Tok, values: pts.map((p) => p.tx_max ?? p.tx), bound: true }
          ]
        : [])
    ];
    const netBands: BandSpec[] = hasNetEnv
      ? [{ high: 2, low: 0, tok: "rx", alpha: 0.08 }, { high: 3, low: 1, tok: "tx", alpha: 0.08 }]
      : [];

    // A bucket in which nothing answered has no latency (older hubs sent 0 for it): it is a gap
    type PingAt = { rtt: number | null; min?: number; max?: number };
    const byTs = new Map<number, Map<number, PingAt>>();
    let hasPingEnv = false;
    for (const p of history.pings || []) {
      let row = byTs.get(p.ts);
      if (!row) { row = new Map(); byTs.set(p.ts, row); }
      const lost = p.rtt_ms === undefined || p.loss >= 100;
      row.set(p.target_id, lost ? { rtt: null } : { rtt: p.rtt_ms!, min: p.rtt_min, max: p.rtt_max });
      if (!lost && (p.rtt_min !== undefined || p.rtt_max !== undefined)) hasPingEnv = true;
    }
    const pTs = [...byTs.keys()].sort((a, b) => a - b);
    const pingSeries: SeriesSpec[] = [];
    const pingBands: BandSpec[] = [];
    pingTargets.forEach((t, i) => {
      const tok = PING_TOKS[i % PING_TOKS.length];
      const dash = i >= 5;
      const at = pTs.map((x) => byTs.get(x)?.get(t.id));
      const lost = at.map((v) => v !== undefined && v.rtt === null);
      pingSeries.push({ label: t.name, tok, dash, values: at.map((v) => v?.rtt ?? null), lost: lost.some(Boolean) ? lost : undefined });
      if (hasPingEnv) {
        const hi = pingSeries.length;
        pingSeries.push({ label: L.targetPeak(t.name), tok, bound: true, values: at.map((v) => (v && v.rtt !== null ? v.max ?? v.rtt : null)) });
        const lo = pingSeries.length;
        pingSeries.push({ label: L.targetLow(t.name), tok, bound: true, values: at.map((v) => (v && v.rtt !== null ? v.min ?? v.rtt : null)) });
        pingBands.push({ high: hi, low: lo, tok, alpha: 0.07 });
      }
    });

    return {
      range, domain, ts,
      cpuSeries, cpuBands, cpuY: pctScale(cpuSeries),
      memSeries, memBands, memY: pctScale(memSeries),
      netSeries, netBands, netY: rateScale(netSeries),
      pTs, pingSeries, pingBands, pingY: msScale(pingSeries)
    };
  }, [history, targetKey, curLang]);

  const shared = { theme, viewState: state, hoverTs, onHover: setHoverTs, onRetry, range: d.range, domain: d.domain };
  return (
    <div class="charts">
      <Chart title={L.charts.cpu} {...shared} y={d.cpuY} ts={d.ts} series={d.cpuSeries} bands={d.cpuBands} />
      <Chart title={L.charts.mem} {...shared} y={d.memY} ts={d.ts} series={d.memSeries} bands={d.memBands} />
      <Chart title={history ? L.netIn(rateUnitLabel(d.netY.unit)) : L.charts.net} {...shared} y={d.netY} ts={d.ts} series={d.netSeries} bands={d.netBands} />
      <Chart title={L.charts.ping} {...shared} y={d.pingY} ts={d.pTs} series={d.pingSeries} bands={d.pingBands} />
    </div>
  );
}
