import { useEffect, useState } from "preact/hooks";
import type { HistoryRange, HubState, NodeHistoryResponse } from "../types";
import { api } from "../api";
import { billingLabel, cyclePct, fmtBytes, fmtGiB, fmtMiB, fmtRate, fmtUptime, zramRatio } from "../format";
import { SegMeter } from "./SegMeter";

interface DetailViewProps {
  hub: HubState;
  nodeId: string;
  onBack: () => void;
}

type ScopeModule = typeof import("./ScopeCharts");

export function DetailView({ hub, nodeId, onBack }: DetailViewProps) {
  const node = hub.nodes.find((n) => n.id === nodeId);
  const ranges: HistoryRange[] = hub.is_admin ? ["1h", "24h", "7d", "30d", "1y"] : ["24h", "7d", "30d"];
  const [range, setRange] = useState<HistoryRange>("24h");
  const [history, setHistory] = useState<NodeHistoryResponse | null>(null);
  const [ScopeMod, setScopeMod] = useState<ScopeModule | null>(null);

  useEffect(() => {
    if (!ranges.includes(range)) setRange("24h");
  }, [hub.is_admin]);

  // Lazy-load uPlot bundle only when user visits a node detail page
  useEffect(() => {
    let alive = true;
    import("./ScopeCharts").then((m) => {
      if (alive) setScopeMod(() => m);
    });
    return () => { alive = false; };
  }, []);

  useEffect(() => {
    if (!node) return;
    let alive = true;
    api
      .getHistory(node.id, range)
      .then((h) => { if (alive) setHistory(h); })
      .catch(() => { if (alive) setHistory(null); });
    return () => { alive = false; };
  }, [node?.id, range, hub.is_admin]);

  if (!node) {
    return (
      <div class="pn" style={{ padding: "24px" }}>
        <button class="b" onClick={onBack}>← 返回</button>
        <p class="mono t3">NODE NOT FOUND</p>
      </div>
    );
  }

  const cp = cyclePct(node.cycle_used_bytes, node.cycle_quota_gb);
  const targetName = (tid: number) =>
    hub.ping_targets.find((t) => t.id === tid)?.name || `#${tid}`;

  return (
    <div>
      <div class="tbar" style={{ marginBottom: "14px" }}>
        <div style={{ display: "flex", alignItems: "center", gap: "10px", flexWrap: "wrap" }}>
          <button class="b" onClick={onBack}>← 返回看板</button>
          <span class={`led ${node.online ? "on" : "off"}`} />
          {node.region ? <span class="rc">{node.region}</span> : null}
          <strong style={{ fontSize: "16px" }}>{node.name}</strong>
          {node.hidden ? <span class="tg tg-h">HIDDEN</span> : null}
          {hub.is_admin && node.geo_source ? <span class="tg">GEO:{node.geo_source}</span> : null}
        </div>
        <div class="r">
          <div class="bgp">
            {ranges.map((r) => (
              <button key={r} class={`b${range === r ? " on" : ""}`} onClick={() => setRange(r)}>
                {r}
              </button>
            ))}
          </div>
        </div>
      </div>

      {/* 6-cell KPI Strip */}
      <div class="kpi">
        <div>
          <div class="cap">CPU</div>
          <div class="val">{node.cpu ?? 0}%</div>
          <SegMeter pct={node.cpu ?? 0} small />
        </div>
        <div>
          <div class="cap">RAM</div>
          <div class="val">{node.ram_pct ?? 0}%</div>
          <SegMeter pct={node.ram_pct ?? 0} small />
        </div>
        <div>
          <div class="cap">ZRAM</div>
          <div class="val s3">{node.zram_pct ?? 0}%</div>
          <SegMeter pct={node.zram_pct ?? 0} variant="zram" small />
        </div>
        <div>
          <div class="cap">DISK</div>
          <div class="val">{node.disk_pct ?? 0}%</div>
          <SegMeter pct={node.disk_pct ?? 0} small />
        </div>
        <div>
          <div class="cap">RX ↓ / TX ↑</div>
          <div class="val" style={{ fontSize: "13px", lineHeight: 1.5 }}>
            <div class="s3">↓ {fmtRate(node.rx_bps)}</div>
            <div class="s2">↑ {fmtRate(node.tx_bps)}</div>
          </div>
        </div>
        <div>
          <div class="cap">CYCLE [{billingLabel(node.cycle_mode)}]</div>
          <div class={`val${cp >= 85 ? " wn" : ""}`}>{node.cycle_quota_gb ? `${cp}%` : "—"}</div>
          <SegMeter pct={cp} variant="secondary" small />
        </div>
      </div>

      {/* 2x2 Synchronized uPlot Oscilloscopes */}
      {ScopeMod ? (
        <ScopeMod.ScopeCharts history={history} pingTargets={hub.ping_targets} theme={hub.site.theme} />
      ) : (
        <div class="pn blk" style={{ padding: "32px", textAlign: "center" }}>
          <span class="mono t3">LOADING CHARTS...</span>
        </div>
      )}

      {/* 4-column Diagnostic Modules (4 -> 2 -> 1 responsive) */}
      <div class="diag">
        <div>
          <div class="cap">SYSTEM</div>
          <dl class="kv">
            <dt>OS</dt><dd>{node.os_full || node.os_family || "—"}</dd>
            <dt>ARCH</dt><dd>{node.arch || "—"} · {node.virt || "—"}</dd>
            <dt>CORES</dt><dd>{node.cores ?? "—"} vCPU</dd>
            <dt>LOAD</dt><dd>{(node.load1 ?? 0).toFixed(2)} / {(node.load5 ?? 0).toFixed(2)} / {(node.load15 ?? 0).toFixed(2)}</dd>
            <dt>UPTIME</dt><dd>{fmtUptime(node.uptime)}</dd>
            {hub.is_admin && node.kernel ? (<><dt>KERNEL</dt><dd>{node.kernel}</dd></>) : null}
          </dl>
        </div>

        <div>
          <div class="cap">MEMORY &amp; ZRAM</div>
          <dl class="kv">
            <dt>RAM</dt><dd>{fmtMiB(node.ram_used_mb)} / {fmtMiB(node.ram_total_mb)}</dd>
            <dt>SWAP</dt><dd>{fmtMiB(node.swap_used_mb)} / {fmtMiB(node.swap_total_mb)}</dd>
            <dt>ZRAM</dt><dd>{fmtMiB(node.zram_orig_mb)} → {fmtMiB(node.zram_compr_mb)}</dd>
            <dt>RATIO</dt><dd class="s3">{zramRatio(node.zram_orig_mb, node.zram_compr_mb)}</dd>
            <dt>DISK</dt><dd>{fmtGiB(node.disk_used_gb)} / {fmtGiB(node.disk_total_gb)}</dd>
          </dl>
        </div>

        <div>
          <div class="cap">TRAFFIC &amp; META</div>
          <dl class="kv">
            <dt>USED</dt><dd>{fmtBytes(node.cycle_used_bytes)}</dd>
            <dt>QUOTA</dt><dd>{node.cycle_quota_gb ? `${fmtGiB(node.cycle_quota_gb)} (D${node.reset_day})` : "未限制"}</dd>
            <dt>MODE</dt><dd>{billingLabel(node.cycle_mode)}</dd>
            {node.public_remark ? (<><dt>NOTE</dt><dd>{node.public_remark}</dd></>) : null}
            {hub.is_admin && node.ip ? (<><dt>IP</dt><dd>{node.ip}</dd></>) : null}
            {hub.is_admin && node.price ? (<><dt>BILL</dt><dd>{node.price} {node.expires_at ? `· ${node.expires_at}` : ""}</dd></>) : null}
            {hub.is_admin && node.private_remark ? (<><dt>PRIV</dt><dd>{node.private_remark}</dd></>) : null}
          </dl>
        </div>

        <div>
          <div class="cap">SOCKETS &amp; TCPING</div>
          <dl class="kv">
            <dt>TCP / UDP</dt><dd>{node.tcp ?? 0} / {node.udp ?? 0}</dd>
            {node.pings.length === 0 ? (
              <><dt>PROBES</dt><dd class="t3">暂无目标</dd></>
            ) : (
              node.pings.map((p) => (
                <>
                  <dt key={`k-${p.target_id}`}>{targetName(p.target_id)}</dt>
                  <dd key={`v-${p.target_id}`} class={p.ok ? "ac" : "er"}>
                    {p.ok ? `${p.rtt_ms.toFixed(1)} ms` : "TIMEOUT"}
                  </dd>
                </>
              ))
            )}
          </dl>
        </div>
      </div>
    </div>
  );
}
