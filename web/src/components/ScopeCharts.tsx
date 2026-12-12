import { useEffect, useMemo, useRef, useState } from "preact/hooks";
import { getCanvasPalette, syncCanvasSize, withAlpha, type CanvasPalette } from "../canvas";
import type { NodeHistoryResponse, PingTarget, ThemeId } from "../types";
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

const PAD_L = 48;
const PAD_R = 16;
const PAD_T = 8;
const PAD_B = 22;
/** Height of the baseline mark under a bucket that lost every probe. */
const LOST_TICK = 6;
const DAY = 86400;
const p2 = (n: number) => String(n).padStart(2, "0");

function fmtTickX(ts: number, span: number): string {
  const d = new Date(ts * 1000);
  if (span > 200 * DAY) return monthName(d.getMonth(), "short");
  const day = `${p2(d.getMonth() + 1)}-${p2(d.getDate())}`;
  if (span > 2 * DAY) return day;
  return d.getHours() === 0 && d.getMinutes() === 0 ? day : `${p2(d.getHours())}:${p2(d.getMinutes())}`;
}

function fmtHoverTime(ts: number, span: number): string {
  const d = new Date(ts * 1000);
  const hm = `${p2(d.getHours())}:${p2(d.getMinutes())}`;
  if (span <= DAY) return hm;
  return `${p2(d.getMonth() + 1)}-${p2(d.getDate())} ${hm}`;
}

