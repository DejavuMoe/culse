import { useEffect, useMemo, useRef } from "preact/hooks";
import uPlot from "uplot";
import "uplot/dist/uPlot.min.css";
import type { NodeHistoryResponse, PingTarget, ThemeId } from "../types";

export type ChartViewState =
  | { kind: "loading" }
  | { kind: "ready"; history: NodeHistoryResponse }
  | { kind: "failed"; message: string };

interface ScopeChartsProps {
  state: ChartViewState;
  pingTargets: PingTarget[];
  theme: ThemeId;
  onRetry: () => void;
}

type Tok = "bar" | "ink3" | "rx" | "tx" | "ok" | "warn" | "err";

interface Colors extends Record<Tok, string> { line: string; mono: string; }

/** Tokens live on <html>; App applies them in a layout effect before these passive effects run. */
function readColors(): Colors {
  const cs = getComputedStyle(document.documentElement);
  const g = (k: string) => cs.getPropertyValue(k).trim();
  return {
    bar: g("--bar"),
    ink3: g("--ink-3"),
    rx: g("--rx"),
    tx: g("--tx"),
    ok: g("--ok"),
    warn: g("--warn"),
    err: g("--err"),
    line: g("--line"),
    mono: g("--mono")
  };
}

function withAlpha(color: string, a: number): string {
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

interface SeriesSpec {
  label: string;
  tok: Tok;
  dash?: boolean;
  fill?: boolean;
  /** Envelope boundary series: participates in band fill without drawing a thick stroke or legend entry. */
  bound?: boolean;
}

interface BandSpec {
  high: number;
  low: number;
  tok: Tok;
  alpha?: number;
}

const H = 168;
const DAY = 86400;
const p2 = (n: number) => String(n).padStart(2, "0");

/** One-line tick labels on a 24-hour clock: time inside two days (midnight names its day), month-day up to months, month beyond. */
function xTicks(u: uPlot, splits: number[]): string[] {
  const span = (u.scales.x.max ?? 0) - (u.scales.x.min ?? 0);
  return splits.map((ts) => {
    const d = new Date(ts * 1000);
    if (span > 200 * DAY) return `${d.getMonth() + 1}月`;
    const day = `${p2(d.getMonth() + 1)}-${p2(d.getDate())}`;
    if (span > 2 * DAY) return day;
    return d.getHours() === 0 && d.getMinutes() === 0 ? day : `${p2(d.getHours())}:${p2(d.getMinutes())}`;
  });
}

function Chart({ title, data, series, bands = [], fmt, theme, viewState, onRetry }: {
  title: string;
  data: uPlot.AlignedData;
  series: SeriesSpec[];
  bands?: BandSpec[];
  fmt: (v: number) => string;
  theme: ThemeId;
  viewState: ChartViewState;
  onRetry: () => void;
}) {
  const host = useRef<HTMLDivElement | null>(null);
  const plot = useRef<uPlot | null>(null);
  const shown = useRef<uPlot.AlignedData | null>(null);
  const latest = useRef(data);
  latest.current = data;

  const hasPoints = viewState.kind === "ready" && !!data[0] && data[0].length >= 2 && series.length > 0;
  const shape = useMemo(
    () =>
      series.map((s) => `${s.label}/${s.tok}/${s.dash ? 1 : 0}${s.fill ? 1 : 0}${s.bound ? 1 : 0}`).join("|") +
      "#" +
      bands.map((b) => `${b.high}-${b.low}-${b.tok}`).join(","),
    [series, bands]
  );

  useEffect(() => {
    const el = host.current;
    if (!el || !hasPoints) return;
    el.innerHTML = "";
    const c = readColors();
    const font = `11px ${c.mono}`;
    const axis = { stroke: c.ink3, font, grid: { stroke: c.line, width: 1 }, ticks: { show: false }, border: { show: false } };
    let lastW = Math.max(240, el.clientWidth || 400);

    const u = new uPlot(
      {
        width: lastW,
        height: H,
        padding: [6, 18, 0, 0], // room for half of the last tick label
        legend: { show: false },
        cursor: { sync: { key: "culse-scope" }, drag: { x: false, y: false }, points: { size: 5 } },
        scales: { x: { time: true }, y: { range: (_u, _min, max) => [0, max > 0 ? max * 1.12 : 1] } },
        axes: [
          { ...axis, space: 70, values: xTicks },
          { ...axis, size: 44, space: 32, values: (_u, vals) => vals.map((v) => fmt(v)) }
        ],
        bands: bands.map((b) => ({
          series: [b.high, b.low],
          fill: withAlpha(c[b.tok], b.alpha ?? 0.09)
        })),
        series: [
          {},
          ...series.map((s) => {
            const col = c[s.tok];
            return {
              label: s.label,
              stroke: s.bound ? withAlpha(col, 0.28) : col,
              width: s.bound ? 1 : 1.5,
              dash: s.dash ? [4, 4] : undefined,
              fill: s.fill ? withAlpha(col, 0.07) : undefined,
              points: { show: false }
            } as uPlot.Series;
          })
        ]
      },
      latest.current,
      el
    );
    plot.current = u;
    shown.current = latest.current;
    const ro = new ResizeObserver(() => {
      const w = el.clientWidth;
      if (w > 100 && w !== lastW) {
        lastW = w;
        u.setSize({ width: w, height: H });
      }
    });
    ro.observe(el);
    return () => { ro.disconnect(); u.destroy(); plot.current = null; shown.current = null; };
  }, [theme, hasPoints, shape]);

  // Fresh points go into the plot that is already on screen, so a refresh redraws the curves and nothing else.
  useEffect(() => {
    if (!plot.current || !hasPoints || shown.current === data) return;
    plot.current.setData(data);
    shown.current = data;
  }, [data, hasPoints]);

  const legend = series.filter((s) => !s.bound);

  return (
    <div class="chart">
      <div class="chart-h">
        <span class="t">{title}</span>
        <span class="lg">
          {legend.map((s) => (
            <span key={s.label}><i class={s.dash ? "d" : ""} style={{ color: `var(--${s.tok === "ink3" ? "ink-3" : s.tok})` }} />{s.label}</span>
          ))}
        </span>
      </div>
      {hasPoints ? (
        <div ref={host} />
      ) : viewState.kind === "failed" ? (
        <div class="nodata">
          <span>读取失败：{viewState.message}</span>
          <button type="button" class="btn sm" onClick={onRetry}>重试</button>
        </div>
      ) : (
        <div class="nodata">{viewState.kind === "loading" ? "正在读取…" : "这个时间段还没有数据"}</div>
      )}
    </div>
  );
}

const pct = (v: number) => `${Math.round(v)}%`;
const rate = (v: number) => (v >= 1024 * 1024 ? `${(v / 1048576).toFixed(v >= 10485760 ? 0 : 1)}M` : v >= 1024 ? `${Math.round(v / 1024)}K` : `${Math.round(v)}`);
const ms = (v: number) => `${Math.round(v)}`;

const PING_TOKS: Tok[] = ["rx", "tx", "ok", "warn", "bar", "err", "ink3", "rx"];
const EMPTY_DATA: uPlot.AlignedData = [[]];

export function ScopeCharts({ state, pingTargets, theme, onRetry }: ScopeChartsProps) {
  const history = state.kind === "ready" ? state.history : null;
  const targetKey = pingTargets.map((t) => `${t.id}:${t.name}`).join("|");

  // Memoise on the fetched history so live 1.5s ticks don't rebuild the charts.
  const d = useMemo(() => {
    if (!history) {
      return {
        fine: false,
        cpu: EMPTY_DATA,
        cpuSeries: [{ label: "平均", tok: "bar" as Tok, fill: true }],
        cpuBands: [] as BandSpec[],
        mem: EMPTY_DATA,
        memSeries: [{ label: "内存", tok: "bar" as Tok, fill: true }, { label: "ZRAM", tok: "rx" as Tok }, { label: "Swap", tok: "warn" as Tok, dash: true }],
        memBands: [] as BandSpec[],
        net: EMPTY_DATA,
        netSeries: [{ label: "下行", tok: "rx" as Tok, fill: true }, { label: "上行", tok: "tx" as Tok, dash: true }],
        netBands: [] as BandSpec[],
        ping: EMPTY_DATA,
        pingSeries: [] as SeriesSpec[],
        pingBands: [] as BandSpec[]
      };
    }

    const pts = history.metrics || [];
    const ts = pts.map((p) => p.ts);
    const fine = !!history.fine;

    const hasCpuEnv = fine && pts.some((p) => p.cpu_max !== undefined || p.cpu_min !== undefined);
    const cpu: uPlot.AlignedData = hasCpuEnv
      ? [ts, pts.map((p) => p.cpu), pts.map((p) => p.cpu_max ?? p.cpu), pts.map((p) => p.cpu_min ?? p.cpu)]
      : [ts, pts.map((p) => p.cpu)];
    const cpuSeries: SeriesSpec[] = hasCpuEnv
      ? [
          { label: "平均", tok: "bar", fill: true },
          { label: "峰值", tok: "ink3", dash: true },
          { label: "谷值", tok: "ink3", bound: true }
        ]
      : [{ label: "平均", tok: "bar", fill: true }];
    const cpuBands: BandSpec[] = hasCpuEnv ? [{ high: 2, low: 3, tok: "bar", alpha: 0.09 }] : [];

    const hasMemEnv = fine && pts.some((p) => p.mem_max !== undefined || p.mem_min !== undefined);
    const mem: uPlot.AlignedData = hasMemEnv
      ? [ts, pts.map((p) => p.mem), pts.map((p) => p.zram), pts.map((p) => p.swap), pts.map((p) => p.mem_max ?? p.mem), pts.map((p) => p.mem_min ?? p.mem)]
      : [ts, pts.map((p) => p.mem), pts.map((p) => p.zram), pts.map((p) => p.swap)];
    const memSeries: SeriesSpec[] = hasMemEnv
      ? [
          { label: "内存", tok: "bar", fill: true },
          { label: "ZRAM", tok: "rx" },
          { label: "Swap", tok: "warn", dash: true },
          { label: "内存峰值", tok: "bar", bound: true },
          { label: "内存谷值", tok: "bar", bound: true }
        ]
      : [
          { label: "内存", tok: "bar", fill: true },
          { label: "ZRAM", tok: "rx" },
          { label: "Swap", tok: "warn", dash: true }
        ];
    const memBands: BandSpec[] = hasMemEnv ? [{ high: 4, low: 5, tok: "bar", alpha: 0.08 }] : [];

    const hasNetEnv = fine && pts.some((p) => p.rx_max !== undefined || p.tx_max !== undefined);
    const net: uPlot.AlignedData = hasNetEnv
      ? [ts, pts.map((p) => p.rx), pts.map((p) => p.tx), pts.map((p) => p.rx_max ?? p.rx), pts.map((p) => p.tx_max ?? p.tx)]
      : [ts, pts.map((p) => p.rx), pts.map((p) => p.tx)];
    const netSeries: SeriesSpec[] = hasNetEnv
      ? [
          { label: "下行", tok: "rx", fill: true },
          { label: "上行", tok: "tx", dash: true },
          { label: "下行峰值", tok: "rx", bound: true },
          { label: "上行峰值", tok: "tx", bound: true }
        ]
      : [
          { label: "下行", tok: "rx", fill: true },
          { label: "上行", tok: "tx", dash: true }
        ];
    const netBands: BandSpec[] = hasNetEnv
      ? [{ high: 3, low: 1, tok: "rx", alpha: 0.08 }, { high: 4, low: 2, tok: "tx", alpha: 0.08 }]
      : [];

    // Support all configured TCPing targets (up to 8) + min/max envelopes when available.
    const byTs = new Map<number, Map<number, { rtt: number; min?: number; max?: number }>>();
    let hasPingEnv = false;
    for (const p of history.pings || []) {
      let row = byTs.get(p.ts);
      if (!row) { row = new Map(); byTs.set(p.ts, row); }
      row.set(p.target_id, { rtt: p.rtt_ms, min: p.rtt_min, max: p.rtt_max });
      if (fine && (p.rtt_min !== undefined || p.rtt_max !== undefined)) hasPingEnv = true;
    }
    const pTs = [...byTs.keys()].sort((a, b) => a - b);
    const pingCols: Array<Array<number | null>> = [];
    const pingSeries: SeriesSpec[] = [];
    const pingBands: BandSpec[] = [];
    pingTargets.forEach((t, i) => {
      const tok = PING_TOKS[i % PING_TOKS.length];
      const dash = i >= 5;
      pingCols.push(pTs.map((x) => byTs.get(x)?.get(t.id)?.rtt ?? null));
      pingSeries.push({ label: t.name, tok, dash });
      if (hasPingEnv) {
        const hiIdx = pingCols.length + 1;
        pingCols.push(pTs.map((x) => {
          const v = byTs.get(x)?.get(t.id);
          return v ? (v.max ?? v.rtt) : null;
        }));
        pingSeries.push({ label: `${t.name} 峰值`, tok, bound: true });
        const loIdx = pingCols.length + 1;
        pingCols.push(pTs.map((x) => {
          const v = byTs.get(x)?.get(t.id);
          return v ? (v.min ?? v.rtt) : null;
        }));
        pingSeries.push({ label: `${t.name} 谷值`, tok, bound: true });
        pingBands.push({ high: hiIdx, low: loIdx, tok, alpha: 0.07 });
      }
    });
    const ping = [pTs, ...pingCols] as uPlot.AlignedData;

    return { fine, cpu, cpuSeries, cpuBands, mem, memSeries, memBands, net, netSeries, netBands, ping, pingSeries, pingBands };
  }, [history, targetKey]);

  return (
    <div class="charts">
      <Chart title="CPU · %" theme={theme} viewState={state} onRetry={onRetry} fmt={pct} data={d.cpu} series={d.cpuSeries} bands={d.cpuBands} />
      <Chart title="内存 · %" theme={theme} viewState={state} onRetry={onRetry} fmt={pct} data={d.mem} series={d.memSeries} bands={d.memBands} />
      <Chart title="网络 · B/s" theme={theme} viewState={state} onRetry={onRetry} fmt={rate} data={d.net} series={d.netSeries} bands={d.netBands} />
      <Chart title="TCPing · ms" theme={theme} viewState={state} onRetry={onRetry} fmt={ms} data={d.ping} series={d.pingSeries} bands={d.pingBands} />
    </div>
  );
}
