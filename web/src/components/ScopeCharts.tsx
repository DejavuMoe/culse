import { useEffect, useRef } from "preact/hooks";
import uPlot from "uplot";
import "uplot/dist/uPlot.min.css";
import type { NodeHistoryResponse, PingTarget } from "../types";

interface ScopeChartsProps {
  history: NodeHistoryResponse | null;
  pingTargets: PingTarget[];
  theme: string;
}

function getColors(el: HTMLElement | null) {
  const cs = getComputedStyle(el?.closest(".culse-app") || document.documentElement);
  return {
    ac: cs.getPropertyValue("--ac").trim() || "#8fdc9c",
    acRgb: cs.getPropertyValue("--ac-rgb").trim() || "143,220,156",
    s2: cs.getPropertyValue("--s2").trim() || "#d6cf98",
    s3: cs.getPropertyValue("--s3").trim() || "#6bbfae",
    warn: cs.getPropertyValue("--warn").trim() || "#d8b56c",
    ln: cs.getPropertyValue("--ln").trim() || "#1e231e",
    tx3: cs.getPropertyValue("--tx3").trim() || "#636c61"
  };
}

function ChartBox({
  title,
  subtitle,
  data,
  series,
  unit,
  theme
}: {
  title: string;
  subtitle: string;
  data: uPlot.AlignedData;
  series: uPlot.Series[];
  unit: string;
  theme: string;
}) {
  const hostRef = useRef<HTMLDivElement | null>(null);

  useEffect(() => {
    const host = hostRef.current;
    if (!host) return;
    host.innerHTML = "";
    const c = getColors(host);
    const width = Math.max(260, host.clientWidth || 420);

    if (!data[0] || data[0].length === 0) {
      host.innerHTML = `<div class="mono t3" style="height:180px;display:grid;place-items:center;font-size:11px">NO DATA IN WINDOW</div>`;
      return;
    }

    const opts: uPlot.Options = {
      width,
      height: 185,
      cursor: { sync: { key: "culse-scope" }, drag: { x: false, y: false } },
      scales: { x: { time: true } },
      axes: [
        { stroke: c.tx3, grid: { stroke: c.ln, width: 1 }, ticks: { stroke: c.ln } },
        {
          stroke: c.tx3,
          size: 46,
          grid: { stroke: c.ln, width: 1 },
          ticks: { stroke: c.ln },
          values: (_u, vals) => vals.map((v) => `${Math.round(v)}${unit}`)
        }
      ],
      series: [{ label: "TIME" }, ...series]
    };

    const plot = new uPlot(opts, data, host);
    const ro = new ResizeObserver(() => {
      if (host.clientWidth > 100) plot.setSize({ width: host.clientWidth, height: 185 });
    });
    ro.observe(host);

    return () => {
      ro.disconnect();
      plot.destroy();
    };
  }, [data, theme]);

  return (
    <div class="scope">
      <div class="scope-h">
        <span class="cap">{title}</span>
        <span class="mono t3" style={{ fontSize: "10.5px" }}>{subtitle}</span>
      </div>
      <div ref={hostRef} />
    </div>
  );
}

export function ScopeCharts({ history, pingTargets, theme }: ScopeChartsProps) {
  const hostRef = useRef<HTMLDivElement | null>(null);
  const c = getColors(hostRef.current);

  const pts = history?.metrics || [];
  const ts = pts.map((p) => p.ts);
  const cpu = pts.map((p) => p.cpu);
  const cpuMax = pts.map((p) => p.cpu_max ?? p.cpu);
  const mem = pts.map((p) => p.mem);
  const zram = pts.map((p) => p.zram);
  const swap = pts.map((p) => p.swap);
  const rxK = pts.map((p) => Math.round(p.rx / 1024));
  const txK = pts.map((p) => Math.round(p.tx / 1024));

  // Group ping history by timestamp & target_id
  const pingByTs = new Map<number, Map<number, number>>();
  for (const p of history?.pings || []) {
    let row = pingByTs.get(p.ts);
    if (!row) { row = new Map(); pingByTs.set(p.ts, row); }
    row.set(p.target_id, p.rtt_ms);
  }
  const pTs = [...pingByTs.keys()].sort((a, b) => a - b);
  const activeTargets = pingTargets.slice(0, 4);
  const pingCols = activeTargets.map((t) =>
    pTs.map((tStamp) => pingByTs.get(tStamp)?.get(t.id) ?? null)
  );
  const palette = [c.ac, c.s3, c.s2, c.warn];

  return (
    <div class="scopes" ref={hostRef}>
      <ChartBox
        title="[01] CPU %"
        subtitle={history?.fine ? "AVG / MAX" : "AVG"}
        theme={theme}
        unit="%"
        data={history?.fine ? [ts, cpu, cpuMax] : [ts, cpu]}
        series={
          history?.fine
            ? [
                { label: "CPU", stroke: c.ac, width: 1.6 },
                { label: "MAX", stroke: `rgba(${c.acRgb}, 0.45)`, width: 1, dash: [3, 3] }
              ]
            : [{ label: "CPU", stroke: c.ac, width: 1.6 }]
        }
      />

      <ChartBox
        title="[02] RAM / ZRAM / SWAP"
        subtitle="%"
        theme={theme}
        unit="%"
        data={[ts, mem, zram, swap]}
        series={[
          { label: "RAM", stroke: c.ac, width: 1.6 },
          { label: "ZRAM", stroke: c.s3, width: 1.4 },
          { label: "SWAP", stroke: c.s2, width: 1.2 }
        ]}
      />

      <ChartBox
        title="[03] NETWORK RX / TX"
        subtitle="KiB/s"
        theme={theme}
        unit="K"
        data={[ts, rxK, txK]}
        series={[
          { label: "RX ↓", stroke: c.s3, width: 1.5 },
          { label: "TX ↑", stroke: c.s2, width: 1.5 }
        ]}
      />

      <ChartBox
        title="[04] TCPING RTT"
        subtitle="ms"
        theme={theme}
        unit="ms"
        data={[pTs, ...pingCols]}
        series={activeTargets.map((t, i) => ({
          label: t.name,
          stroke: palette[i % palette.length],
          width: 1.5
        }))}
      />
    </div>
  );
}
