import { useEffect, useMemo, useRef } from "preact/hooks";
import uPlot from "uplot";
import "uplot/dist/uPlot.min.css";
import type { NodeHistoryResponse, PingTarget, ThemeId } from "../types";

interface ScopeChartsProps {
  history: NodeHistoryResponse | null;
  loading: boolean;
  pingTargets: PingTarget[];
  theme: ThemeId;
}

type Tok = "bar" | "ink3" | "rx" | "tx" | "ok" | "warn" | "err";

interface Colors extends Record<Tok, string> { line: string; mono: string; }

/** Tokens live on <html>; App applies them in a layout effect before these passive effects run. */
function readColors(): Colors {
  const cs = getComputedStyle(document.documentElement);
  const g = (k: string, d: string) => cs.getPropertyValue(k).trim() || d;
  return {
    bar: g("--bar", "#2b2a27"),
    ink3: g("--ink-3", "#78746d"),
    rx: g("--rx", "#3b72a8"),
    tx: g("--tx", "#c45a2a"),
    ok: g("--ok", "#4c8a49"),
    warn: g("--warn", "#b5761c"),
    err: g("--err", "#c4472f"),
    line: g("--line", "rgba(31,30,28,.085)"),
    mono: g("--mono", "monospace")
  };
}

function withAlpha(hex: string, a: number): string {
  const m = hex.match(/^#([0-9a-f]{6})$/i);
  if (!m) return hex;
  const n = parseInt(m[1], 16);
  return `rgba(${(n >> 16) & 255},${(n >> 8) & 255},${n & 255},${a})`;
}

interface SeriesSpec { label: string; tok: Tok; dash?: boolean; fill?: boolean; faint?: boolean; }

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

function Chart({ title, data, series, fmt, theme, loading }: {
  title: string;
  data: uPlot.AlignedData;
  series: SeriesSpec[];
  fmt: (v: number) => string;
  theme: ThemeId;
  loading: boolean;
}) {
  const host = useRef<HTMLDivElement | null>(null);
  const plot = useRef<uPlot | null>(null);
  const shown = useRef<uPlot.AlignedData | null>(null);
  const latest = useRef(data);
  latest.current = data;
  const empty = !data[0] || data[0].length < 2 || series.length === 0;
  // What the plot is built from, apart from its points: a change here needs a new plot.
  const shape = series.map((s) => `${s.label}/${s.tok}/${s.dash ? 1 : 0}${s.fill ? 1 : 0}${s.faint ? 1 : 0}`).join("|");

  useEffect(() => {
    const el = host.current;
    if (!el || empty) return;
    el.innerHTML = "";
    const c = readColors();
    const font = `11px ${c.mono}`;
    const axis = { stroke: c.ink3, font, grid: { stroke: c.line, width: 1 }, ticks: { show: false }, border: { show: false } };

    const u = new uPlot(
      {
        width: Math.max(240, el.clientWidth || 400),
        height: H,
        padding: [6, 18, 0, 0], // room for half of the last tick label
        legend: { show: false },
        cursor: { sync: { key: "culse-scope" }, drag: { x: false, y: false }, points: { size: 5 } },
        scales: { x: { time: true }, y: { range: (_u, _min, max) => [0, max > 0 ? max * 1.12 : 1] } },
        axes: [
          { ...axis, space: 70, values: xTicks },
          { ...axis, size: 44, space: 32, values: (_u, vals) => vals.map((v) => fmt(v)) }
        ],
        series: [
          {},
          ...series.map((s) => {
            const col = c[s.tok];
            return {
              label: s.label,
              stroke: s.faint ? withAlpha(col, 0.5) : col,
              width: s.faint ? 1 : 1.5,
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
      if (el.clientWidth > 100) u.setSize({ width: el.clientWidth, height: H });
    });
    ro.observe(el);
    return () => { ro.disconnect(); u.destroy(); plot.current = null; shown.current = null; };
  }, [theme, empty, shape]);

  // Fresh points go into the plot that is already on screen, so a refresh redraws the curves and nothing else.
  useEffect(() => {
    if (!plot.current || shown.current === data) return;
    plot.current.setData(data);
    shown.current = data;
  }, [data]);

  return (
    <div class="chart">
      <div class="chart-h">
        <span class="t">{title}</span>
        <span class="lg">
          {series.map((s) => (
            <span key={s.label}><i class={s.dash ? "d" : ""} style={{ color: `var(--${s.tok === "ink3" ? "ink-3" : s.tok})` }} />{s.label}</span>
          ))}
        </span>
      </div>
      {empty ? <div class="nodata">{loading ? "正在读取…" : "这个时间段还没有数据"}</div> : <div ref={host} />}
    </div>
  );
}

const pct = (v: number) => `${Math.round(v)}%`;
const rate = (v: number) => (v >= 1024 * 1024 ? `${(v / 1048576).toFixed(v >= 10485760 ? 0 : 1)}M` : v >= 1024 ? `${Math.round(v / 1024)}K` : `${Math.round(v)}`);
const ms = (v: number) => `${Math.round(v)}`;

export function ScopeCharts({ history, loading, pingTargets, theme }: ScopeChartsProps) {
  // Memoise on the fetched history so live ticks don't rebuild the charts.
  const d = useMemo(() => {
    const pts = history?.metrics || [];
    const ts = pts.map((p) => p.ts);
    const fine = !!history?.fine;
    const cpu: uPlot.AlignedData = fine
      ? [ts, pts.map((p) => p.cpu), pts.map((p) => p.cpu_max ?? p.cpu)]
      : [ts, pts.map((p) => p.cpu)];
    const mem: uPlot.AlignedData = [ts, pts.map((p) => p.mem), pts.map((p) => p.zram), pts.map((p) => p.swap)];
    const net: uPlot.AlignedData = [ts, pts.map((p) => p.rx), pts.map((p) => p.tx)];

    const byTs = new Map<number, Map<number, number>>();
    for (const p of history?.pings || []) {
      let row = byTs.get(p.ts);
      if (!row) { row = new Map(); byTs.set(p.ts, row); }
      row.set(p.target_id, p.rtt_ms);
    }
    const pTs = [...byTs.keys()].sort((a, b) => a - b);
    const targets = pingTargets.slice(0, 5);
    const ping = [pTs, ...targets.map((t) => pTs.map((x) => byTs.get(x)?.get(t.id) ?? null))] as uPlot.AlignedData;
    return { fine, cpu, mem, net, ping, targets };
  }, [history, pingTargets.map((t) => `${t.id}:${t.name}`).join("|")]);

  const pingToks: Tok[] = ["rx", "tx", "ok", "warn", "ink3"];

  return (
    <div class="charts">
      <Chart
        title="CPU · %"
        theme={theme}
        loading={loading}
        fmt={pct}
        data={d.cpu}
        series={d.fine ? [{ label: "平均", tok: "bar", fill: true }, { label: "峰值", tok: "ink3", dash: true }] : [{ label: "平均", tok: "bar", fill: true }]}
      />
      <Chart
        title="内存 · %"
        theme={theme}
        loading={loading}
        fmt={pct}
        data={d.mem}
        series={[{ label: "内存", tok: "bar", fill: true }, { label: "ZRAM", tok: "rx" }, { label: "Swap", tok: "warn", dash: true }]}
      />
      <Chart
        title="网络 · B/s"
        theme={theme}
        loading={loading}
        fmt={rate}
        data={d.net}
        series={[{ label: "下行", tok: "rx", fill: true }, { label: "上行", tok: "tx", dash: true }]}
      />
      <Chart
        title="TCPing · ms"
        theme={theme}
        loading={loading}
        fmt={ms}
        data={d.ping}
        series={d.targets.map((t, i) => ({ label: t.name, tok: pingToks[i % pingToks.length] }))}
      />
    </div>
  );
}
