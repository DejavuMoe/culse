import { useEffect, useMemo, useState } from "preact/hooks";
import type { HubState, NodeState, ThemeId } from "../types";
import { EMPTY_RING, HERO_POINTS, NODE_POINTS, PING_POINTS, ringAt, type LiveTrail, type NodeTrail, type RingBuf } from "../live";
import {
  cyclePct, daysLeft, fmtBytes, fmtDaysLeft, fmtDiskPair, fmtGiB, fmtMemPair, fmtPrice,
  fmtUptimeShort, pingGrade
} from "../format";
import { storageGet, storageSet } from "../theme";
import { Globe, summariseRegions, type RegionSummary } from "./Globe";
import { Icon } from "./Icon";
import { Meter } from "./Meter";
import { Pct, Rate, reducedMotion } from "./Num";
import { Spark } from "./Spark";
import { Seg, Select, memo } from "./ui";
import { follow, navigate } from "../router";

interface BoardViewProps {
  hub: HubState;
  theme: ThemeId;
  trail: LiveTrail;
}

type SortKey = "rank" | "cpu" | "ram" | "traffic" | "uptime";
const SORTS: Array<{ value: SortKey; label: string }> = [
  { value: "rank", label: "默认排序" },
  { value: "cpu", label: "按 CPU" },
  { value: "ram", label: "按 RAM" },
  { value: "traffic", label: "按流量" },
  { value: "uptime", label: "按运行时间" }
];
type ViewKind = "cards" | "table";
type AtlasState = "closed" | "open" | "closing";

const ATLAS_MS = 260;
const ATLAS_KEY = "culse.atlas";
const VIEW_KEY = "culse.view";
export const EXPIRY_SOON_DAYS = 14;
const NOOP = () => {};
const PING_SLOTS = Array.from({ length: PING_POINTS }, (_, i) => i);
const VIEW_OPTS: Array<{ value: ViewKind; icon: "grid" | "rows"; tip: string; tipAlign?: "end" }> = [
  { value: "cards", icon: "grid", tip: "卡片" },
  { value: "table", icon: "rows", tip: "列表", tipAlign: "end" }
];

export const fmtLoad = (v = 0) => (v >= 10 ? v.toFixed(1) : v.toFixed(2));

/** The order the admin set: higher priority first, names break ties. */
export const byRank = (a: NodeState, b: NodeState) =>
  (b.priority ?? 0) - (a.priority ?? 0) || a.name.localeCompare(b.name);

/* ------------------------------------------------------------------ summary */

function Summary({ hub, theme, trail, regions, region, setRegion }: {
  hub: HubState;
  theme: ThemeId;
  trail: LiveTrail;
  regions: RegionSummary[];
  region: string | null;
  setRegion: (r: string | null) => void;
}) {
  const nodes = hub.nodes;
  let onlineCount = 0;
  let rx = 0;
  let tx = 0;
  for (const n of nodes) {
    if (!n.online) continue;
    onlineCount++;
    rx += n.rx_bps || 0;
    tx += n.tx_bps || 0;
  }

  const [atlas, setAtlas] = useState<AtlasState>(() => {
    const saved = storageGet(ATLAS_KEY);
    const initialOpen = saved === null ? hub.site.globe_open !== false : saved === "1";
    return initialOpen ? "open" : "closed";
  });

  useEffect(() => {
    if (atlas !== "closing") return;
    if (reducedMotion()) { setAtlas("closed"); return; }
    const t = window.setTimeout(() => setAtlas("closed"), ATLAS_MS);
    return () => clearTimeout(t);
  }, [atlas]);

  const open = atlas === "open";
  const mounted = atlas !== "closed";

  const toggle = () => {
    const nextOpen = !open;
    setAtlas(nextOpen ? "open" : reducedMotion() ? "closed" : "closing");
    if (!nextOpen) setRegion(null);
    storageSet(ATLAS_KEY, nextOpen ? "1" : "0");
  };

  const health = onlineCount === nodes.length ? "" : onlineCount === 0 ? " off" : " part";

  return (
    <>
      <section class="strip" aria-label="全部节点合计">
        <span class={`pill lg${health}`}>
          <span class="d" />
          <span><b class="num">{onlineCount}</b> / {nodes.length} 在线</span>
        </span>
        <div class="strip-r">
          <span class="io up" aria-label="上行合计"><Icon name="up" size={14} /><Rate bps={tx} /></span>
          <span class="io dn" aria-label="下行合计"><Icon name="down" size={14} /><Rate bps={rx} /></span>
        </div>
        <div class="strip-tr"><Spark a={trail.rx} b={trail.tx} cap={HERO_POINTS} tick={trail.seq} hero /></div>
        {regions.length > 0 ? (
          <button type="button" class="globe-btn" aria-expanded={open} onClick={toggle}>
            <Globe regions={regions} theme={theme} selected={null} onSelect={NOOP} tick={0} compact paused={open} />
            <span><span class="num">{regions.length}</span> 个地区</span>
            <Icon name="chevron" size={14} class={open ? "flip" : ""} />
          </button>
        ) : null}
      </section>

      {regions.length > 0 ? (
        <div class={`atlas-w${open ? " open" : ""}`}>
          <div class="atlas-i">
            {mounted ? (
              <section class="atlas">
                <Globe regions={regions} theme={theme} selected={region} onSelect={setRegion} tick={trail.seq} />
                <div class="atlas-l" role="group" aria-label="地区筛选">
                  {regions.map((r) => (
                    <button
                      key={r.code}
                      type="button"
                      class={region === r.code ? "on" : ""}
                      aria-pressed={region === r.code}
                      tabIndex={open ? 0 : -1}
                      onClick={() => setRegion(region === r.code ? null : r.code)}
                    >
                      <span class="reg-h">
                        <span class="tag">{r.code}</span>
                        <span class="nm" title={r.name}>{r.name}</span>
                        <span class={`cnt num${r.online < r.nodes.length ? " err" : ""}`}>{r.online}/{r.nodes.length}</span>
                      </span>
                      <span class="reg-io">
                        <span class="io up"><Icon name="up" size={12} /><Rate bps={r.tx} /></span>
                        <span class="io dn"><Icon name="down" size={12} /><Rate bps={r.rx} /></span>
                      </span>
                    </button>
                  ))}
                </div>
              </section>
            ) : null}
          </div>
        </div>
      ) : null}
    </>
  );
}

