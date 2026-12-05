import { useState } from "preact/hooks";
import type { HubState, NodeState } from "../types";
import { billingLabel, cyclePct, fmtBytes, fmtGiB, fmtMiB, fmtRate, fmtUptime, zramRatio } from "../format";
import { Globe } from "./Globe";
import { SegMeter } from "./SegMeter";

interface BoardViewProps {
  hub: HubState;
  search: string;
  globeOpen: boolean;
  onToggleGlobe: () => void;
  onOpenNode: (id: string) => void;
}

export function BoardView({ hub, search, globeOpen, onToggleGlobe, onOpenNode }: BoardViewProps) {
  const [region, setRegion] = useState("ALL");
  const [group, setGroup] = useState("ALL");
  const [sortBy, setSortBy] = useState<"name" | "cpu" | "ram" | "traffic">("name");
  const [viewMode, setViewMode] = useState<"cards" | "table">(() =>
    (localStorage.getItem("culse.view") as "cards" | "table") || "cards"
  );

  const groups = ["ALL", ...Array.from(new Set(hub.nodes.map((n) => n.group || "default")))];
  const q = search.trim().toLowerCase();

  const list = hub.nodes
    .filter((n) => {
      if (region !== "ALL" && n.region !== region) return false;
      if (group !== "ALL" && (n.group || "default") !== group) return false;
      if (q && !(n.name.toLowerCase().includes(q) || n.id.toLowerCase().includes(q) || n.region.toLowerCase().includes(q) || (n.region_name || "").toLowerCase().includes(q))) {
        return false;
      }
      return true;
    })
    .sort((a, b) => {
      if (sortBy === "cpu") return (b.cpu ?? 0) - (a.cpu ?? 0);
      if (sortBy === "ram") return (b.ram_pct ?? 0) - (a.ram_pct ?? 0);
      if (sortBy === "traffic") {
        return cyclePct(b.cycle_used_bytes, b.cycle_quota_gb) - cyclePct(a.cycle_used_bytes, a.cycle_quota_gb);
      }
      return a.name.localeCompare(b.name);
    });

  const pingSummary = (n: NodeState) => {
    if (!n.online || !n.pings || n.pings.length === 0) return "—";
    const ok = n.pings.find((p) => p.ok);
    return ok ? `${Math.round(ok.rtt_ms)} ms` : "LOSS";
  };

  return (
    <div>
      <Globe
        nodes={hub.nodes}
        open={globeOpen}
        selectedRegion={region}
        onToggleOpen={onToggleGlobe}
        onSelectRegion={setRegion}
        onOpenNode={onOpenNode}
        geoipMode={hub.site.geoip_mode}
      />

      <div class="sh">
        <span class="idx">01</span>
        <h2>NODES</h2>
        <div class="rule" />
        <span class="mono t3">{list.length} / {hub.nodes.length}</span>
      </div>

      <div class="tbar">
        <div class="bgp">
          {groups.map((g) => (
            <button key={g} class={`b${group === g ? " on" : ""}`} onClick={() => setGroup(g)}>
              {g === "ALL" ? "全部" : g}
            </button>
          ))}
        </div>

        <div class="r">
          <select
            class="sel"
            value={sortBy}
            onChange={(e) => setSortBy((e.target as HTMLSelectElement).value as typeof sortBy)}
          >
            <option value="name">排序: 名称</option>
            <option value="cpu">排序: CPU</option>
            <option value="ram">排序: 内存</option>
            <option value="traffic">排序: 周期流量</option>
          </select>
          <div class="bgp">
            <button
              class={`b${viewMode === "cards" ? " on" : ""}`}
              onClick={() => { setViewMode("cards"); localStorage.setItem("culse.view", "cards"); }}
            >
              GRID
            </button>
            <button
              class={`b${viewMode === "table" ? " on" : ""}`}
              onClick={() => { setViewMode("table"); localStorage.setItem("culse.view", "table"); }}
            >
              TABLE
            </button>
          </div>
        </div>
      </div>

      {list.length === 0 ? (
        <div class="pn" style={{ padding: "36px", textAlign: "center" }}>
          <span class="mono t3">NO MATCHING NODES</span>
        </div>
      ) : viewMode === "cards" ? (
        <div class="grid">
          {list.map((n) => {
            const cp = cyclePct(n.cycle_used_bytes, n.cycle_quota_gb);
            const cpu = n.cpu ?? 0;
            const ram = n.ram_pct ?? 0;
            const zram = n.zram_pct ?? 0;
            const disk = n.disk_pct ?? 0;
            return (
              <article key={n.id} class={`cd${n.online ? "" : " off"}`} onClick={() => onOpenNode(n.id)}>
                <div class="cd-h">
                  <span class={`led ${n.online ? "on" : "off"}`} />
                  {n.region ? <span class="rc">{n.region}</span> : null}
                  <h3 class="cd-n">{n.name}</h3>
                  {n.hidden ? <span class="tg tg-h">HIDDEN</span> : null}
                </div>

                <div class="cd-meta">
                  <span>{n.os_family || "Linux"}</span>
                  {n.arch ? <span>{n.arch}</span> : null}
                  {n.virt ? <span>{n.virt}</span> : null}
                  <span>UP {fmtUptime(n.uptime)}</span>
                </div>

                <div class="mx">
                  <div>
                    <div class="m-h"><span class="m-l">CPU</span><span class="m-v">{cpu}%</span></div>
                    <SegMeter pct={cpu} />
                    <div class="m-s"><span>{n.cores ? `${n.cores}C` : "—"}</span><span>L {(n.load1 ?? 0).toFixed(2)}</span></div>
                  </div>

                  <div>
                    <div class="m-h"><span class="m-l">RAM</span><span class="m-v">{ram}%</span></div>
                    <SegMeter pct={ram} />
                    <div class="m-s"><span>{fmtMiB(n.ram_used_mb)} / {fmtMiB(n.ram_total_mb)}</span></div>
                  </div>

                  <div>
                    <div class="m-h"><span class="m-l">ZRAM</span><span class="m-v">{zram}%</span></div>
                    <SegMeter pct={zram} variant="zram" />
                    <div class="m-s">
                      <span>{zramRatio(n.zram_orig_mb, n.zram_compr_mb)}</span>
                      <span>SWP {n.swap_pct ?? 0}%</span>
                    </div>
                  </div>

                  <div>
                    <div class="m-h"><span class="m-l">DISK</span><span class="m-v">{disk}%</span></div>
                    <SegMeter pct={disk} />
                    <div class="m-s"><span>{fmtGiB(n.disk_used_gb)} / {fmtGiB(n.disk_total_gb)}</span></div>
                  </div>
                </div>

                {n.cycle_quota_gb > 0 ? (
                  <div class="cyc">
                    <div class="m-h">
                      <span class="m-l">CYCLE [{billingLabel(n.cycle_mode)}]</span>
                      <span class={`m-v${cp >= 85 ? " wn" : ""}`}>{cp}%</span>
                    </div>
                    <SegMeter pct={cp} variant={cp >= 85 ? "default" : "secondary"} marker={hub.site.traffic_warn_pct} />
                    <div class="m-s">
                      <span>{fmtBytes(n.cycle_used_bytes)}</span>
                      <span>/ {fmtGiB(n.cycle_quota_gb)} · D{n.reset_day}</span>
                    </div>
                  </div>
                ) : null}

                <div class="cd-f">
                  <div>
                    <div class="k">RX ↓</div>
                    <div class="v s3">{fmtRate(n.rx_bps)}</div>
                  </div>
                  <div>
                    <div class="k">TX ↑</div>
                    <div class="v s2">{fmtRate(n.tx_bps)}</div>
                  </div>
                  <div>
                    <div class="k">TCPING</div>
                    <div class="v">{pingSummary(n)}</div>
                  </div>
                </div>

                {hub.is_admin && (n.price || n.expires_at || n.ip) ? (
                  <div class="cd-p">
                    {n.ip ? <span>IP {n.ip}</span> : null}
                    {n.price ? <span>{n.price}</span> : null}
                    {n.expires_at ? <span>EXP {n.expires_at}</span> : null}
                  </div>
                ) : null}
              </article>
            );
          })}
        </div>
      ) : (
        <div class="tbw">
          <table class="tb">
            <thead>
              <tr>
                <th>NODE</th>
                <th class="r">CPU</th>
                <th class="r">RAM</th>
                <th class="r">ZRAM / SWP</th>
                <th class="r">DISK</th>
                <th class="r">RX ↓ / TX ↑</th>
                <th class="r">CYCLE</th>
                <th class="r">TCPING</th>
                <th class="r">{hub.is_admin ? "BILLING" : "UPTIME"}</th>
              </tr>
            </thead>
            <tbody>
              {list.map((n) => {
                const cp = cyclePct(n.cycle_used_bytes, n.cycle_quota_gb);
                return (
                  <tr key={n.id} onClick={() => onOpenNode(n.id)}>
                    <td>
                      <span class={`led ${n.online ? "on" : "off"}`} style={{ marginRight: "8px" }} />
                      {n.region ? <span class="rc" style={{ marginRight: "7px" }}>{n.region}</span> : null}
                      <strong>{n.name}</strong>
                      {n.hidden ? <span class="tg tg-h" style={{ marginLeft: "6px" }}>HIDDEN</span> : null}
                    </td>
                    <td class="r">{n.cpu ?? 0}%</td>
                    <td class="r">{n.ram_pct ?? 0}%</td>
                    <td class="r"><span class="s3">{n.zram_pct ?? 0}%</span> <span class="t3">/ {n.swap_pct ?? 0}%</span></td>
                    <td class="r">{n.disk_pct ?? 0}%</td>
                    <td class="r"><span class="s3">↓{fmtRate(n.rx_bps)}</span> <span class="s2">↑{fmtRate(n.tx_bps)}</span></td>
                    <td class={`r${cp >= 85 ? " wn" : ""}`}>{n.cycle_quota_gb ? `${cp}% [${billingLabel(n.cycle_mode)}]` : "—"}</td>
                    <td class="r">{pingSummary(n)}</td>
                    <td class="r t2">{hub.is_admin ? (n.price || n.expires_at || "—") : fmtUptime(n.uptime)}</td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        </div>
      )}
    </div>
  );
}
