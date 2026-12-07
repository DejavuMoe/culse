import { useEffect, useRef, useState } from "preact/hooks";
import type { BillCycle, BillingMode, Currency, HubState, NodeState, PingTarget, SiteTheme } from "../types";
import type { Route } from "../router";
import { follow, navigate } from "../router";
import { api } from "../api";
import { fmtBytes } from "../format";
import { byRank } from "./BoardView";
import { Icon } from "./Icon";
import { ActionButton, Seg, Select, useAction, type Action } from "./ui";
import { ActionNote, ArmedButton, Cell, CopyButton, CopyIcon, DateField, Field, Fold, Sec, Switch } from "./admin-ui";

interface AdminViewProps {
  hub: HubState;
  route: Route;
  wsLive: boolean;
  onRefresh: () => Promise<unknown>;
}

type InputEv = Event & { currentTarget: HTMLInputElement };
const val = (set: (v: string) => void) => (e: InputEv) => set(e.currentTarget.value);

const GIB = 1024 ** 3;
const gib = (bytes = 0) => (bytes / GIB).toFixed(3);
const CURRENCIES: Array<{ value: Currency; label: string }> = (["USD", "CNY", "EUR", "GBP", "JPY"] as Currency[]).map((c) => ({ value: c, label: c }));
const CYCLES: Array<{ value: BillCycle; label: string }> = [
  { value: "month", label: "月付" },
  { value: "quarter", label: "季付" },
  { value: "halfyear", label: "半年付" },
  { value: "year", label: "年付" },
  { value: "2year", label: "两年付" },
  { value: "3year", label: "三年付" },
  { value: "once", label: "一次性" }
];
const UNITS: Array<{ value: "GiB" | "TiB"; label: string }> = [{ value: "GiB", label: "GiB" }, { value: "TiB", label: "TiB" }];
const MODES: Array<{ value: BillingMode; label: string }> = [
  { value: "both", label: "上传 + 下载" },
  { value: "max", label: "取较大值" },
  { value: "outbound", label: "仅上传" }
];
const VISIBILITY: Array<{ value: "public" | "hidden"; label: string }> = [{ value: "public", label: "公开" }, { value: "hidden", label: "隐藏" }];

/** The first failure among several actions that share one note. */
const firstFailure = (...actions: Action[]): string => actions.find((a) => a.phase === "failed")?.message ?? "";
const Failure = ({ text }: { text: string }) => (text ? <span class="note err" role="alert">{text}</span> : <span class="note" aria-hidden="true" />);

const BackToNodes = () => (
  <a class="bk" href="/admin/nodes" aria-label="返回节点列表" data-tip="节点" onClick={follow}><Icon name="back" size={16} /></a>
);

/** Parses an optional non-negative decimal string; empty string yields 0, invalid yields null. */
function parseOptNonNeg(raw: string): number | null {
  const s = raw.trim();
  if (s === "") return 0;
  const n = Number(s);
  return Number.isFinite(n) && n >= 0 ? n : null;
}

/** Parses an integer inside [min, max]; returns null when invalid. */
function parseIntRange(raw: string, min: number, max: number): number | null {
  const s = raw.trim();
  if (s === "") return null;
  const n = Number(s);
  return Number.isInteger(n) && n >= min && n <= max ? n : null;
}

/* -------------------------------------------------------------- node editor */

