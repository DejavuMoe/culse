import type { ComponentChildren } from "preact";
import { useEffect, useState } from "preact/hooks";
import type { HistoryRange, HubState, NodeHistoryResponse, ThemeId } from "../types";
import type { LiveTrail } from "../live";
import { NODE_POINTS } from "../live";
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
import { Seg } from "./ui";
import { follow } from "../router";

interface DetailViewProps {
  hub: HubState;
  theme: ThemeId;
  trail: LiveTrail;
  nodeId: string;
}

type ScopeModule = typeof import("./ScopeCharts");

const Back = () => <a class="bk" href="/" aria-label="全部节点" data-tip="全部节点" onClick={follow}><Icon name="back" size={16} /></a>;

/** The four history panels, named here so their boxes hold their place while the chart chunk loads. */
const CHART_TITLES = ["CPU · %", "内存 · %", "网络 · B/s", "TCPing · ms"];

const RANGES: HistoryRange[] = ["1h", "24h", "7d", "30d", "1y"];
const RANGE_LABEL: Record<HistoryRange, string> = { "1h": "1 小时", "24h": "24 小时", "7d": "7 天", "30d": "30 天", "1y": "1 年" };
/** A range gains a point as often as the tier behind it is written: every minute, ten minutes or hour. */
const REFRESH_MS: Record<HistoryRange, number> = { "1h": 60_000, "24h": 60_000, "7d": 600_000, "30d": 600_000, "1y": 3_600_000 };

/** `m` sets the value in the mono face: use it for figures, not for prose. */
function Row({ k, m, children }: { k: string; m?: boolean; children: ComponentChildren }) {
  return <div><dt>{k}</dt><dd class={m ? "m" : undefined}>{children}</dd></div>;
}

function Gauge({ k, note, v, pct, warnAt, errAt, marker, children }: {
  k: string; note?: string; v: ComponentChildren; pct: number; warnAt?: number; errAt?: number; marker?: number; children: ComponentChildren;
}) {
  return (
    <div class="gz">
      <div class="g-k">{k}{note ? <em>{note}</em> : null}</div>
      <div class="g-v">{v}</div>
      <Meter pct={pct} warnAt={warnAt} errAt={errAt} marker={marker} />
      <div class="g-s">{children}</div>
    </div>
  );
}

