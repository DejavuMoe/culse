import type { ComponentChildren } from "preact";
import { useCallback, useEffect, useMemo, useState } from "preact/hooks";
import type { HistoryRange, HubState, NodeHistoryResponse, ThemeId } from "../types";
import { EMPTY_RING, NODE_POINTS, type LiveTrail } from "../live";
import { api } from "../api";
import {
  billingLabel, cyclePct, daysLeft, fmtBytes, fmtDaysLeft, fmtDiskPair, fmtGiB, fmtMemPair, fmtMoney, fmtPrice,
  fmtUptime, monthlyPrice, pingGrade, zramRatio
} from "../format";
import { EXPIRY_SOON_DAYS, PingStrip, fmtLoad } from "./BoardView";
import { Icon } from "./Icon";
import { Meter } from "./Meter";
import { Pct, Rate } from "./Num";
import { Spark } from "./Spark";
import { Seg, errText } from "./ui";
import { follow } from "../router";
import type { ChartViewState } from "./ScopeCharts";
import { lang } from "../i18n";
import { common } from "../i18n/common";
import { detail } from "../i18n/detail";

interface DetailViewProps {
  hub: HubState;
  theme: ThemeId;
  trail: LiveTrail;
  nodeId: string;
}

type ScopeModule = typeof import("./ScopeCharts");

type ChunkState =
  | { kind: "loading" }
  | { kind: "ready"; mod: ScopeModule }
  | { kind: "failed" };

type HistoryState =
  | { kind: "loading"; range: HistoryRange }
  | { kind: "ready"; range: HistoryRange; data: NodeHistoryResponse }
  | { kind: "failed"; range: HistoryRange; message: string };

const Back = () => {
  const label = detail().allNodes;
  return <a class="bk" href="/" aria-label={label} data-tip={label} onClick={follow}><Icon name="back" size={16} /></a>;
};

/** The four history panels, named here so their boxes hold their place while the chart chunk loads. */
const CHART_KEYS = ["cpu", "mem", "net", "ping"] as const;

const RANGES: HistoryRange[] = ["1h", "24h", "7d", "30d", "1y"];
/** A range gains a point as often as the tier behind it is written: every minute, ten minutes or hour. */
const REFRESH_MS: Record<HistoryRange, number> = { "1h": 60_000, "24h": 60_000, "7d": 600_000, "30d": 600_000, "1y": 3_600_000 };

/** Sets technical values in the detail mono+CJK face: crisp monospace for Latin/digits, clean CJK sans for Chinese. */
function Row({ k, m, children }: { k: string; m?: boolean; children: ComponentChildren }) {
  return <div><dt>{k}</dt><dd class={m ? "detail-mono m" : "detail-mono"}>{children}</dd></div>;
}

function Gauge({ k, note, v, pct, warnAt, errAt, marker, children }: {
  k: string; note?: string; v: ComponentChildren; pct: number; warnAt?: number; errAt?: number; marker?: number; children: ComponentChildren;
}) {
  return (
    <div class="gz">
      <div class="g-k">{k}{note ? <em>{note}</em> : null}</div>
      <div class="g-v">{v}</div>
      <Meter pct={pct} warnAt={warnAt} errAt={errAt} marker={marker} label={k} />
      <div class="g-s">{children}</div>
    </div>
  );
}