/* --------------------------------------------------------------------- card */

export const PingStrip = memo(
  function PingStrip({ hist }: { hist: RingBuf | undefined; seq: number }) {
    const len = hist?.len ?? 0;
    const pad = PING_POINTS - len;
    return (
      <span class="strip-p" aria-hidden="true">
        {PING_SLOTS.map((i) => {
          const v = !hist || i < pad ? null : ringAt(hist, i - pad);
          return <i key={i} class={v === null ? undefined : `p-${pingGrade(v)}`} />;
        })}
      </span>
    );
  },
  (a, b) => a.seq === b.seq && a.hist === b.hist
);

function PingRows({ n, t, targetMap }: { n: NodeState; t: NodeTrail | undefined; targetMap: Map<number, string> }) {
  if (!n.pings || n.pings.length === 0) return null;
  const pingSeq = t?.pingSeq ?? 0;
  return (
    <div class="pings">
      {n.pings.map((p) => [
        <span key={`k${p.target_id}`} class="k">{targetMap.get(p.target_id) || `#${p.target_id}`}</span>,
        <PingStrip key={`s${p.target_id}`} hist={t?.ping.get(p.target_id)?.buf} seq={pingSeq} />,
        <span key={`v${p.target_id}`} class={`v${p.ok ? "" : " err"}`}>{p.ok ? `${Math.round(p.rtt_ms)} ms` : "超时"}</span>
      ])}
    </div>
  );
}

const Billing = memo(
  function Billing({ price, currency, cycle, expires }: { price?: number; currency?: NodeState["currency"]; cycle: NodeState["bill_cycle"]; expires: string }) {
    const p = fmtPrice(price, currency, cycle);
    const left = daysLeft(expires);
    if (!p && left === null) return null;
    return (
      <div class="nc-bill">
        <span>{p || "免费"}</span>
        {left === null
          ? <span>长期</span>
          : <span class={left < 0 ? "err" : left <= EXPIRY_SOON_DAYS ? "warn" : ""}>{fmtDaysLeft(left)}</span>}
      </div>
    );
  }
);

