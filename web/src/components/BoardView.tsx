import { useEffect, useMemo, useState } from "preact/hooks";
import type { HubState, NodeState, ThemeId } from "../types";
import { EMPTY_RING, HERO_POINTS, NODE_POINTS, PING_POINTS, ringAt, type LiveTrail, type NodeTrail, type RingBuf } from "../live";
import {
  cyclePct, daysLeft, fmtBytes, fmtDaysLeft, fmtDiskPair, fmtGiB, fmtMemPair, fmtOffline, fmtPrice,
  fmtUptimeShort, pingGrade
} from "../format";
import { storageGet, storageSet } from "../theme";
import { Globe, summariseRegions, type RegionSummary } from "./Globe";
import { Icon } from "./Icon";
import { Meter } from "./Meter";
import { Bytes, Pct, Rate, RateNone, reducedMotion } from "./Num";
import { Spark } from "./Spark";
import { Seg, Select, memo } from "./ui";
import { follow, navigate } from "../router";
import { lang, regionName } from "../i18n";
import { board } from "../i18n/board";
import { common } from "../i18n/common";

interface BoardViewProps {
  hub: HubState;
  theme: ThemeId;
  trail: LiveTrail;
}

type SortKey = "rank" | "cpu" | "ram" | "traffic" | "uptime";
const SORT_KEYS: SortKey[] = ["rank", "cpu", "ram", "traffic", "uptime"];
type ViewKind = "cards" | "table";
type AtlasState = "closed" | "open" | "closing";