function NodeEditor({ node, onRefresh, onCreated }: {
  node: NodeState | null;
  onRefresh: () => Promise<unknown>;
  onCreated: (id: string, token: string) => void;
}) {
  const isNew = node === null;
  const q = node?.cycle_quota_gb ?? 0;
  const inTiB = q >= 1024 && q % 1024 === 0;

  const [id, setId] = useState(node?.id ?? "");
  const [name, setName] = useState(node?.name ?? "");
  const [priority, setPriority] = useState(node?.priority ? String(node.priority) : "");
  const [hidden, setHidden] = useState(node?.hidden ?? false);
  const [pubRemark, setPubRemark] = useState(node?.public_remark ?? "");
  const [privRemark, setPrivRemark] = useState(node?.private_remark ?? "");

  const [price, setPrice] = useState(node?.price ? String(node.price) : "");
  const [currency, setCurrency] = useState<Currency>(node?.currency ?? "USD");
  const [cycle, setCycle] = useState<BillCycle>(node?.bill_cycle ?? "month");
  const [expires, setExpires] = useState(node?.expires_at ?? "");
  const [dateValid, setDateValid] = useState(true);
  const [autoRenew, setAutoRenew] = useState(node?.auto_renew ?? true);

  const [quota, setQuota] = useState(q ? String(inTiB ? q / 1024 : q) : "");
  const [quotaUnit, setQuotaUnit] = useState<"GiB" | "TiB">(inTiB ? "TiB" : "GiB");
  const [resetDay, setResetDay] = useState(String(node?.reset_day ?? 1));
  const [mode, setMode] = useState<BillingMode>(node?.cycle_mode ?? "both");

  const [fixTx, setFixTx] = useState(gib(node?.cycle_tx_bytes));
  const [fixRx, setFixRx] = useState(gib(node?.cycle_rx_bytes));
  const [fixTotalTx, setFixTotalTx] = useState(gib(node?.total_tx_bytes));
  const [fixTotalRx, setFixTotalRx] = useState(gib(node?.total_rx_bytes));
  const [fixDirty, setFixDirty] = useState(false);

  const save = useAction();
  const fix = useAction();
  const del = useAction();

  const nid = id.trim();
  const idOk = /^[A-Za-z0-9-]{1,31}$/.test(nid);
  const dayNum = parseIntRange(resetDay, 1, 28);
  const priceNum = parseOptNonNeg(price);
  const quotaNum = parseOptNonNeg(quota);
  const rankNum = priority.trim() === "" ? 0 : parseIntRange(priority, -9999, 9999);
  const rankTypingSign = priority.trim() === "-";
  const failed = save.phase === "failed";

  const submit = (e: Event) => {
    e.preventDefault();
    if (save.phase === "busy" || del.phase === "busy") return;
    del.reset();
    if (!idOk) { save.fail("节点 ID 只能用字母、数字和 -"); return; }
    if (rankNum === null) { save.fail("优先级填 -9999 到 9999 的整数"); return; }
    if (priceNum === null) { save.fail("价格填不小于 0 的数字"); return; }
    if (!dateValid) { save.fail("到期日格式不正确（YYYY-MM-DD）"); return; }
    if (quotaNum === null) { save.fail("每期额度填不小于 0 的数字"); return; }
    if (dayNum === null) { save.fail("重置日填 1 到 28"); return; }
    void save.run(async () => {
      const res = await api.upsertNode({
        id: nid,
        name: name.trim() || nid,
        priority: rankNum,
        hidden,
        public_remark: pubRemark.trim(),
        private_remark: privRemark.trim(),
        price: priceNum,
        currency,
        bill_cycle: cycle,
        expires_at: expires,
        auto_renew: autoRenew,
        traffic_quota_gb: Math.round(quotaNum * (quotaUnit === "TiB" ? 1024 : 1)),
        reset_day: dayNum,
        billing_mode: mode
      });
      await onRefresh();
      if (isNew && res.token) onCreated(res.id, res.token);
    });
  };

  const writeTraffic = () => {
    const tx = parseOptNonNeg(fixTx);
    const rx = parseOptNonNeg(fixRx);
    const totalTx = parseOptNonNeg(fixTotalTx);
    const totalRx = parseOptNonNeg(fixTotalRx);
    if (tx === null || rx === null || totalTx === null || totalRx === null) {
      fix.fail("四项都填不小于 0 的数字");
      return;
    }
    if (totalTx < tx || totalRx < rx) { fix.fail("累计不能小于本期"); return; }
    void fix.run(async () => {
      await api.correctTraffic(node!.id, { tx: tx * GIB, rx: rx * GIB, totalTx: totalTx * GIB, totalRx: totalRx * GIB });
      setFixDirty(false);
      await onRefresh();
    });
  };

  const syncTrafficOnOpen = (open: boolean) => {
    if (!open || fixDirty || !node) return;
    setFixTx(gib(node.cycle_tx_bytes));
    setFixRx(gib(node.cycle_rx_bytes));
    setFixTotalTx(gib(node.total_tx_bytes));
    setFixTotalRx(gib(node.total_rx_bytes));
  };

  const gibInput = (label: string, v: string, set: (s: string) => void) => (
    <Cell label={label}>
      <div class="combo">
        <input
          class="input mono"
          aria-label={label}
          inputMode="decimal"
          value={v}
          onInput={(e) => { set(e.currentTarget.value); setFixDirty(true); }}
        />
        <span class="unit">GiB</span>
      </div>
    </Cell>
  );

  return (
    <>
      <div class="ph">
        <BackToNodes />
        <h1>{isNew ? "添加节点" : node.name}</h1>
      </div>

      <form class="pane sheet" noValidate onSubmit={submit}>
        <Sec title="基本">
          <div class="fg">
            <Field label="节点 ID">
              <input class="input mono" disabled={!isNew} autoFocus={isNew} aria-invalid={failed && !idOk} maxLength={31} spellcheck={false} value={id} onInput={val(setId)} placeholder="hk-01" />
            </Field>
            <Field label="名称">
              <input class="input" maxLength={63} value={name} onInput={val(setName)} placeholder="Hong Kong · HKT" />
            </Field>
            <Field label="优先级" hint="越大越靠前">
              <input class="input mono" inputMode="numeric" maxLength={5} aria-invalid={rankNum === null && (!rankTypingSign || failed)} value={priority} onInput={val(setPriority)} placeholder="0" />
            </Field>
            <Cell label="可见性">
              <Seg label="可见性" value={hidden ? "hidden" : "public"} options={VISIBILITY} onChange={(v) => setHidden(v === "hidden")} />
            </Cell>
            <Field label="公开备注" w={2}>
              <input class="input" maxLength={127} value={pubRemark} onInput={val(setPubRemark)} />
            </Field>
            <Field label="私有备注" w={2}>
              <input class="input" maxLength={127} value={privRemark} onInput={val(setPrivRemark)} />
            </Field>
          </div>
        </Sec>

        <Sec title="账单">
          <div class="fg">
            <Cell label="价格">
              <div class="combo">
                <input class="input mono" aria-label="价格" inputMode="decimal" aria-invalid={priceNum === null} value={price} onInput={val(setPrice)} placeholder="免费" />
                <Select label="币种" value={currency} options={CURRENCIES} onChange={setCurrency} />
              </div>
            </Cell>
            <Cell label="付款周期">
              <Select label="付款周期" value={cycle} options={CYCLES} onChange={setCycle} />
            </Cell>
            <Cell label="到期日">
              <DateField label="到期日" value={expires} onChange={setExpires} onValidityChange={setDateValid} placeholder="长期" />
            </Cell>
            <Cell label="到期后自动顺延">
              <div class="ctl"><Switch label="到期后自动顺延" checked={autoRenew} onChange={setAutoRenew} /></div>
            </Cell>
          </div>
        </Sec>

        <Sec title="流量">
          <div class="fg">
            <Cell label="每期额度">
              <div class="combo">
                <input class="input mono" aria-label="每期额度" inputMode="decimal" aria-invalid={quotaNum === null} value={quota} onInput={val(setQuota)} placeholder="不限" />
                <Select label="单位" value={quotaUnit} options={UNITS} onChange={setQuotaUnit} />
              </div>
            </Cell>
            <Field label="每月重置日">
              <input class="input mono" inputMode="numeric" aria-invalid={dayNum === null && (resetDay.trim() !== "" || failed)} value={resetDay} onInput={val(setResetDay)} />
            </Field>
            <Cell label="计算方式" w={2}>
              <Seg label="计算方式" value={mode} options={MODES} onChange={setMode} />
            </Cell>
          </div>

          {!isNew ? (
            <Fold title="流量校正" onToggle={syncTrafficOnOpen}>
              <div class="fg">
                {gibInput("本期上传", fixTx, setFixTx)}
                {gibInput("本期下载", fixRx, setFixRx)}
                {gibInput("累计上传", fixTotalTx, setFixTotalTx)}
                {gibInput("累计下载", fixTotalRx, setFixTotalRx)}
              </div>
              <div class="fold-f">
                <ActionButton action={fix} done="已写入" onClick={writeTraffic}>写入</ActionButton>
                <ActionNote action={fix} />
              </div>
            </Fold>
          ) : null}
        </Sec>

        <div class="sheet-f">
          {!isNew ? (
            <ArmedButton
              label="删除节点"
              confirm="确认删除"
              hint="Token 立即失效，历史和流量记录一并清除"
              disabled={save.phase === "busy"}
              onConfirm={() => {
                save.reset();
                return del.run(async () => {
                  await api.deleteNode(node.id);
                  // Leave the editor immediately before a racing WS frame removes the node and flashes "not found".
                  navigate("/admin/nodes", true);
                  void onRefresh();
                });
              }}
            />
          ) : null}
          <Failure text={firstFailure(save, del)} />
          <ActionButton action={save} type="submit" class="btn primary" disabled={del.phase === "busy"} done={isNew ? "已添加" : "已保存"}>{isNew ? "添加" : "保存"}</ActionButton>
        </div>
      </form>
    </>
  );
}

