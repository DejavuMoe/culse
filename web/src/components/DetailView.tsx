import type { ComponentChildren } from "preact";
import { useCallback, useEffect, useMemo, useRef, useState } from "preact/hooks";
import type { HistoryRange, HubState, NodeHistoryResponse, PingTarget, ThemeId } from "../types";
import { EMPTY_RING, NODE_POINTS, type LiveTrail } from "../live";
import { api } from "../api";
import {
  billingLabel, cyclePct, daysLeft, fmtBytes, fmtDaysLeft, fmtDiskPair, fmtGiB, fmtLoss, fmtMemPair, fmtMoney, fmtPrice,
  fmtUptime, monthlyPrice, pingGrade, spanGrade, zramRatio
} from "../format";
import { EXPIRY_SOON_DAYS, fmtLoad } from "./BoardView";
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
  /** prev: the range shown before, kept on screen until this one arrives */
  | { kind: "loading"; range: HistoryRange; prev?: NodeHistoryResponse }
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

/* ------------------------------------------------------------------ latency */

/** The latency strip always has this many bars, whatever the range: each is a 24th of it. */
const STRIP_SLOTS = 24;
const SLOT_IDX = Array.from({ length: STRIP_SLOTS }, (_, i) => i);
/** Each range's length in seconds, as the hub cuts it. */
const RANGE_SPAN: Record<HistoryRange, number> = { "1h": 3600, "24h": 86400, "7d": 604800, "30d": 2592000, "1y": 366 * 86400 };

/** A stretch of one target's probes: mean latency of the probes that answered (null if none did), mean loss in %, buckets seen. */
interface Span { rtt: number | null; loss: number; n: number }
interface LatRow { id: number; name: string; slots: Span[]; all: Span }
interface LatGrid { range: HistoryRange; start: number; slot: number; now: number; rows: LatRow[] }

/**
 * Lays a range's ping buckets on a grid of 24 equal slots ending with the one that holds the hub's
 * "now". Slots sit on whole multiples of their length, so a refresh only moves the bars when a slot
 * fills up. A bucket's latency counts by the share of its probes that answered.
 */
function latencyGrid(h: NodeHistoryResponse, targets: PingTarget[]): LatGrid {
  const span = RANGE_SPAN[h.range] ?? RANGE_SPAN["24h"];
  const slot = span / STRIP_SLOTS;
  const now = h.now > 0 ? h.now : Math.floor(Date.now() / 1000);
  const end = (Math.floor(now / slot) + 1) * slot;
  const start = end - span;

  type Sum = { w: number; rw: number; loss: number; n: number };
  const blank = (): Sum => ({ w: 0, rw: 0, loss: 0, n: 0 });
  const sums = new Map<number, { slots: Sum[]; all: Sum }>();
  for (const t of targets) sums.set(t.id, { slots: SLOT_IDX.map(blank), all: blank() });
  for (const p of h.pings || []) {
    const s = sums.get(p.target_id);
    if (!s || p.ts < start || p.ts >= end) continue;
    const loss = Math.min(100, Math.max(0, p.loss || 0));
    const w = 1 - loss / 100;
    for (const a of [s.slots[Math.floor((p.ts - start) / slot)], s.all]) {
      a.n++;
      a.loss += loss;
      if (w > 0) { a.w += w; a.rw += p.rtt_ms * w; }
    }
  }
  const done = (a: Sum): Span => ({ rtt: a.w > 0 ? a.rw / a.w : null, loss: a.n > 0 ? a.loss / a.n : 0, n: a.n });
  const rows = targets.map((t) => {
    const s = sums.get(t.id)!;
    return { id: t.id, name: t.name, slots: s.slots.map(done), all: done(s.all) };
  });
  return { range: h.range, start, slot, now, rows };
}

const p2 = (n: number) => String(n).padStart(2, "0");
const hhmm = (d: Date) => `${p2(d.getHours())}:${p2(d.getMinutes())}`;
const mmdd = (d: Date) => `${p2(d.getMonth() + 1)}-${p2(d.getDate())}`;

/** The time a slot covers; the slot still filling ends at "now". */
function slotWindow(g: LatGrid, i: number): string {
  const from = g.start + i * g.slot;
  const a = new Date(from * 1000);
  const b = new Date(Math.min(from + g.slot, g.now) * 1000);
  if (g.range === "1y") return `${mmdd(a)} – ${mmdd(b)}`;
  if (g.range === "1h" || g.range === "24h") return `${hhmm(a)} – ${hhmm(b)}`;
  return mmdd(a) === mmdd(b) ? `${mmdd(a)} ${hhmm(a)} – ${hhmm(b)}` : `${mmdd(a)} ${hhmm(a)} – ${mmdd(b)} ${hhmm(b)}`;
}

const fmtRtt = (ms: number) => `${ms >= 1000 ? Math.round(ms) : ms.toFixed(1)} ms`;

/**
 * One row per TCPing target for the chosen range: 24 bars, then the range's mean latency and, when
 * any target lost probes, its loss. Pointing at a bar puts that slot's figures in place of the
 * range's and its time beside the heading.
 */