export function DetailView({ hub, theme, trail, nodeId }: DetailViewProps) {
  const node = hub.nodes.find((n) => n.id === nodeId);
  const [range, setRange] = useState<HistoryRange>("24h");
  const [historyState, setHistoryState] = useState<HistoryState>({ kind: "loading", range: "24h" });
  const [chunk, setChunk] = useState<ChunkState>({ kind: "loading" });
  const [chunkTry, setChunkTry] = useState(0);
  const [histTry, setHistTry] = useState(0);

  // uPlot is a separate chunk, fetched only when a detail page opens.
  useEffect(() => {
    let alive = true;
    setChunk({ kind: "loading" });
    import("./ScopeCharts")
      .then((mod) => { if (alive) setChunk({ kind: "ready", mod }); })
      .catch(() => { if (alive) setChunk({ kind: "failed" }); });
    return () => { alive = false; };
  }, [chunkTry]);

  // History keeps up with the hub: aborted cleanly on range switch or unmount, and refreshed
  // as often as its tier gains a point or when returning to the tab.
  useEffect(() => {
    if (!node) return;
    const id = node.id;
    let alive = true;
    let seq = 0;
    let timer = 0;
    let activeAc: AbortController | null = null;

    const load = (first: boolean) => {
      const mine = ++seq;
      activeAc?.abort();
      const ac = new AbortController();
      activeAc = ac;
      const current = () => alive && mine === seq;
      if (first) setHistoryState({ kind: "loading", range });
      api
        .getHistory(id, range, ac.signal)
        .then((data) => {
          if (current()) setHistoryState({ kind: "ready", range, data });
        })
        .catch((err) => {
          if (!current() || (err instanceof DOMException && err.name === "AbortError")) return;
          // A background refresh failure keeps the curves already on screen; an initial/switch failure surfaces an error.
          // The raw code is kept and put into words when shown, so it follows a language switch.
          if (first) {
            const msg = err instanceof Error ? err.message : "Failed to fetch";
            setHistoryState({ kind: "failed", range, message: msg });
          }
        });
    };

    const arm = () => {
      clearInterval(timer);
      timer = window.setInterval(() => { if (!document.hidden) load(false); }, REFRESH_MS[range]);
    };
    const onShow = () => { if (!document.hidden) { load(false); arm(); } };
    load(true);
    arm();
    document.addEventListener("visibilitychange", onShow);
    return () => {
      alive = false;
      activeAc?.abort();
      clearInterval(timer);
      document.removeEventListener("visibilitychange", onShow);
    };
  }, [node?.id, range, hub.is_admin, histTry]);

  const retryHistory = useCallback(() => setHistTry((n) => n + 1), []);
  const retryChunk = useCallback(() => setChunkTry((n) => n + 1), []);

  const targetKey = hub.ping_targets.map((x) => `${x.id}:${x.name}`).join("|");
  const stableTargets = useMemo(() => hub.ping_targets, [targetKey]);
  const targetMap = useMemo(() => {
    const m = new Map<number, string>();
    for (const p of stableTargets) m.set(p.id, p.name);
    return m;
  }, [stableTargets]);

  const curLang = lang();
  const chartView: ChartViewState = useMemo(() => {
    if (historyState.range !== range || historyState.kind === "loading") return { kind: "loading" };
    if (historyState.kind === "failed") return { kind: "failed", message: errText(historyState.message) };
    return { kind: "ready", history: historyState.data };
  }, [historyState, range, curLang]);

  const t = detail();
  const c = common();

  if (!node) {
    return <div class="ph"><Back /><h1>{c.nodeMissing}</h1></div>;
  }

  const warnPct = hub.site.traffic_warn_pct ?? 85;
  const cp = cyclePct(node.cycle_used_bytes, node.cycle_quota_gb);
  const nt = trail.nodes.get(node.id);
  const pingSeq = nt?.pingSeq ?? 0;

  const price = fmtPrice(node.price, node.currency, node.bill_cycle);
  const perMonth = monthlyPrice(node.price, node.bill_cycle);
  const left = daysLeft(node.expires_at);
  const hasBilling = !!price || left !== null || !!node.public_remark || !!(hub.is_admin && node.private_remark);

  return (
    <div class="detail">
      <div class="ph">
        <Back />
        {node.region ? <span class="tag">{node.region}</span> : null}
        <h1 title={node.name}>{node.name}</h1>
        {node.online
          ? <span class="pill"><span class="d" />{c.online}</span>
          : <span class="pill off"><span class="d" />{c.offline}</span>}
      </div>

      <section class="pane gauges">
        <Gauge k="CPU" note={node.cores ? c.cores(node.cores) : undefined} v={<Pct value={node.cpu ?? 0} />} pct={node.cpu ?? 0}>
          {c.load} {fmtLoad(node.load1)} {fmtLoad(node.load5)} {fmtLoad(node.load15)}
        </Gauge>
        <Gauge k="RAM" v={<Pct value={node.ram_pct ?? 0} />} pct={node.ram_pct ?? 0}>
          {fmtMemPair(node.ram_used_mb, node.ram_total_mb)}
        </Gauge>
        <Gauge k={c.disk} v={<Pct value={node.disk_pct ?? 0} />} pct={node.disk_pct ?? 0}>
          {fmtDiskPair(node.disk_used_gb, node.disk_total_gb)}
        </Gauge>
        <Gauge
          k={t.cycleTraffic}
          v={node.cycle_quota_gb ? <Pct value={cp} class={cp >= warnPct ? "warn" : ""} /> : fmtBytes(node.cycle_used_bytes)}
          pct={node.cycle_quota_gb ? cp : 0}
          warnAt={warnPct}
          errAt={Math.max(warnPct, 97)}
          marker={node.cycle_quota_gb ? warnPct : undefined}
        >
          {node.cycle_quota_gb ? `${fmtBytes(node.cycle_used_bytes)} / ${fmtGiB(node.cycle_quota_gb)}` : t.noQuota}
        </Gauge>
      </section>

      <div class="duo">
        <section class="pane">
          <h2>{t.system}</h2>
          <dl class="kv">
            <Row k={t.os}>{node.os_full || node.os_family || "—"}</Row>
            <Row k={t.arch}>{[node.arch, node.virt].filter(Boolean).join(" · ") || "—"}</Row>
            {hub.is_admin && node.kernel ? <Row k={t.kernel}>{node.kernel}</Row> : null}
            <Row k={t.uptime}>{node.online ? fmtUptime(node.uptime) : "—"}</Row>
            <Row k="Swap" m>{node.swap_total_mb ? fmtMemPair(node.swap_used_mb, node.swap_total_mb) : <span class="i3">{t.off}</span>}</Row>
            <Row k="ZRAM" m>
              {node.zram_total_mb || node.zram_orig_mb || node.zram_orig_bytes ? (() => {
                const orig = node.zram_orig_bytes ?? node.zram_orig_mb ?? 0;
                const compr = node.zram_compr_bytes ?? node.zram_compr_mb ?? 0;
                const ratio = orig > 0 && compr > 0 ? zramRatio(orig, compr) : "";
                const pair = fmtMemPair(node.zram_orig_mb, node.zram_total_mb || node.zram_orig_mb);
                return ratio ? `${pair} · ${t.zramRatio(ratio)}` : pair;
              })() : <span class="i3">{t.off}</span>}
            </Row>
          </dl>

          {hasBilling ? (
            <>
              <h2>{t.billing}</h2>
              <dl class="kv">
                <Row k={t.price} m>
                  {price || c.free}
                  {perMonth !== null ? <span class="i3">{t.perMonth(fmtMoney(perMonth, node.currency))}</span> : null}
                </Row>
                <Row k={t.expires} m>
                  {left === null ? c.noExpiry : (
                    <>
                      {node.expires_at}
                      <span class={left < 0 ? "err" : left <= EXPIRY_SOON_DAYS ? "warn" : "i3"}>{fmtDaysLeft(left)}</span>
                    </>
                  )}
                </Row>
                {node.public_remark ? <Row k={t.note}>{node.public_remark}</Row> : null}
                {hub.is_admin && node.private_remark ? <Row k={t.privateNote}>{node.private_remark}</Row> : null}
              </dl>
            </>
          ) : null}
        </section>

        <section class="pane">
          <h2>{t.network}</h2>
          <div class="d-net">
            <span class="io up"><Icon name="up" size={14} /><Rate bps={node.tx_bps} /></span>
            <span class="io dn"><Icon name="down" size={14} /><Rate bps={node.rx_bps} /></span>
          </div>
          <div class="d-tr"><Spark a={nt?.rx ?? EMPTY_RING} b={nt?.tx ?? EMPTY_RING} cap={NODE_POINTS} tick={nt?.n ?? 0} hero /></div>
          <dl class="kv">
            <Row k={t.conns} m>TCP {node.tcp ?? 0}<span class="i3">UDP {node.udp ?? 0}</span></Row>
            <Row k={t.cycle}>{c.fmt.resetDay(node.reset_day)}<span class="i3">{billingLabel(node.cycle_mode)}</span></Row>
            <Row k={t.totalTraffic} m>
              <span class="io up"><Icon name="up" size={12} />{fmtBytes(node.total_tx_bytes)}</span>
              <span class="io dn"><Icon name="down" size={12} />{fmtBytes(node.total_rx_bytes)}</span>
            </Row>
          </dl>

          <h2>{t.latency}</h2>
          {node.pings.length === 0 ? (
            <p class="none">{t.noTargets}</p>
          ) : (
            <div class="pings wide">
              {node.pings.map((p) => {
                const g = p.ok ? pingGrade(p.rtt_ms) : "x";
                return [
                  <span key={`k${p.target_id}`} class="k">{targetMap.get(p.target_id) || `#${p.target_id}`}</span>,
                  <PingStrip key={`s${p.target_id}`} hist={nt?.ping.get(p.target_id)?.buf} seq={pingSeq} />,
                  <span key={`v${p.target_id}`} class={`v${g === "g" ? "" : g === "m" ? " warn" : " err"}`}>{p.ok ? `${p.rtt_ms.toFixed(1)} ms` : c.timeout}</span>
                ];
              })}
            </div>
          )}
        </section>
      </div>

      <section class="pane">
        <div class="charts-h">
          <h2>{t.history}</h2>
          <Seg label={t.rangeLabel} value={range} onChange={setRange} options={RANGES.map((r) => ({ value: r, label: t.range[r] }))} />
        </div>
        {chunk.kind === "ready" ? (
          <chunk.mod.ScopeCharts state={chartView} pingTargets={stableTargets} theme={theme} onRetry={retryHistory} />
        ) : (
          <div class="charts">
            {CHART_KEYS.map((k) => (
              <div key={k} class="chart">
                <div class="chart-h"><span class="t">{t.charts[k]}</span></div>
                <div class="nodata">
                  {chunk.kind === "failed" ? (
                    <>
                      <span>{t.chartsFailed}</span>
                      <button type="button" class="btn sm" onClick={retryChunk}>{c.retry}</button>
                    </>
                  ) : null}
                </div>
              </div>
            ))}
          </div>
        )}
      </section>
    </div>
  );
}