export function DetailView({ hub, theme, trail, nodeId }: DetailViewProps) {
  const node = hub.nodes.find((n) => n.id === nodeId);
  const [range, setRange] = useState<HistoryRange>("24h");
  const [history, setHistory] = useState<NodeHistoryResponse | null>(null);
  const [loading, setLoading] = useState(true);
  const [Scope, setScope] = useState<ScopeModule | null>(null);

  // uPlot is a separate chunk, fetched only when a detail page opens.
  useEffect(() => {
    let alive = true;
    import("./ScopeCharts").then((m) => { if (alive) setScope(() => m); });
    return () => { alive = false; };
  }, []);

  // History keeps up with the hub: it is read again as often as its range gains a point, and on
  // returning to the tab. A refresh that fails leaves the last curves in place.
  useEffect(() => {
    if (!node) return;
    const id = node.id;
    let alive = true;
    let seq = 0;
    let timer = 0;
    const load = (first: boolean) => {
      const mine = ++seq;
      const current = () => alive && mine === seq;
      if (first) setLoading(true);
      api
        .getHistory(id, range)
        .then((h) => { if (current()) setHistory(h); })
        .catch(() => { if (current() && first) setHistory(null); })
        .finally(() => { if (current()) setLoading(false); });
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
      clearInterval(timer);
      document.removeEventListener("visibilitychange", onShow);
    };
  }, [node?.id, range, hub.is_admin]);

  if (!node) {
    return <div class="ph"><Back /><h1>找不到这个节点</h1></div>;
  }

  const warnPct = hub.site.traffic_warn_pct ?? 85;
  const cp = cyclePct(node.cycle_used_bytes, node.cycle_quota_gb);
  const t = trail.nodes.get(node.id);
  const targetName = (id: number) => hub.ping_targets.find((x) => x.id === id)?.name || `#${id}`;

  const price = fmtPrice(node.price, node.currency, node.bill_cycle);
  const perMonth = monthlyPrice(node.price, node.bill_cycle);
  const left = daysLeft(node.expires_at);
  const hasBilling = !!price || left !== null || !!node.public_remark || !!(hub.is_admin && node.private_remark);

  return (
    <>
      <div class="ph">
        <Back />
        {node.region ? <span class="tag">{node.region}</span> : null}
        <h1>{node.name}</h1>
        {node.online
          ? <span class="pill"><span class="d" />在线</span>
          : <span class="pill off"><span class="d" />离线</span>}
      </div>

      <section class="pane gauges">
        <Gauge k="CPU" note={node.cores ? `${node.cores} 核` : undefined} v={<Pct value={node.cpu ?? 0} />} pct={node.cpu ?? 0}>
          负载 {fmtLoad(node.load1)} {fmtLoad(node.load5)} {fmtLoad(node.load15)}
        </Gauge>
        <Gauge k="RAM" v={<Pct value={node.ram_pct ?? 0} />} pct={node.ram_pct ?? 0}>
          {fmtMemPair(node.ram_used_mb, node.ram_total_mb)}
        </Gauge>
        <Gauge k="硬盘" v={<Pct value={node.disk_pct ?? 0} />} pct={node.disk_pct ?? 0}>
          {fmtDiskPair(node.disk_used_gb, node.disk_total_gb)}
        </Gauge>
        <Gauge
          k="本期流量"
          v={node.cycle_quota_gb ? <Pct value={cp} class={cp >= warnPct ? "warn" : ""} /> : fmtBytes(node.cycle_used_bytes)}
          pct={node.cycle_quota_gb ? cp : 0}
          warnAt={warnPct}
          errAt={Math.max(warnPct, 97)}
          marker={node.cycle_quota_gb ? warnPct : undefined}
        >
          {node.cycle_quota_gb ? `${fmtBytes(node.cycle_used_bytes)} / ${fmtGiB(node.cycle_quota_gb)}` : "不限额"}
        </Gauge>
      </section>

      <div class="duo">
        <section class="pane">
          <h2>系统</h2>
          <dl class="kv">
            <Row k="发行版">{node.os_full || node.os_family || "—"}</Row>
            <Row k="架构">{[node.arch, node.virt].filter(Boolean).join(" · ") || "—"}</Row>
            {hub.is_admin && node.kernel ? <Row k="内核">{node.kernel}</Row> : null}
            <Row k="运行时间">{node.online ? fmtUptime(node.uptime) : "—"}</Row>
            <Row k="Swap" m>{node.swap_total_mb ? fmtMemPair(node.swap_used_mb, node.swap_total_mb) : <span class="i3">未启用</span>}</Row>
            <Row k="ZRAM" m>
              {node.zram_total_mb || node.zram_orig_mb || node.zram_orig_bytes ? (() => {
                const orig = node.zram_orig_bytes ?? node.zram_orig_mb ?? 0;
                const compr = node.zram_compr_bytes ?? node.zram_compr_mb ?? 0;
                const ratio = orig > 0 && compr > 0 ? zramRatio(orig, compr) : "";
                const pair = fmtMemPair(node.zram_orig_mb, node.zram_total_mb || node.zram_orig_mb);
                return ratio ? `${pair} · 压缩 ${ratio}` : pair;
              })() : <span class="i3">未启用</span>}
            </Row>
          </dl>

          {hasBilling ? (
            <>
              <h2>账单</h2>
              <dl class="kv">
                <Row k="价格" m>
                  {price || "免费"}
                  {perMonth !== null ? <span class="i3">折合 {fmtMoney(perMonth, node.currency)} / 月</span> : null}
                </Row>
                <Row k="到期" m>
                  {left === null ? "长期" : (
                    <>
                      {node.expires_at}
                      <span class={left < 0 ? "err" : left <= EXPIRY_SOON_DAYS ? "warn" : "i3"}>{fmtDaysLeft(left)}</span>
                    </>
                  )}
                </Row>
                {node.public_remark ? <Row k="备注">{node.public_remark}</Row> : null}
                {hub.is_admin && node.private_remark ? <Row k="私有备注">{node.private_remark}</Row> : null}
              </dl>
            </>
          ) : null}
        </section>

        <section class="pane">
          <h2>网络</h2>
          <div class="d-net">
            <span class="io up"><Icon name="up" size={14} /><Rate bps={node.tx_bps} /></span>
            <span class="io dn"><Icon name="down" size={14} /><Rate bps={node.rx_bps} /></span>
          </div>
          <div class="d-tr"><Spark a={t?.rx || []} b={t?.tx || []} cap={NODE_POINTS} tick={t?.n ?? 0} area /></div>
          <dl class="kv">
            <Row k="连接" m>TCP {node.tcp ?? 0}<span class="i3">UDP {node.udp ?? 0}</span></Row>
            <Row k="流量周期">每月 {node.reset_day} 日重置<span class="i3">{billingLabel(node.cycle_mode)}</span></Row>
            <Row k="累计流量" m>
              <span class="io up"><Icon name="up" size={12} />{fmtBytes(node.total_tx_bytes)}</span>
              <span class="io dn"><Icon name="down" size={12} />{fmtBytes(node.total_rx_bytes)}</span>
            </Row>
          </dl>

          <h2>延迟</h2>
          {node.pings.length === 0 ? (
            <p class="none">没有配置 TCPing 目标</p>
          ) : (
            <div class="pings wide">
              {node.pings.map((p) => {
                const g = p.ok ? pingGrade(p.rtt_ms) : "x";
                return [
                  <span key={`k${p.target_id}`} class="k">{targetName(p.target_id)}</span>,
                  <PingStrip key={`s${p.target_id}`} hist={t?.ping.get(p.target_id) || []} />,
                  <span key={`v${p.target_id}`} class={`v${g === "g" ? "" : g === "m" ? " warn" : " err"}`}>{p.ok ? `${p.rtt_ms.toFixed(1)} ms` : "超时"}</span>
                ];
              })}
            </div>
          )}
        </section>
      </div>

      <section class="pane">
        <div class="charts-h">
          <h2>历史</h2>
          <Seg label="时间范围" value={range} onChange={setRange} options={RANGES.map((r) => ({ value: r, label: RANGE_LABEL[r] }))} />
        </div>
        {Scope ? (
          <Scope.ScopeCharts history={history} loading={loading} pingTargets={hub.ping_targets} theme={theme} />
        ) : (
          <div class="charts">
            {CHART_TITLES.map((t) => (
              <div key={t} class="chart"><div class="chart-h"><span class="t">{t}</span></div><div class="nodata" /></div>
            ))}
          </div>
        )}
      </section>
    </>
  );
}