function Latency({ grid, targets, stale, failed }: { grid: LatGrid | null; targets: PingTarget[]; stale: boolean; failed: boolean }) {
  const [hover, setHover] = useState<number | null>(null);
  const boxRef = useRef<HTMLDivElement | null>(null);
  const t = detail();
  const c = common();
  const at = grid && hover !== null ? hover : null;

  const onMove = (e: PointerEvent) => {
    const strip = boxRef.current?.querySelector<HTMLElement>(".strip-p");
    if (!grid || !strip) return;
    const rc = strip.getBoundingClientRect();
    const x = e.clientX - rc.left;
    setHover(rc.width > 0 && x >= 0 && x <= rc.width ? Math.min(STRIP_SLOTS - 1, Math.floor((x / rc.width) * STRIP_SLOTS)) : null);
  };

  const rows = grid ? grid.rows : targets.map((x) => ({ id: x.id, name: x.name, slots: null, all: null }));
  // The loss column is always there and stays blank on rows without loss, so a range or a refresh
  // that brings the first lost probe never moves the strips.
  return (
    <div class="lat">
      <div class="lat-h">
        <h2>{t.latency}</h2>
        {at !== null && grid ? <span class="chart-ro">{slotWindow(grid, at)}</span> : null}
      </div>
      {targets.length === 0 ? (
        <p class="none">{t.noTargets}</p>
      ) : (
        <div
          ref={boxRef}
          class={`pings wide${at !== null ? " hov" : ""}${stale ? " stale" : ""}`}
          onPointerMove={onMove}
          onPointerLeave={() => setHover(null)}
        >
          {rows.map((r) => {
            const s = r.slots && r.all ? (at !== null ? r.slots[at] : r.all) : null;
            let v = failed ? "—" : "";
            let vc = "i3";
            if (s && s.n === 0) v = "—";
            else if (s && s.rtt === null) { v = c.timeout; vc = "err"; }
            else if (s && s.rtt !== null) {
              const g = pingGrade(s.rtt);
              v = fmtRtt(s.rtt);
              vc = g === "g" ? "" : g === "m" ? "warn" : "err";
            }
            const lost = s !== null && s.n > 0 && s.loss > 0;
            return [
              <span key={`k${r.id}`} class="k">{r.name}</span>,
              <span key={`s${r.id}`} class="strip-p" aria-hidden="true">
                {SLOT_IDX.map((i) => {
                  const x = r.slots?.[i];
                  const g = x && x.n > 0 ? `p-${spanGrade(x.rtt, x.loss)}` : "";
                  return <i key={i} class={i === at ? (g ? `${g} on` : "on") : g || undefined} />;
                })}
              </span>,
              <span key={`v${r.id}`} class={vc ? `v ${vc}` : "v"}>{v}</span>,
              <span key={`l${r.id}`} class={`l${!lost ? "" : s!.loss >= 5 ? " err" : s!.loss >= 1 ? " warn" : " i3"}`}>
                {lost ? t.loss(fmtLoss(s!.loss)) : ""}
              </span>
            ];
          })}
        </div>
      )}
    </div>
  );
}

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
      // A range switch keeps what is on screen (dimmed) until the new range arrives, never a blank.
      if (first) {
        setHistoryState((s) => {
          const shown = s.kind === "ready" ? s.data : s.kind === "loading" ? s.prev : undefined;
          return { kind: "loading", range, prev: shown && shown.node_id === id ? shown : undefined };
        });
      }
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

  const targetKey = hub.ping_targets.map((x) => `${x.id}:${x.name}:${x.enabled === false ? 0 : 1}`).join("|");
  const stableTargets = useMemo(() => hub.ping_targets, [targetKey]);
  const liveTargets = useMemo(() => stableTargets.filter((x) => x.enabled !== false), [stableTargets]);

  const curLang = lang();
  const chartView: ChartViewState = useMemo(() => {
    const s = historyState;
    if (s.kind === "ready" && s.data.node_id === nodeId) {
      return s.range === range ? { kind: "ready", history: s.data } : { kind: "ready", history: s.data, stale: true };
    }
    if (s.kind === "loading" && s.prev && s.prev.node_id === nodeId) return { kind: "ready", history: s.prev, stale: true };
    if (s.kind === "failed" && s.range === range) return { kind: "failed", message: errText(s.message) };
    return { kind: "loading" };
  }, [historyState, range, nodeId, curLang]);

  const shownHistory = chartView.kind === "ready" ? chartView.history : null;
  const latGrid = useMemo(() => (shownHistory ? latencyGrid(shownHistory, liveTargets) : null), [shownHistory, liveTargets]);

  const t = detail();
  const c = common();

  if (!node) {
    return <div class="ph"><Back /><h1>{c.nodeMissing}</h1></div>;
  }

  const warnPct = hub.site.traffic_warn_pct ?? 85;
  const cp = cyclePct(node.cycle_used_bytes, node.cycle_quota_gb);
  const nt = trail.nodes.get(node.id);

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

          <Latency
            grid={latGrid}
            targets={liveTargets}
            stale={chartView.kind === "ready" && !!chartView.stale}
            failed={chartView.kind === "failed"}
          />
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