const NodeCard = memo(function NodeCard({ n, warnPct, targetMap, t }: { n: NodeState; warnPct: number; targetMap: Map<number, string>; t: NodeTrail | undefined; tick: number }) {
  const cp = cyclePct(n.cycle_used_bytes, n.cycle_quota_gb);
  const sys = [n.os_family || "Linux", n.arch, n.virt].filter(Boolean).join(" · ");

  return (
    <a class={`nc${n.online ? "" : " off"}`} href={`/node/${encodeURIComponent(n.id)}`} aria-label={`${n.name}，查看详情`} onClick={follow}>
      <div class="nc-h">
        {n.region ? <span class="tag">{n.region}</span> : null}
        <h3 class="nc-n" title={n.name}>{n.name}</h3>
      </div>
      <div class="nc-sub">
        <span class="nc-sys" title={sys}>{sys}</span>
        {n.online
          ? <span class="pill"><span class="d" />{fmtUptimeShort(n.uptime)}</span>
          : <span class="pill off"><span class="d" />离线</span>}
      </div>

      <div class="mx">
        <div>
          <div class="m-t"><span class="k">CPU{n.cores ? <em>{n.cores} 核</em> : null}</span><Pct value={n.cpu ?? 0} class="v" /></div>
          <Meter pct={n.cpu ?? 0} label="CPU" />
          <div class="m-s"><span>负载 {fmtLoad(n.load1)} {fmtLoad(n.load5)} {fmtLoad(n.load15)}</span></div>
        </div>
        <div>
          <div class="m-t"><span class="k">RAM</span><Pct value={n.ram_pct ?? 0} class="v" /></div>
          <Meter pct={n.ram_pct ?? 0} label="RAM" />
          <div class="m-s"><span>{fmtMemPair(n.ram_used_mb, n.ram_total_mb)}</span></div>
        </div>
        <div>
          <div class="m-t"><span class="k">硬盘</span><Pct value={n.disk_pct ?? 0} class="v" /></div>
          <Meter pct={n.disk_pct ?? 0} label="硬盘" />
          <div class="m-s"><span>{fmtDiskPair(n.disk_used_gb, n.disk_total_gb)}</span></div>
        </div>
        <div>
          <div class="m-t">
            <span class="k">流量</span>
            {n.cycle_quota_gb
              ? <Pct value={cp} class={`v${cp >= warnPct ? " warn" : ""}`} />
              : <span class="v">不限</span>}
          </div>
          <Meter pct={n.cycle_quota_gb ? cp : 0} warnAt={warnPct} errAt={Math.max(warnPct, 97)} marker={n.cycle_quota_gb ? warnPct : undefined} label="流量" />
          <div class="m-s">
            <span>{n.cycle_quota_gb ? `${fmtBytes(n.cycle_used_bytes)} / ${fmtGiB(n.cycle_quota_gb)}` : fmtBytes(n.cycle_used_bytes)}</span>
          </div>
        </div>
      </div>

      <div class="net">
        <div class="rs">
          <span class="io up"><Icon name="up" size={12} /><Rate bps={n.tx_bps} /></span>
          <span class="io dn"><Icon name="down" size={12} /><Rate bps={n.rx_bps} /></span>
        </div>
        <div class="tr"><Spark a={t?.rx ?? EMPTY_RING} b={t?.tx ?? EMPTY_RING} cap={NODE_POINTS} tick={t?.n ?? 0} /></div>
      </div>

      <PingRows n={n} t={t} targetMap={targetMap} />
      <Billing price={n.price} currency={n.currency} cycle={n.bill_cycle} expires={n.expires_at} />
    </a>
  );
});

/* --------------------------------------------------------------------- list */

function NodeTable({ list, hub }: { list: NodeState[]; hub: HubState }) {
  const warnPct = hub.site.traffic_warn_pct ?? 85;
  return (
    <div class="tbl nodes">
      <table>
        <thead>
          <tr>
            <th>节点</th>
            <th class="r c-m">CPU</th>
            <th class="r c-m">RAM</th>
            <th class="r c-m">硬盘</th>
            <th class="r c-m">流量</th>
            <th class="r c-r">上行</th>
            <th class="r c-r">下行</th>
            <th class="r c-u">运行</th>
          </tr>
        </thead>
        <tbody>
          {list.map((n) => {
            const cp = cyclePct(n.cycle_used_bytes, n.cycle_quota_gb);
            // Bar first, figure last: the figure shares its right edge with the column head.
            // An offline node has no load to show, only the traffic the hub already counted.
            const none = <span class="i3">—</span>;
            const mb = (v: number, lbl: string) => (n.online ? <span class="mb"><Meter pct={v} label={lbl} /><Pct value={v} class="num" /></span> : none);
            return (
              <tr key={n.id} class="click" onClick={() => navigate({ kind: "detail", nodeId: n.id })}>
                <td>
                  <div class="nm">
                    <span class={`sd${n.online ? "" : " off"}`} role="img" aria-label={n.online ? "在线" : "离线"} />
                    {n.region ? <span class="tag">{n.region}</span> : null}
                    <a class="nm-n" href={`/node/${encodeURIComponent(n.id)}`} onClick={(e) => { e.stopPropagation(); follow(e); }}>{n.name}</a>
                  </div>
                </td>
                <td class="r">{mb(n.cpu ?? 0, "CPU")}</td>
                <td class="r">{mb(n.ram_pct ?? 0, "RAM")}</td>
                <td class="r">{mb(n.disk_pct ?? 0, "硬盘")}</td>
                <td class="r">
                  {n.cycle_quota_gb ? (
                    <span class="mb">
                      <Meter pct={cp} warnAt={warnPct} errAt={Math.max(warnPct, 97)} label="流量" />
                      <Pct value={cp} class={`num${cp >= warnPct ? " warn" : ""}`} />
                    </span>
                  ) : <span class="i3">不限</span>}
                </td>
                <td class="r">{n.online ? <Rate bps={n.tx_bps} /> : none}</td>
                <td class="r">{n.online ? <Rate bps={n.rx_bps} /> : none}</td>
                <td class="r num i2">{n.online ? fmtUptimeShort(n.uptime) : <span class="err">离线</span>}</td>
              </tr>
            );
          })}
        </tbody>
      </table>
    </div>
  );
}