/* ------------------------------------------------- install step after adding */

type AddStep =
  | { kind: "form" }
  | { kind: "issued"; id: string; token: string; copied: boolean };

function Install({ id, token, copied, onCopy }: { id: string; token: string; copied: boolean; onCopy: () => void }) {
  const [init, setInit] = useState<"systemd" | "openrc">("systemd");
  const pre = useRef<HTMLPreElement>(null);
  const hubUrl = `${location.protocol === "https:" ? "wss:" : "ws:"}//${location.host}/ws/agent`;
  const lines = [
    "curl -fsSL https://raw.githubusercontent.com/DejavuMoe/culse/master/packaging/install.sh | sh -s --",
    `--hub ${hubUrl}`,
    `--token ${token}`,
    `--init ${init}`
  ];

  // Guard against accidental tab refresh before copying the one-time token.
  useEffect(() => {
    if (copied) return;
    const onUnload = (e: BeforeUnloadEvent) => { e.preventDefault(); };
    window.addEventListener("beforeunload", onUnload);
    return () => window.removeEventListener("beforeunload", onUnload);
  }, [copied]);

  return (
    <>
      <div class="ph"><h1>在 {id} 上安装 Agent</h1></div>
      <div class="pane sheet">
        <Sec title="系统" list>
          <Seg
            label="系统"
            value={init}
            onChange={setInit}
            options={[{ value: "systemd", label: "Debian · systemd" }, { value: "openrc", label: "Alpine · OpenRC" }]}
          />
        </Sec>
        <Sec title="命令" list>
          <pre ref={pre} class="codebox">{lines.join(" \\\n  ")}</pre>
          <p class="once">Token 只在这一页显示。</p>
        </Sec>
        <div class="sheet-f">
          <span class="note" aria-hidden="true" />
          <CopyButton text={lines.join(" ")} target={pre} onCopy={onCopy} />
          <a class="btn primary" href="/admin/nodes" onClick={follow}>完成</a>
        </div>
      </div>
    </>
  );
}