const ATLAS_MS = 260;
const ATLAS_KEY = "culse.atlas";
const VIEW_KEY = "culse.view";
export const EXPIRY_SOON_DAYS = 14;
const NOOP = () => {};
/** The phone layout's breakpoint, as in app.css. */
const narrowScreen = () => typeof matchMedia === "function" && matchMedia("(max-width: 760px)").matches;
const PING_SLOTS = Array.from({ length: PING_POINTS }, (_, i) => i);
const viewOpts = (): Array<{ value: ViewKind; icon: "grid" | "rows"; tip: string; tipAlign?: "end" }> => [
  { value: "cards", icon: "grid", tip: board().viewCards },
  { value: "table", icon: "rows", tip: board().viewTable, tipAlign: "end" }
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
  // Traffic counted so far: this cycle of every node (each on its own reset day), and all time
  let cycleRx = 0;
  let cycleTx = 0;
  let allRx = 0;
  let allTx = 0;
  for (const n of nodes) {
    cycleRx += n.cycle_rx_bytes || 0;
    cycleTx += n.cycle_tx_bytes || 0;
    allRx += n.total_rx_bytes || 0;
    allTx += n.total_tx_bytes || 0;
    if (!n.online) continue;
    onlineCount++;
    rx += n.rx_bps || 0;
    tx += n.tx_bps || 0;
  }

  const [atlas, setAtlas] = useState<AtlasState>(() => {
    // The visitor's own choice wins; until they make one a phone starts with the atlas folded
    // (it would push every node below the fold), and a wider screen follows the site setting
    const saved = storageGet(ATLAS_KEY);
    const initialOpen = saved !== null ? saved === "1" : hub.site.globe_open !== false && !narrowScreen();
    return initialOpen ? "open" : "closed";
  });

  useEffect(() => {
    if (atlas !== "closing") return;
    if (reducedMotion()) { setAtlas("closed"); return; }
    const t = window.setTimeout(() => setAtlas("closed"), ATLAS_MS);
    return () => clearTimeout(t);
  }, [atlas]);

  // The region pointed at on the globe or in the list beside it; each side lights it on the other
  const [hover, setHover] = useState<string | null>(null);

  const open = atlas === "open";
  const mounted = atlas !== "closed";

  const toggle = () => {
    const nextOpen = !open;
    setAtlas(nextOpen ? "open" : reducedMotion() ? "closed" : "closing");
    if (!nextOpen) setRegion(null);
    setHover(null);
    storageSet(ATLAS_KEY, nextOpen ? "1" : "0");
  };

  const health = onlineCount === nodes.length ? "" : onlineCount === 0 ? " off" : " part";
  const t = board();

  return (
    <>
      <section class="strip" aria-label={t.totals}>
        <span class={`pill lg${health}`}>
          <span class="d" />
          <span><b class="num">{onlineCount}</b> / {nodes.length} {t.onlineOf}</span>
        </span>
        <div class="strip-r">
          <span class="io up" aria-label={t.totalUp}><Icon name="up" size={14} /><Rate bps={tx} /></span>
          <span class="io dn" aria-label={t.totalDown}><Icon name="down" size={14} /><Rate bps={rx} /></span>
        </div>
        <div class="strip-tr"><Spark a={trail.rx} b={trail.tx} cap={HERO_POINTS} tick={trail.seq} hero /></div>
        {nodes.length > 0 ? (
          <dl class="ledger" aria-label={t.ledger}>
            <div>
              <dt>{t.thisCycle}</dt>
              <dd class="io up" aria-label={t.upload}><Icon name="up" size={11} /><Bytes bytes={cycleTx} /></dd>
              <dd class="io dn" aria-label={t.download}><Icon name="down" size={11} /><Bytes bytes={cycleRx} /></dd>
            </div>
            <div>
              <dt>{t.allTime}</dt>
              <dd class="io up" aria-label={t.upload}><Icon name="up" size={11} /><Bytes bytes={allTx} /></dd>
              <dd class="io dn" aria-label={t.download}><Icon name="down" size={11} /><Bytes bytes={allRx} /></dd>
            </div>
          </dl>
        ) : null}
        {regions.length > 0 ? (
          <button type="button" class="globe-btn" aria-expanded={open} onClick={toggle}>
            <Globe regions={regions} theme={theme} selected={null} onSelect={NOOP} tick={0} compact paused={open} />
            <span><span class="num">{regions.length}</span>{t.regions(regions.length)}</span>
            <Icon name="chevron" size={14} class={open ? "flip" : ""} />
          </button>
        ) : null}
      </section>

      {regions.length > 0 ? (
        <div class={`atlas-w${open ? " open" : ""}`}>
          <div class="atlas-i">
            {mounted ? (
              <section class="atlas">
                <Globe regions={regions} theme={theme} selected={region} onSelect={setRegion} hovered={hover} onHover={setHover} tick={trail.seq} />
                <div class="atlas-l" role="group" aria-label={t.regionFilter}>
                  {regions.map((r) => (
                    <button
                      key={r.code}
                      type="button"
                      class={`${region === r.code ? "on" : ""}${hover === r.code ? " hov" : ""}`.trim() || undefined}
                      aria-pressed={region === r.code}
                      tabIndex={open ? 0 : -1}
                      onClick={() => setRegion(region === r.code ? null : r.code)}
                      onPointerEnter={(e) => { if (e.pointerType !== "touch") setHover(r.code); }}
                      onPointerLeave={() => setHover((h) => (h === r.code ? null : h))}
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

const PingStrip = memo(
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
        !n.online
          ? <span key={`v${p.target_id}`} class="v i3">{NONE}</span>
          : <span key={`v${p.target_id}`} class={`v${p.ok ? "" : " err"}`}>{p.ok ? `${Math.round(p.rtt_ms)} ms` : common().timeout}</span>
      ])}
    </div>
  );
}

const Billing = memo(
  function Billing({ price, currency, cycle, expires }: { price?: number; currency?: NodeState["currency"]; cycle: NodeState["bill_cycle"]; expires: string }) {
    const p = fmtPrice(price, currency, cycle);
    const left = daysLeft(expires);
    if (!p && left === null) return null;
    const c = common();
    return (
      <div class="nc-bill">
        <span>{p || c.free}</span>
        {left === null
          ? <span>{c.noExpiry}</span>
          : <span class={left < 0 ? "err" : left <= EXPIRY_SOON_DAYS ? "warn" : ""}>{fmtDaysLeft(left)}</span>}
      </div>
    );
  }
);

/** A live figure of an offline node: the dash the list shows, in the figure's own box. */
const NONE = "—";

const NodeCard = memo(function NodeCard({ n, now, warnPct, targetMap, t }: { n: NodeState; now: number; warnPct: number; targetMap: Map<number, string>; t: NodeTrail | undefined; tick: number }) {
  const cp = cyclePct(n.cycle_used_bytes, n.cycle_quota_gb);
  const sys = [n.os_family || "Linux", n.arch, n.virt].filter(Boolean).join(" · ");
  const L = board();
  const c = common();
  // An offline node's last report is not its present: load, memory, rates and connections show a
  // dash. Disk and traffic stay; the hub keeps counting the one and the other does not go stale fast.
  const on = n.online;

  return (
    <a class={`nc${on ? "" : " off"}`} href={`/node/${encodeURIComponent(n.id)}`} aria-label={L.openNode(n.name)} onClick={follow}>
      <div class="nc-h">
        {n.region ? <span class="tag">{n.region}</span> : null}
        <h3 class="nc-n" title={n.name}>{n.name}</h3>
      </div>
      <div class="nc-sub">
        <span class="nc-sys" title={sys}>{sys}</span>
        {on
          ? <span class="pill"><span class="d" />{fmtUptimeShort(n.uptime)}</span>
          : <span class="pill off"><span class="d" />{fmtOffline(n.last_seen, now)}</span>}
      </div>

      <div class="mx">
        <div>
          <div class="m-t"><span class="k">CPU{n.cores ? <em>{c.cores(n.cores)}</em> : null}</span>{on ? <Pct value={n.cpu ?? 0} class="v" /> : <span class="v i3">{NONE}</span>}</div>
          <Meter pct={on ? n.cpu ?? 0 : 0} label="CPU" />
          <div class="m-s"><span>{c.load} {on ? `${fmtLoad(n.load1)} ${fmtLoad(n.load5)} ${fmtLoad(n.load15)}` : NONE}</span></div>
        </div>
        <div>
          <div class="m-t"><span class="k">RAM</span>{on ? <Pct value={n.ram_pct ?? 0} class="v" /> : <span class="v i3">{NONE}</span>}</div>
          <Meter pct={on ? n.ram_pct ?? 0 : 0} label="RAM" />
          <div class="m-s"><span>{fmtMemPair(on ? n.ram_used_mb : null, n.ram_total_mb)}</span></div>
        </div>
        <div>
          <div class="m-t"><span class="k">{c.disk}</span><Pct value={n.disk_pct ?? 0} class="v" /></div>
          <Meter pct={n.disk_pct ?? 0} label={c.disk} />
          <div class="m-s"><span>{fmtDiskPair(n.disk_used_gb, n.disk_total_gb)}</span></div>
        </div>
        <div>
          <div class="m-t">
            <span class="k">{L.traffic}</span>
            {n.cycle_quota_gb
              ? <Pct value={cp} class={`v${cp >= warnPct ? " warn" : ""}`} />
              : <span class="v">{L.unlimited}</span>}
          </div>
          <Meter pct={n.cycle_quota_gb ? cp : 0} warnAt={warnPct} errAt={Math.max(warnPct, 97)} marker={n.cycle_quota_gb ? warnPct : undefined} label={L.traffic} />
          <div class="m-s">
            <span>{n.cycle_quota_gb ? `${fmtBytes(n.cycle_used_bytes)} / ${fmtGiB(n.cycle_quota_gb)}` : fmtBytes(n.cycle_used_bytes)}</span>
          </div>
        </div>
      </div>

      <div class="net">
        <div class="rs">
          <span class="io up"><Icon name="up" size={12} />{on ? <Rate bps={n.tx_bps} /> : <RateNone />}</span>
          <span class="io dn"><Icon name="down" size={12} />{on ? <Rate bps={n.rx_bps} /> : <RateNone />}</span>
        </div>
        <div class="tr"><Spark a={(on && t?.rx) || EMPTY_RING} b={(on && t?.tx) || EMPTY_RING} cap={NODE_POINTS} tick={t?.n ?? 0} /></div>
      </div>

      <PingRows n={n} t={t} targetMap={targetMap} />
      <Billing price={n.price} currency={n.currency} cycle={n.bill_cycle} expires={n.expires_at} />
    </a>
  );
});

/* --------------------------------------------------------------------- list */

function NodeTable({ list, hub }: { list: NodeState[]; hub: HubState }) {
  const warnPct = hub.site.traffic_warn_pct ?? 85;
  const t = board();
  const c = common();
  return (
    <div class="tbl nodes">
      <table>
        <thead>
          <tr>
            <th>{t.colNode}</th>
            <th class="r c-m">CPU</th>
            <th class="r c-m">RAM</th>
            <th class="r c-m c-d">{c.disk}</th>
            <th class="r c-m c-x">{t.traffic}</th>
            <th class="r c-r c-x">{t.colUp}</th>
            <th class="r c-r c-x">{t.colDown}</th>
            <th class="r c-u c-x">{t.colUptime}</th>
          </tr>
        </thead>
        <tbody>
          {list.map((n) => {
            const cp = cyclePct(n.cycle_used_bytes, n.cycle_quota_gb);
            // Bar first, figure last: the figure shares its right edge with the column head.
            // An offline node has no load to show, only its disk and the traffic the hub already counted.
            const none = <span class="i3">{NONE}</span>;
            const bar = (v: number, lbl: string) => <span class="mb"><Meter pct={v} label={lbl} /><Pct value={v} class="num" /></span>;
            const mb = (v: number, lbl: string) => (n.online ? bar(v, lbl) : none);
            return (
              <tr key={n.id} class="click" onClick={() => navigate({ kind: "detail", nodeId: n.id })}>
                <td>
                  <div class="nm">
                    <span class={`sd${n.online ? "" : " off"}`} role="img" aria-label={n.online ? c.online : c.offline} />
                    {n.region ? <span class="tag">{n.region}</span> : null}
                    <a class="nm-n" href={`/node/${encodeURIComponent(n.id)}`} onClick={(e) => { e.stopPropagation(); follow(e); }}>{n.name}</a>
                  </div>
                </td>
                <td class="r">{mb(n.cpu ?? 0, "CPU")}</td>
                <td class="r">{mb(n.ram_pct ?? 0, "RAM")}</td>
                <td class="r c-d">{bar(n.disk_pct ?? 0, c.disk)}</td>
                <td class="r c-x">
                  {n.cycle_quota_gb ? (
                    <span class="mb">
                      <Meter pct={cp} warnAt={warnPct} errAt={Math.max(warnPct, 97)} label={t.traffic} />
                      <Pct value={cp} class={`num${cp >= warnPct ? " warn" : ""}`} />
                    </span>
                  ) : <span class="i3">{t.unlimited}</span>}
                </td>
                <td class="r c-x">{n.online ? <Rate bps={n.tx_bps} /> : none}</td>
                <td class="r c-x">{n.online ? <Rate bps={n.rx_bps} /> : none}</td>
                <td class="r c-x num i2">{n.online ? fmtUptimeShort(n.uptime) : <span class="err off-t">{fmtOffline(n.last_seen, hub.server_ts)}</span>}</td>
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

  const curLang = lang();
  const regions = useMemo(() => summariseRegions(hub.nodes), [hub.nodes, curLang]);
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
        if (q && ![n.name, n.id, n.region, n.region_name || "", regionName(n.region, n.region_name)].some((s) => s.toLowerCase().includes(q))) return false;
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
  }, [hub.nodes, region, search, sortBy, curLang]);

  const pickView = (v: ViewKind) => { setView(v); storageSet(VIEW_KEY, v); };
  const t = board();
  const sorts = SORT_KEYS.map((k) => ({ value: k, label: t.sort[k] }));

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
            placeholder={t.search}
            aria-label={t.searchLabel}
            value={search}
            onInput={(e) => setSearch((e.target as HTMLInputElement).value)}
            onKeyDown={(e) => { if (e.key === "Escape") { setSearch(""); (e.target as HTMLInputElement).blur(); } }}
          />
          {search ? null : <kbd>/</kbd>}
        </label>
        <div class="r">
          <Select label={t.sortLabel} value={sortBy} options={sorts} onChange={setSortBy} />
          <Seg label={t.viewLabel} value={view} onChange={pickView} options={viewOpts()} />
        </div>
      </div>

      {list.length === 0 ? (
        <div class="empty">{t.none}</div>
      ) : view === "cards" ? (
        <div class="grid">
          {list.map((n) => {
            const nt = trail.nodes.get(n.id);
            return <NodeCard key={n.id} n={n} now={hub.server_ts} warnPct={warnPct} targetMap={targetMap} t={nt} tick={(nt?.n ?? 0) + (nt?.pingSeq ?? 0) * 0.0001} />;
          })}
        </div>
      ) : (
        <NodeTable list={list} hub={hub} />
      )}
    </>
  );
}