/* -------------------------------------------------------------------- board */

export function BoardView({ hub, theme, trail }: BoardViewProps) {
  const [region, setRegion] = useState<string | null>(null);
  const [search, setSearch] = useState("");
  const [sortBy, setSortBy] = useState<SortKey>("rank");
  const [view, setView] = useState<ViewKind>(() =>
    storageGet(VIEW_KEY) === "table" ? "table" : "cards"
  );

  const regions = useMemo(() => summariseRegions(hub.nodes), [hub.nodes]);
  const targetKey = hub.ping_targets.map((x) => `${x.id}:${x.name}`).join("|");
  const targetMap = useMemo(() => {
    const m = new Map<number, string>();
    for (const p of hub.ping_targets) m.set(p.id, p.name);
    return m;
  }, [targetKey]);
  const warnPct = hub.site.traffic_warn_pct ?? 85;

  // Clear stale region filter if that region disappears from the board.
  useEffect(() => {
    if (region !== null && !regions.some((r) => r.code === region)) {
      setRegion(null);
    }
  }, [region, regions]);

  const list = useMemo(() => {
    const q = search.trim().toLowerCase();
    return hub.nodes
      .filter((n) => {
        if (region !== null && n.region !== region) return false;
        if (q && ![n.name, n.id, n.region, n.region_name || ""].some((s) => s.toLowerCase().includes(q))) return false;
        return true;
      })
      .sort((a, b) => {
        if (sortBy === "rank") return byRank(a, b);
        if (a.online !== b.online) return a.online ? -1 : 1;
        if (sortBy === "cpu") return (b.cpu ?? 0) - (a.cpu ?? 0) || byRank(a, b);
        if (sortBy === "ram") return (b.ram_pct ?? 0) - (a.ram_pct ?? 0) || byRank(a, b);
        if (sortBy === "traffic") return b.cycle_used_bytes - a.cycle_used_bytes || byRank(a, b);
        return (b.uptime ?? 0) - (a.uptime ?? 0) || byRank(a, b);
      });
  }, [hub.nodes, region, search, sortBy]);

  const pickView = (v: ViewKind) => { setView(v); storageSet(VIEW_KEY, v); };

  return (
    <>
      <Summary hub={hub} theme={theme} trail={trail} regions={regions} region={region} setRegion={setRegion} />

      <div class="bar-h">
        <label class="search">
          <Icon name="search" size={14} />
          <input
            id="culse-search"
            class="input"
            type="text"
            placeholder="搜索"
            aria-label="搜索节点"
            value={search}
            onInput={(e) => setSearch((e.target as HTMLInputElement).value)}
            onKeyDown={(e) => { if (e.key === "Escape") { setSearch(""); (e.target as HTMLInputElement).blur(); } }}
          />
          {search ? null : <kbd>/</kbd>}
        </label>
        <div class="r">
          <Select label="排序" value={sortBy} options={SORTS} onChange={setSortBy} />
          <Seg label="视图" value={view} onChange={pickView} options={VIEW_OPTS} />
        </div>
      </div>

      {list.length === 0 ? (
        <div class="empty">没有符合条件的节点</div>
      ) : view === "cards" ? (
        <div class="grid">
          {list.map((n) => {
            const nt = trail.nodes.get(n.id);
            return <NodeCard key={n.id} n={n} warnPct={warnPct} targetMap={targetMap} t={nt} tick={(nt?.n ?? 0) + (nt?.pingSeq ?? 0) * 0.0001} />;
          })}
        </div>
      ) : (
        <NodeTable list={list} hub={hub} />
      )}
    </>
  );
}