function AddFlow({ onRefresh }: { onRefresh: () => Promise<unknown> }) {
  const [step, setStep] = useState<AddStep>({ kind: "form" });
  return step.kind === "issued"
    ? <Install id={step.id} token={step.token} copied={step.copied} onCopy={() => setStep((s) => (s.kind === "issued" ? { ...s, copied: true } : s))} />
    : <NodeEditor node={null} onRefresh={onRefresh} onCreated={(id, token) => { setStep({ kind: "issued", id, token, copied: false }); window.scrollTo(0, 0); }} />;
}

/* -------------------------------------------------------------------- nodes */

function NodesAdmin({ hub }: { hub: HubState }) {
  return (
    <>
      <div class="ph">
        <h1>节点<span class="num">{hub.nodes.length}</span></h1>
        <div class="r">
          <a class="btn primary" href="/admin/add" onClick={follow}><Icon name="plus" size={14} />添加节点</a>
        </div>
      </div>

      {hub.nodes.length === 0 ? (
        <div class="empty">还没有节点</div>
      ) : (
        <div class="tbl stack">
          <table>
            <thead>
              <tr>
                <th>节点</th>
                <th>IP</th>
                <th>Agent</th>
                <th class="r" />
              </tr>
            </thead>
            <tbody>
              {[...hub.nodes].sort(byRank).map((n) => (
                <tr key={n.id}>
                  <td>
                    <div class="nm">
                      <span class={`sd${n.online ? "" : " off"}`} role="img" aria-label={n.online ? "在线" : "离线"} />
                      {n.region ? <span class="tag">{n.region}</span> : null}
                      <div class="nm-t">
                        <div class="nm-n">{n.name}</div>
                        <div class="sub">{n.id}</div>
                      </div>
                    </div>
                  </td>
                  <td class="ips">
                    {n.ip4 || n.ip6 ? (
                      <>
                        {n.ip4 ? <div class="ip"><span>{n.ip4}</span><CopyIcon text={n.ip4} label="IPv4" /></div> : null}
                        {n.ip6 ? <div class="ip"><span>{n.ip6}</span><CopyIcon text={n.ip6} label="IPv6" /></div> : null}
                      </>
                    ) : <span class="i3">未连接过</span>}
                  </td>
                  <td class="ver">{n.agent_version ? `v${n.agent_version}` : <span class="i3">—</span>}</td>
                  <td class="r">
                    <a class="btn" href={`/admin/nodes/${encodeURIComponent(n.id)}`} onClick={follow}>编辑</a>
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      )}
    </>
  );
}

/* ------------------------------------------------------------------- alerts */

function AlertsAdmin({ hub, onRefresh }: { hub: HubState; onRefresh: () => Promise<unknown> }) {
  const [pName, setPName] = useState("");
  const [pHost, setPHost] = useState("");
  const [pPort, setPPort] = useState("443");
  const [pIv, setPIv] = useState("30");
  const [editId, setEditId] = useState<number | null>(null);
  const [eName, setEName] = useState("");
  const [eHost, setEHost] = useState("");
  const [ePort, setEPort] = useState("443");
  const [eIv, setEIv] = useState("30");
  const [tgToken, setTgToken] = useState("");
  const [tgChat, setTgChat] = useState(hub.site.telegram_chat_id || "");
  const [whUrl, setWhUrl] = useState(hub.site.webhook_url || "");
  const [whSecret, setWhSecret] = useState("");
  const [offline, setOffline] = useState(String(hub.site.offline_grace_sec ?? 90));
  const [trafficPct, setTrafficPct] = useState(String(hub.site.traffic_warn_pct ?? 85));
  const [expiryDays, setExpiryDays] = useState(String(hub.site.expiry_warn_days ?? 7));

  const add = useAction();
  const edit = useAction();
  const rm = useAction();
  const save = useAction();
  const test = useAction();

  // Serialise all TCPing target list writes so concurrent edit/add/delete never races.
  const targetsBusy = add.phase === "busy" || edit.phase === "busy" || rm.phase === "busy";

  const targetIdsKey = hub.ping_targets.map((x) => x.id).join(",");
  useEffect(() => {
    if (editId !== null && !hub.ping_targets.some((x) => x.id === editId)) {
      setEditId(null);
      edit.reset();
    }
  }, [editId, targetIdsKey]);

  const putTargets = async (next: unknown[]) => {
    await api.savePings(next as Array<Record<string, unknown>>);
    await onRefresh();
  };

  const startEdit = (t: PingTarget) => {
    if (targetsBusy) return;
    add.reset();
    edit.reset();
    rm.reset();
    setEditId(t.id);
    setEName(t.name);
    setEHost(t.host || "");
    setEPort(String(t.port ?? 443));
    setEIv(String(t.interval_sec ?? 30));
  };

  const cancelEdit = () => {
    if (edit.phase === "busy") return;
    edit.reset();
    setEditId(null);
  };

  const parseTargetInput = (hRaw: string, pRaw: string, ivRaw: string, act: Action) => {
    const host = hRaw.trim();
    const port = parseIntRange(pRaw, 1, 65535);
    const iv = parseIntRange(ivRaw, 5, 86400);
    if (!host) { act.fail("填写主机"); return null; }
    if (port === null) { act.fail("端口填 1 到 65535"); return null; }
    if (iv === null) { act.fail("间隔不少于 5 秒"); return null; }
    return { host, port, iv };
  };

  const saveEdit = (e: Event) => {
    e.preventDefault();
    if (targetsBusy || editId === null) return;
    add.reset();
    rm.reset();
    const parsed = parseTargetInput(eHost, ePort, eIv, edit);
    if (!parsed) return;
    const id = editId;
    const next = hub.ping_targets.map((x) =>
      x.id === id
        ? { ...x, id: x.id, name: eName.trim() || parsed.host, host: parsed.host, port: parsed.port, interval_sec: parsed.iv, enabled: x.enabled ?? true }
        : x
    );
    void edit.run(() => putTargets(next)).then((ok) => {
      if (ok) setEditId(null);
    });
  };

  const addTarget = (e: Event) => {
    e.preventDefault();
    if (targetsBusy) return;
    edit.reset();
    rm.reset();
    const parsed = parseTargetInput(pHost, pPort, pIv, add);
    if (!parsed) return;
    const maxId = hub.ping_targets.reduce((m, x) => Math.max(m, x.id), 0);
    void add.run(() => putTargets([...hub.ping_targets, { id: maxId + 1, name: pName.trim() || parsed.host, host: parsed.host, port: parsed.port, interval_sec: parsed.iv, enabled: true }]))
      .then((ok) => { if (ok) { setPName(""); setPHost(""); } });
  };

  const offlineNum = parseIntRange(offline, 0, 86400);
  const trafficNum = parseIntRange(trafficPct, 0, 100);
  const expiryNum = parseIntRange(expiryDays, 0, 365);

  const saveAll = () => {
    if (save.phase === "busy") return;
    test.reset();
    if (offlineNum === null) { save.fail("离线判定填 0 到 86400 的整数"); return; }
    if (trafficNum === null) { save.fail("流量告警填 0 到 100 的整数"); return; }
    if (expiryNum === null) { save.fail("到期提醒填 0 到 365 的整数"); return; }
    const body: Record<string, unknown> = {
      telegram_chat_id: tgChat.trim(),
      webhook_url: whUrl.trim(),
      offline_grace_sec: offlineNum,
      traffic_warn_pct: trafficNum,
      expiry_warn_days: expiryNum
    };
    if (tgToken.trim()) body.telegram_bot_token = tgToken.trim();
    if (whSecret.trim()) body.webhook_secret = whSecret.trim();
    void save.run(async () => { await api.saveSettings(body); await onRefresh(); })
      .then((ok) => { if (ok) { setTgToken(""); setWhSecret(""); } });
  };

  const listFailure = firstFailure(add, edit, rm);
  const editFailed = edit.phase === "failed";
  const ePortOk = parseIntRange(ePort, 1, 65535) !== null;
  const eIvOk = parseIntRange(eIv, 5, 86400) !== null;

  return (
    <>
      <div class="ph"><h1>告警</h1></div>
      <div class="pane sheet">
        <Sec title="TCPing 目标" list>
          {/* One grid for the head, every row, the row being edited and the new row: a value and the
              input that replaces it share a box, so editing changes no height, edge or column. */}
          <div class="tg">
            <div class="tg-r tg-h" aria-hidden="true">
              <span>名称</span><span>主机</span><span>端口</span><span>间隔</span><span />
            </div>
            {hub.ping_targets.map((t) =>
              editId === t.id ? (
                <form
                  key={t.id}
                  class="tg-r tg-f"
                  noValidate
                  onSubmit={saveEdit}
                  onKeyDown={(e) => { if (e.key === "Escape") cancelEdit(); }}
                >
                  <input class="input n" aria-label="名称" autoFocus value={eName} onInput={val(setEName)} placeholder="电信" />
                  <input class="input mono h" aria-label="主机" spellcheck={false} aria-invalid={editFailed && !eHost.trim()} value={eHost} onInput={val(setEHost)} placeholder="ct.example.com" />
                  <input class="input mono p" aria-label="端口" inputMode="numeric" maxLength={5} aria-invalid={editFailed && !ePortOk} value={ePort} onInput={val(setEPort)} />
                  <div class="combo i">
                    <input class="input mono" aria-label="间隔（秒）" inputMode="numeric" aria-invalid={editFailed && !eIvOk} value={eIv} onInput={val(setEIv)} />
                    <span class="unit">秒</span>
                  </div>
                  <div class="tg-a">
                    <button type="submit" class="btn primary" aria-busy={edit.phase === "busy"} disabled={targetsBusy}>保存</button>
                    <button type="button" class="btn" disabled={targetsBusy} onClick={cancelEdit}>取消</button>
                  </div>
                </form>
              ) : (
                <div key={t.id} class="tg-r">
                  <span class="tg-v n">{t.name}</span>
                  <span class="tg-v h">{t.host}</span>
                  <span class="tg-v p">{t.port}</span>
                  <span class="tg-v i">{t.interval_sec} 秒</span>
                  <div class="tg-a">
                    <button type="button" class="btn" disabled={targetsBusy} onClick={() => startEdit(t)}>编辑</button>
                    <ArmedButton
                      label="移除"
                      confirm="确认"
                      disabled={targetsBusy}
                      onConfirm={() => {
                        add.reset();
                        edit.reset();
                        return rm.run(() => putTargets(hub.ping_targets.filter((x) => x.id !== t.id)));
                      }}
                    />
                  </div>
                </div>
              )
            )}
            {hub.ping_targets.length < 8 ? (
              <form class="tg-r tg-f tg-new" noValidate onSubmit={addTarget}>
                <input class="input n" aria-label="名称" value={pName} onInput={val(setPName)} placeholder="电信" />
                <input class="input mono h" aria-label="主机" spellcheck={false} value={pHost} onInput={val(setPHost)} placeholder="ct.example.com" />
                <input class="input mono p" aria-label="端口" inputMode="numeric" maxLength={5} value={pPort} onInput={val(setPPort)} />
                <div class="combo i">
                  <input class="input mono" aria-label="间隔（秒）" inputMode="numeric" value={pIv} onInput={val(setPIv)} />
                  <span class="unit">秒</span>
                </div>
                <div class="tg-a">
                  <ActionButton action={add} type="submit" disabled={targetsBusy} done="已添加"><Icon name="plus" size={14} />添加</ActionButton>
                </div>
              </form>
            ) : null}
          </div>
          {listFailure ? <p class="sec-e" role="alert">{listFailure}</p> : null}
        </Sec>

        <Sec title="通知">
          <div class="fg">
            <Field label="Telegram Bot Token" w={2}><input class="input mono" type="password" autoComplete="off" value={tgToken} onInput={val(setTgToken)} placeholder={hub.site.telegram_token_set ? "不修改" : ""} /></Field>
            <Field label="Telegram Chat ID" w={2}><input class="input mono" spellcheck={false} value={tgChat} onInput={val(setTgChat)} placeholder="-100…" /></Field>
            <Field label="Webhook" w={2}><input class="input mono" spellcheck={false} value={whUrl} onInput={val(setWhUrl)} placeholder="https://" /></Field>
            <Field label="Webhook Secret" w={2}><input class="input mono" type="password" autoComplete="off" value={whSecret} onInput={val(setWhSecret)} placeholder={hub.site.webhook_secret_set ? "不修改" : "可选"} /></Field>
          </div>
        </Sec>

        <Sec title="阈值">
          <div class="fg n3">
            <Cell label="离线判定">
              <div class="combo">
                <input class="input mono" aria-label="离线判定" inputMode="numeric" aria-invalid={offlineNum === null} value={offline} onInput={val(setOffline)} />
                <span class="unit">秒</span>
              </div>
            </Cell>
            <Cell label="流量告警">
              <div class="combo">
                <input class="input mono" aria-label="流量告警" inputMode="numeric" aria-invalid={trafficNum === null} value={trafficPct} onInput={val(setTrafficPct)} />
                <span class="unit">%</span>
              </div>
            </Cell>
            <Cell label="到期提醒">
              <div class="combo">
                <input class="input mono" aria-label="到期提醒" inputMode="numeric" aria-invalid={expiryNum === null} value={expiryDays} onInput={val(setExpiryDays)} />
                <span class="unit">天</span>
              </div>
            </Cell>
          </div>
        </Sec>

        <div class="sheet-f">
          <ActionButton action={test} done="已发送" onClick={() => { save.reset(); void test.run(() => api.testAlert()); }}>发送测试</ActionButton>
          <Failure text={firstFailure(save, test)} />
          <ActionButton action={save} class="btn primary" done="已保存" onClick={saveAll}>保存</ActionButton>
        </div>
      </div>
    </>
  );
}

/* ----------------------------------------------------------------- settings */

const THEMES: Array<{ value: SiteTheme; label: string }> = [
  { value: "auto", label: "跟随系统" },
  { value: "light", label: "浅色" },
  { value: "dark", label: "深色" }
];

const DL_ERRORS: Record<string, string> = {
  connect_failed: "连接不上",
  tls_failed: "证书校验没有通过",
  https_unsupported: "这个 Hub 没有编译 TLS",
  send_failed: "传输中断",
  read_failed: "传输中断",
  timeout: "超时",
  bad_response: "响应无法解析",
  bad_redirect: "跳转地址无效",
  insecure_redirect: "拒绝从 https 跳到 http",
  too_many_redirects: "跳转次数过多",
  too_large: "文件过大",
  truncated: "文件不完整",
  not_mmdb: "不是 MMDB 文件",
  write_failed: "写不进数据目录",
  cancelled: "已取消",
  out_of_memory: "内存不足",
  invalid_url: "链接无效"
};
const dlError = (code: string): string => DL_ERRORS[code] ?? (/^http_\d+$/.test(code) ? `HTTP ${code.slice(5)}` : code || "未知原因");

type MmdbViewState =
  | { kind: "running"; received: number; total: number }
  | { kind: "error"; message: string }
  | { kind: "ready"; active: boolean };

function deriveMmdbState(hub: HubState, dlAction: Action): MmdbViewState {
  const dl = hub.site.mmdb_dl;
  if (dl?.state === "running") return { kind: "running", received: dl.received, total: dl.total };
  if (dlAction.phase === "failed") return { kind: "error", message: dlAction.message };
  if (dl?.state === "error") return { kind: "error", message: `下载失败：${dlError(dl.error)}` };
  return { kind: "ready", active: !!hub.site.mmdb_active };
}

function MmdbStatus({ hub, dlAction }: { hub: HubState; dlAction: Action }) {
  const st = deriveMmdbState(hub, dlAction);
  if (st.kind === "running") {
    const pct = st.total > 0 ? Math.min(100, (st.received / st.total) * 100) : 0;
    return (
      <output class="calc dl">
        {/* One column wide: a percentage in a fixed box when the size is known, else the bytes so far. */}
        <span class="pct">{st.total > 0 ? `${Math.floor(pct)}%` : fmtBytes(st.received)}</span>
        <span class={`bar${st.total > 0 ? "" : " busy"}`}><i style={st.total > 0 ? { transform: `scaleX(${(pct / 100).toFixed(4)})` } : undefined} /></span>
      </output>
    );
  }
  if (st.kind === "error") return <output class="calc line err" role="alert">{st.message}</output>;
  return (
    <output class="calc">
      <span class={`sd${st.active ? "" : " warn"}`} />
      {st.active ? "已加载" : "未加载"}
    </output>
  );
}

function SettingsAdmin({ hub, wsLive, onRefresh }: { hub: HubState; wsLive: boolean; onRefresh: () => Promise<unknown> }) {
  const site = hub.site;
  const [title, setTitle] = useState(site.title);
  const [theme, setTheme] = useState<SiteTheme>(site.theme || "auto");
  const [globe, setGlobe] = useState(site.globe_open);
  const [mmdbUrl, setMmdbUrl] = useState(site.mmdb_url || "");
  const [user, setUser] = useState(site.admin_username || "admin");
  const [newPw, setNewPw] = useState("");

  const save = useAction();
  const dl = useAction();
  const downloading = site.mmdb_dl?.state === "running";

  // Fallback poll while downloading an MMDB if the live WebSocket is interrupted.
  useEffect(() => {
    if (!downloading || wsLive) return;
    const t = window.setInterval(() => { void onRefresh(); }, 2000);
    return () => clearInterval(t);
  }, [downloading, wsLive]);

  const saveAll = () => {
    if (save.phase === "busy") return;
    const name = user.trim();
    if (!/^[A-Za-z0-9_.-]{1,32}$/.test(name)) { save.fail("用户名只能用字母、数字和 . _ -"); return; }
    const payload: Record<string, unknown> = {
      site_title: title.trim() || "culse",
      theme,
      globe_open: globe
    };
    if (name !== (site.admin_username || "admin")) payload.admin_username = name;
    if (newPw) payload.new_password = newPw;
    void save.run(async () => { await api.saveSettings(payload); await onRefresh(); }).then((ok) => { if (ok) setNewPw(""); });
  };

  const download = () => {
    if (downloading || dl.phase === "busy") return;
    const url = mmdbUrl.trim();
    if (!/^https?:\/\/\S+$/i.test(url)) { dl.fail("填写 http 或 https 开头的直链"); return; }
    void dl.run(async () => { await api.downloadMmdb(url); await onRefresh(); });
  };

  return (
    <>
      <div class="ph"><h1>设置</h1></div>
      <div class="pane sheet">
        <Sec title="站点">
          <div class="fg">
            <Field label="标题" w={2}><input class="input" value={title} onInput={val(setTitle)} /></Field>
            <Cell label="默认配色">
              <Seg label="默认配色" value={theme} options={THEMES} onChange={setTheme} />
            </Cell>
            <Cell label="首页地球">
              <Seg label="首页地球" value={globe ? "open" : "shut"} options={[{ value: "open", label: "展开" }, { value: "shut", label: "收起" }]} onChange={(v) => setGlobe(v === "open")} />
            </Cell>
          </div>
        </Sec>

        <Sec title="地区识别">
          <div class="fg">
            <Cell label="MMDB"><MmdbStatus hub={hub} dlAction={dl} /></Cell>
            <Cell label="从直链下载" w={3}>
              <div class="pair">
                <input
                  class="input mono"
                  aria-label="MMDB 直链"
                  spellcheck={false}
                  value={mmdbUrl}
                  onInput={(e) => { setMmdbUrl(e.currentTarget.value); if (dl.phase === "failed") dl.reset(); }}
                  placeholder="https://"
                />
                <ActionButton action={dl} done="已开始" disabled={downloading} onClick={download}><Icon name="download" size={14} />下载</ActionButton>
              </div>
            </Cell>
          </div>
        </Sec>

        <Sec title="管理员">
          <div class="fg">
            <Field label="用户名" w={2}>
              <input class="input" autoComplete="username" autoCapitalize="none" spellcheck={false} maxLength={32} value={user} onInput={val(setUser)} />
            </Field>
            <Field label="新密码" w={2}>
              <input class="input" type="password" autoComplete="new-password" value={newPw} onInput={val(setNewPw)} placeholder="不修改" />
            </Field>
          </div>
        </Sec>

        <Sec title="数据">
          <div class="fg">
            <Cell label="数据目录" w={2}><output class="calc line pick">{site.data_dir || "—"}</output></Cell>
            <Cell label="数据库"><output class="calc">{fmtBytes(site.sqlite_bytes)}</output></Cell>
            <Cell>
              <a class="btn" href="/api/admin/backup" download="culse-backup.db"><Icon name="download" size={14} />下载备份</a>
            </Cell>
          </div>
        </Sec>

        <div class="sheet-f">
          <ActionNote action={save} />
          <ActionButton action={save} class="btn primary" done="已保存" onClick={saveAll}>保存</ActionButton>
        </div>
      </div>
    </>
  );
}

/* --------------------------------------------------------------------- root */

export function AdminView({ hub, route, wsLive, onRefresh }: AdminViewProps) {
  if (route.kind === "add") return <AddFlow onRefresh={onRefresh} />;
  if (route.kind === "edit") {
    const node = hub.nodes.find((n) => n.id === route.nodeId);
    if (!node) {
      return <div class="ph"><BackToNodes /><h1>找不到这个节点</h1></div>;
    }
    return <NodeEditor node={node} onRefresh={onRefresh} onCreated={() => {}} />;
  }
  if (route.kind === "admin" && route.tab === "alerts") return <AlertsAdmin hub={hub} onRefresh={onRefresh} />;
  if (route.kind === "admin" && route.tab === "settings") return <SettingsAdmin hub={hub} wsLive={wsLive} onRefresh={onRefresh} />;
  return <NodesAdmin hub={hub} />;
}