function niceStep(maxVal: number, ticks: number): number {
  const raw = maxVal / Math.max(1, ticks);
  const pow = 10 ** Math.floor(Math.log10(raw || 1));
  const norm = raw / pow;
  const step = norm <= 1 ? 1 : norm <= 2 ? 2 : norm <= 2.5 ? 2.5 : norm <= 5 ? 5 : 10;
  return step * pow;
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

function tokColor(p: CanvasPalette, tok: Tok): string {
  return tok[0] === "s" ? p.series[Number(tok.slice(1)) - 1] ?? p.ink3 : p[tok as Exclude<Tok, `s${number}`>];
}

function Chart({ title, ts, series, bands = [], fmt, theme, viewState, hoverTs, onHover, onRetry }: {
  title: string;
  ts: number[];
  series: SeriesSpec[];
  bands?: BandSpec[];
  fmt: (v: number) => string;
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

  const hoverIdx = hasPoints && hoverTs !== null ? nearestIdx(ts, hoverTs) : -1;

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
    const t0 = ts[0], t1 = ts[ts.length - 1];
    const span = Math.max(1, t1 - t0);

    let maxY = 0;
    for (const s of series) {
      for (const v of s.values) {
        if (v !== null && v > maxY) maxY = v;
      }
    }
    const yCap = maxY > 0 ? maxY * 1.12 : 1;
    const xOf = (t: number) => PAD_L + ((t - t0) / span) * pw;
    const yOf = (v: number) => PAD_T + ph - (Math.max(0, v) / yCap) * ph;

    // Grid & Y labels
    ctx.font = `11px ${pal.mono}`;
    const yStep = niceStep(yCap, 4);
    ctx.strokeStyle = pal.line;
    ctx.lineWidth = 1;
    ctx.fillStyle = pal.ink3;
    ctx.textAlign = "right";
    ctx.textBaseline = "middle";
    for (let v = 0; v <= yCap + yStep * 0.001; v += yStep) {
      const y = Math.round(yOf(v)) + 0.5;
      if (y < PAD_T - 2 || y > PAD_T + ph + 2) continue;
      ctx.beginPath();
      ctx.moveTo(PAD_L, y);
      ctx.lineTo(PAD_L + pw, y);
      ctx.stroke();
      ctx.fillText(fmt(v), PAD_L - 8, y);
    }

    // X ticks
    const xCount = Math.max(2, Math.min(7, Math.floor(pw / 76)));
    ctx.textAlign = "center";
    ctx.textBaseline = "top";
    for (let i = 0; i <= xCount; i++) {
      const t = t0 + (span * i) / xCount;
      const x = xOf(t);
      if (i > 0 && i < xCount) {
        const gx = Math.round(x) + 0.5;
        ctx.beginPath();
        ctx.moveTo(gx, PAD_T);
        ctx.lineTo(gx, PAD_T + ph);
        ctx.stroke();
      }
      ctx.fillText(fmtTickX(t, span), x, PAD_T + ph + 7);
    }

    // Clip plot area for bands & lines
    ctx.save();
    ctx.beginPath();
    ctx.rect(PAD_L, PAD_T - 1, pw, ph + 2);
    ctx.clip();

    // Envelope bands
    for (const b of bands) {
      const hi = series[b.high]?.values;
      const lo = series[b.low]?.values;
      if (!hi || !lo) continue;
      ctx.fillStyle = withAlpha(tokColor(pal, b.tok), b.alpha ?? 0.09);
      let segStart = -1;
      for (let i = 0; i <= ts.length; i++) {
        const ok = i < ts.length && hi[i] !== null && lo[i] !== null;
        if (ok && segStart < 0) segStart = i;
        else if (!ok && segStart >= 0) {
          if (i - segStart >= 2) {
            ctx.beginPath();
            for (let k = segStart; k < i; k++) {
              const x = xOf(ts[k]), y = yOf(hi[k]!);
              if (k === segStart) ctx.moveTo(x, y); else ctx.lineTo(x, y);
            }
            for (let k = i - 1; k >= segStart; k--) {
              ctx.lineTo(xOf(ts[k]), yOf(lo[k]!));
            }
            ctx.closePath();
            ctx.fill();
          }
          segStart = -1;
        }
      }
    }

    // Series fills & strokes
    for (const s of series) {
      const col = tokColor(pal, s.tok);
      const vals = s.values;
      if (s.fill) {
        ctx.fillStyle = withAlpha(col, 0.08);
        let segStart = -1;
        for (let i = 0; i <= ts.length; i++) {
          const ok = i < ts.length && vals[i] !== null;
          if (ok && segStart < 0) segStart = i;
          else if (!ok && segStart >= 0) {
            if (i - segStart >= 2) {
              ctx.beginPath();
              ctx.moveTo(xOf(ts[segStart]), PAD_T + ph);
              for (let k = segStart; k < i; k++) ctx.lineTo(xOf(ts[k]), yOf(vals[k]!));
              ctx.lineTo(xOf(ts[i - 1]), PAD_T + ph);
              ctx.closePath();
              ctx.fill();
            }
            segStart = -1;
          }
        }
      }

      ctx.beginPath();
      let pen = false;
      for (let i = 0; i < ts.length; i++) {
        const v = vals[i];
        if (v === null) { pen = false; continue; }
        const x = xOf(ts[i]), y = yOf(v);
        if (!pen) { ctx.moveTo(x, y); pen = true; } else ctx.lineTo(x, y);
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
  }, [ts, series, bands, theme, hoverIdx, hasPoints]);

  const onMove = (e: PointerEvent) => {
    const cv = cvRef.current;
    if (!cv || !hasPoints) return;
    const rc = cv.getBoundingClientRect();
    const pw = Math.max(1, rc.width - PAD_L - PAD_R);
    const ratio = Math.max(0, Math.min(1, (e.clientX - rc.left - PAD_L) / pw));
    const t = ts[0] + ratio * (ts[ts.length - 1] - ts[0]);
    onHover(ts[nearestIdx(ts, t)]);
  };

  let readout: string | null = null;
  if (hoverIdx >= 0) {
    const span = Math.max(1, ts[ts.length - 1] - ts[0]);
    const parts = legend
      .map((s) => {
        if (s.lost?.[hoverIdx]) return `${s.label} ${common().timeout}`;
        const v = s.values[hoverIdx];
        return v === null ? null : `${s.label} ${fmt(v)}`;
      })
      .filter(Boolean);
    readout = parts.length > 0 ? `${fmtHoverTime(ts[hoverIdx], span)} · ${parts.join(" · ")}` : fmtHoverTime(ts[hoverIdx], span);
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

const pct = (v: number) => `${Math.round(v)}%`;
const rate = (v: number) => (v >= 1048576 ? `${(v / 1048576).toFixed(v >= 10485760 ? 0 : 1)}M` : v >= 1024 ? `${Math.round(v / 1024)}K` : `${Math.round(v)}`);
const ms = (v: number) => `${Math.round(v)}`;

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
      return {
        ts: EMPTY_TS,
        cpuSeries: [{ label: S.avg, tok: "bar" as Tok, values: [], fill: true }],
        cpuBands: [] as BandSpec[],
        memSeries: [
          { label: S.mem, tok: "bar" as Tok, values: [], fill: true },
          { label: "ZRAM", tok: "rx" as Tok, values: [] },
          { label: "Swap", tok: "warn" as Tok, values: [], dash: true }
        ],
        memBands: [] as BandSpec[],
        netSeries: [
          { label: S.down, tok: "rx" as Tok, values: [], fill: true },
          { label: S.up, tok: "tx" as Tok, values: [], dash: true }
        ],
        netBands: [] as BandSpec[],
        pTs: EMPTY_TS,
        pingSeries: [] as SeriesSpec[],
        pingBands: [] as BandSpec[]
      };
    }

    const pts = history.metrics || [];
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

    return { ts, cpuSeries, cpuBands, memSeries, memBands, netSeries, netBands, pTs, pingSeries, pingBands };
  }, [history, targetKey, curLang]);

  return (
    <div class="charts">
      <Chart title={L.charts.cpu} theme={theme} viewState={state} hoverTs={hoverTs} onHover={setHoverTs} onRetry={onRetry} fmt={pct} ts={d.ts} series={d.cpuSeries} bands={d.cpuBands} />
      <Chart title={L.charts.mem} theme={theme} viewState={state} hoverTs={hoverTs} onHover={setHoverTs} onRetry={onRetry} fmt={pct} ts={d.ts} series={d.memSeries} bands={d.memBands} />
      <Chart title={L.charts.net} theme={theme} viewState={state} hoverTs={hoverTs} onHover={setHoverTs} onRetry={onRetry} fmt={rate} ts={d.ts} series={d.netSeries} bands={d.netBands} />
      <Chart title={L.charts.ping} theme={theme} viewState={state} hoverTs={hoverTs} onHover={setHoverTs} onRetry={onRetry} fmt={ms} ts={d.pTs} series={d.pingSeries} bands={d.pingBands} />
    </div>
  );
}
