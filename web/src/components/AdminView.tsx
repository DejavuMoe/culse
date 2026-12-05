import { useState } from "preact/hooks";
import type { BillingMode, HubState, ThemeId } from "../types";
import { api } from "../api";
import { billingLabel, fmtBytes, fmtGiB } from "../format";

interface AdminViewProps {
  hub: HubState;
  tab: "nodes" | "alerts" | "settings";
  onRefresh: () => void;
  onToast: (msg: string) => void;
  onInspectNode: (id: string) => void;
}

export function AdminView({ hub, tab, onRefresh, onToast, onInspectNode }: AdminViewProps) {
  const [addOpen, setAddOpen] = useState(false);
  const [issuedToken, setIssuedToken] = useState<{ id: string; token: string } | null>(null);
  const [initKind, setInitKind] = useState<"systemd" | "openrc">("systemd");

  // Add node form
  const [nid, setNid] = useState("");
  const [nname, setNname] = useState("");
  const [ngroup, setNgroup] = useState("prod");
  const [nregion, setNregion] = useState("");
  const [nmode, setNmode] = useState<BillingMode>("both");
  const [nquota, setNquota] = useState("1000");
  const [nrday, setNrday] = useState("1");
  const [nprice, setNprice] = useState("");
  const [nexp, setNexp] = useState("");

  // Ping form
  const [pName, setPName] = useState("");
  const [pHost, setPHost] = useState("");
  const [pPort, setPPort] = useState("443");
  const [pIv, setPIv] = useState("30");

  // Settings / Alerts form
  const [sTitle, setSTitle] = useState(hub.site.title);
  const [sTheme, setSTheme] = useState<ThemeId>(hub.site.theme);
  const [sGlobe, setSGlobe] = useState(hub.site.globe_open);
  const [sGeoMode, setSGeoMode] = useState<"mmdb" | "manual">(hub.site.geoip_mode || "manual");
  const [sMmdb, setSMmdb] = useState(hub.site.mmdb_path || "/var/lib/culse/GeoLite2-Country.mmdb");
  const [sTgToken, setSTgToken] = useState("");
  const [sTgChat, setSTgChat] = useState(hub.site.telegram_chat_id || "");
  const [sWhUrl, setSWhUrl] = useState(hub.site.webhook_url || "");
  const [sOffline, setSOffline] = useState(String(hub.site.offline_grace_sec ?? 90));
  const [sTrafficPct, setSTrafficPct] = useState(String(hub.site.traffic_warn_pct ?? 85));
  const [sNewPw, setSNewPw] = useState("");

  const hubWsUrl = `${location.protocol === "https:" ? "wss:" : "ws:"}//${location.host}/ws/agent`;

  const submitNode = async () => {
    try {
      const res = await api.upsertNode({
        id: nid.trim(),
        name: nname.trim() || nid.trim(),
        group: ngroup.trim() || "default",
        region: nregion.trim().toUpperCase(),
        billing_mode: nmode,
        traffic_quota_gb: Number(nquota) || 0,
        reset_day: Number(nrday) || 1,
        price: nprice.trim(),
        expires_at: nexp.trim()
      });
      setAddOpen(false);
      setNid(""); setNname("");
      if (res.token) setIssuedToken({ id: res.id, token: res.token });
      onToast(`已写入 culse.ini: ${res.id}`);
      onRefresh();
    } catch (e) {
      onToast(`失败: ${(e as Error).message}`);
    }
  };

  if (tab === "nodes") {
    return (
      <div>
        <div class="tbar">
          <span class="cap">NODE REGISTRY · culse.ini</span>
          <div class="r">
            <button class="b pri" onClick={() => setAddOpen(true)}>+ 新增节点</button>
          </div>
        </div>

        <div class="tbw">
          <table class="tb">
            <thead>
              <tr>
                <th>NODE</th>
                <th>REGION / GEO</th>
                <th>GROUP</th>
                <th>CYCLE</th>
                <th>BILLING</th>
                <th>VISIBILITY</th>
                <th>ACTIONS</th>
              </tr>
            </thead>
            <tbody>
              {hub.nodes.map((n) => (
                <tr key={n.id}>
                  <td>
                    <span class={`led ${n.online ? "on" : "off"}`} style={{ marginRight: "7px" }} />
                    <strong>{n.name}</strong>
                    <div class="t3" style={{ fontSize: "10.5px" }}>{n.id}{n.ip ? ` · ${n.ip}` : ""}</div>
                  </td>
                  <td>{n.region || "—"} <span class="t3">{n.geo_source || ""}</span></td>
                  <td>{n.group}</td>
                  <td>{billingLabel(n.cycle_mode)} · {n.cycle_quota_gb ? fmtGiB(n.cycle_quota_gb) : "∞"} (D{n.reset_day})</td>
                  <td>{n.price || "—"} {n.expires_at ? `· ${n.expires_at}` : ""}</td>
                  <td>
                    <button
                      class={`b${n.hidden ? "" : " on"}`}
                      onClick={async () => {
                        await api.upsertNode({ id: n.id, name: n.name, hidden: !n.hidden });
                        onToast(`${n.id} -> ${!n.hidden ? "仅管理员" : "公开"}`);
                        onRefresh();
                      }}
                    >
                      {n.hidden ? "HIDDEN" : "PUBLIC"}
                    </button>
                  </td>
                  <td>
                    <div class="bgp">
                      <button class="b" onClick={() => onInspectNode(n.id)}>详情</button>
                      <button
                        class="b danger"
                        onClick={async () => {
                          if (!confirm(`确认删除节点 ${n.name} (${n.id})？`)) return;
                          await api.deleteNode(n.id);
                          onToast(`已删除 ${n.id}`);
                          onRefresh();
                        }}
                      >
                        删除
                      </button>
                    </div>
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>

        {addOpen ? (
          <div class="modal-bg" onClick={() => setAddOpen(false)}>
            <div class="modal-card" onClick={(e) => e.stopPropagation()}>
              <div class="sh"><span class="idx">+</span><h2>NEW NODE</h2><div class="rule" /></div>
              <div style={{ display: "grid", gridTemplateColumns: "1fr 1fr", gap: "10px" }}>
                <div class="field"><label>节点 ID (英文字母/数字/-)</label><input class="inp" value={nid} onInput={(e) => setNid((e.target as HTMLInputElement).value)} placeholder="at-vie" /></div>
                <div class="field"><label>显示名称</label><input class="inp" value={nname} onInput={(e) => setNname((e.target as HTMLInputElement).value)} placeholder="Netcup VIE" /></div>
                <div class="field"><label>分组</label><input class="inp" value={ngroup} onInput={(e) => setNgroup((e.target as HTMLInputElement).value)} /></div>
                <div class="field"><label>地区码 (留空走 MMDB)</label><input class="inp" value={nregion} onInput={(e) => setNregion((e.target as HTMLInputElement).value)} placeholder="AT / JP / US" /></div>
                <div class="field"><label>计费口径</label>
                  <select class="inp" value={nmode} onChange={(e) => setNmode((e.target as HTMLSelectElement).value as BillingMode)}>
                    <option value="both">双向合计 (Up + Down)</option>
                    <option value="outbound">仅出站 (Upload)</option>
                    <option value="max">取较大值 (Max)</option>
                  </select>
                </div>
                <div class="field"><label>周期配额 (GiB) / 重置日 (1-28)</label>
                  <div style={{ display: "grid", gridTemplateColumns: "2fr 1fr", gap: "6px" }}>
                    <input class="inp" value={nquota} onInput={(e) => setNquota((e.target as HTMLInputElement).value)} />
                    <input class="inp" value={nrday} onInput={(e) => setNrday((e.target as HTMLInputElement).value)} />
                  </div>
                </div>
                <div class="field"><label>价格 (仅登录可见)</label><input class="inp" value={nprice} onInput={(e) => setNprice((e.target as HTMLInputElement).value)} placeholder="€7.50/mo" /></div>
                <div class="field"><label>到期日期</label><input class="inp" value={nexp} onInput={(e) => setNexp((e.target as HTMLInputElement).value)} placeholder="2027-01-15" /></div>
              </div>
              <div style={{ display: "flex", justifyContent: "flex-end", gap: "8px", marginTop: "12px" }}>
                <button class="b" onClick={() => setAddOpen(false)}>取消</button>
                <button class="b pri" onClick={submitNode}>创建并签发 Token</button>
              </div>
            </div>
          </div>
        ) : null}

        {issuedToken ? (
          <div class="modal-bg" onClick={() => setIssuedToken(null)}>
            <div class="modal-card" onClick={(e) => e.stopPropagation()}>
              <div class="sh"><span class="idx">!</span><h2>ONE-TIME AGENT TOKEN · {issuedToken.id}</h2><div class="rule" /></div>
              <p class="t2" style={{ margin: "0 0 10px", fontSize: "12px" }}>
                Token 仅展示一次（服务端仅保留 BLAKE2b 哈希）。请选择目标系统部署命令：
              </p>
              <div class="bgp" style={{ marginBottom: "8px" }}>
                <button class={`b${initKind === "systemd" ? " on" : ""}`} onClick={() => setInitKind("systemd")}>Debian / systemd</button>
                <button class={`b${initKind === "openrc" ? " on" : ""}`} onClick={() => setInitKind("openrc")}>Alpine / OpenRC</button>
              </div>
              <div class="codebox">
{`curl -fsSL https://raw.githubusercontent.com/DejavuMoe/culse/master/packaging/install.sh | sh -s -- \\
  --hub ${hubWsUrl} \\
  --token ${issuedToken.token} \\
  --init ${initKind}`}
              </div>
              <div style={{ display: "flex", justifyContent: "flex-end", marginTop: "10px" }}>
                <button class="b pri" onClick={() => setIssuedToken(null)}>已保存，关闭</button>
              </div>
            </div>
          </div>
        ) : null}
      </div>
    );
  }

  if (tab === "alerts") {
    return (
      <div class="admin-grid">
        <section class="pn tk" style={{ padding: "14px" }}>
          <div class="sh"><span class="idx">01</span><h2>READ-ONLY TCPING ({hub.ping_targets.length}/8)</h2><div class="rule" /></div>
          {hub.ping_targets.map((t) => (
            <div key={t.id} style={{ display: "flex", justifyContent: "space-between", alignItems: "center", padding: "7px 8px", border: "1px solid var(--ln)", marginBottom: "6px" }}>
              <div>
                <strong>{t.name}</strong>
                <div class="mono t3" style={{ fontSize: "10.5px" }}>{t.host}:{t.port} · {t.interval_sec}s</div>
              </div>
              <button
                class="b danger"
                onClick={async () => {
                  const next = hub.ping_targets.filter((x) => x.id !== t.id);
                  await api.savePings(next as unknown as Array<Record<string, unknown>>);
                  onToast("已同步 PING_CONFIG 到在线 Agent");
                  onRefresh();
                }}
              >
                移除
              </button>
            </div>
          ))}
          {hub.ping_targets.length < 8 ? (
            <div style={{ marginTop: "10px", borderTop: "1px solid var(--ln)", paddingTop: "10px" }}>
              <div style={{ display: "grid", gridTemplateColumns: "1fr 1fr", gap: "8px" }}>
                <div class="field"><label>名称</label><input class="inp" value={pName} onInput={(e) => setPName((e.target as HTMLInputElement).value)} placeholder="电信 CT" /></div>
                <div class="field"><label>主机 / IP</label><input class="inp" value={pHost} onInput={(e) => setPHost((e.target as HTMLInputElement).value)} placeholder="113.108.81.189" /></div>
                <div class="field"><label>端口</label><input class="inp" value={pPort} onInput={(e) => setPPort((e.target as HTMLInputElement).value)} /></div>
                <div class="field"><label>间隔 (s)</label><input class="inp" value={pIv} onInput={(e) => setPIv((e.target as HTMLInputElement).value)} /></div>
              </div>
              <button
                class="b pri"
                onClick={async () => {
                  if (!pHost.trim()) return;
                  const maxId = hub.ping_targets.reduce((m, x) => Math.max(m, x.id), 0);
                  const next = [
                    ...hub.ping_targets,
                    { id: maxId + 1, name: pName.trim() || pHost.trim(), host: pHost.trim(), port: Number(pPort) || 443, interval_sec: Number(pIv) || 30, enabled: true }
                  ];
                  await api.savePings(next as unknown as Array<Record<string, unknown>>);
                  setPName(""); setPHost("");
                  onToast("已添加并下发 TCPing 目标");
                  onRefresh();
                }}
              >
                + 添加目标
              </button>
            </div>
          ) : null}
        </section>

        <section class="pn tk" style={{ padding: "14px" }}>
          <div class="sh"><span class="idx">02</span><h2>TELEGRAM &amp; WEBHOOK</h2><div class="rule" /></div>
          <div class="field"><label>Telegram Bot Token (留空保留原值)</label><input class="inp" type="password" value={sTgToken} onInput={(e) => setSTgToken((e.target as HTMLInputElement).value)} placeholder="••••••••" /></div>
          <div class="field"><label>Telegram Chat ID</label><input class="inp" value={sTgChat} onInput={(e) => setSTgChat((e.target as HTMLInputElement).value)} placeholder="-100..." /></div>
          <div class="field"><label>Webhook URL</label><input class="inp" value={sWhUrl} onInput={(e) => setSWhUrl((e.target as HTMLInputElement).value)} placeholder="https://hooks.example/culse" /></div>
          <div style={{ display: "grid", gridTemplateColumns: "1fr 1fr", gap: "8px" }}>
            <div class="field"><label>离线宽限 (秒)</label><input class="inp" value={sOffline} onInput={(e) => setSOffline((e.target as HTMLInputElement).value)} /></div>
            <div class="field"><label>周期流量阈值 (%)</label><input class="inp" value={sTrafficPct} onInput={(e) => setSTrafficPct((e.target as HTMLInputElement).value)} /></div>
          </div>
          <div style={{ display: "flex", gap: "8px" }}>
            <button
              class="b pri"
              onClick={async () => {
                const body: Record<string, unknown> = {
                  telegram_chat_id: sTgChat.trim(),
                  webhook_url: sWhUrl.trim(),
                  offline_grace_sec: Number(sOffline) || 90,
                  traffic_warn_pct: Number(sTrafficPct) || 85
                };
                if (sTgToken.trim()) body.telegram_bot_token = sTgToken.trim();
                await api.saveSettings(body);
                setSTgToken("");
                onToast("告警配置已保存至 culse.ini");
                onRefresh();
              }}
            >
              保存告警配置
            </button>
            <button
              class="b"
              onClick={async () => {
                await api.testAlert();
                onToast("已派发测试告警");
              }}
            >
              发送测试
            </button>
          </div>
        </section>
      </div>
    );
  }

  return (
    <div class="admin-grid">
      <section class="pn tk" style={{ padding: "14px" }}>
        <div class="sh"><span class="idx">01</span><h2>SITE &amp; THEME (culse.ini)</h2><div class="rule" /></div>
        <div class="field"><label>站点标题</label><input class="inp" value={sTitle} onInput={(e) => setSTitle((e.target as HTMLInputElement).value)} /></div>
        <div class="field">
          <label>深色主题（无浅色模式）</label>
          <div class="bgp">
            <button class={`b${sTheme === "green" ? " on" : ""}`} onClick={() => setSTheme("green")}>磷光绿</button>
            <button class={`b${sTheme === "cyan" ? " on" : ""}`} onClick={() => setSTheme("cyan")}>示波青</button>
            <button class={`b${sTheme === "amber" ? " on" : ""}`} onClick={() => setSTheme("amber")}>琥珀橙</button>
          </div>
        </div>
        <div class="field">
          <label>主页实时地球默认状态</label>
          <div class="bgp">
            <button class={`b${sGlobe ? " on" : ""}`} onClick={() => setSGlobe(true)}>默认展开</button>
            <button class={`b${!sGlobe ? " on" : ""}`} onClick={() => setSGlobe(false)}>默认收起</button>
          </div>
        </div>
        <div class="field">
          <label>GeoIP 模式（手动永远优先）</label>
          <div class="bgp" style={{ marginBottom: "6px" }}>
            <button class={`b${sGeoMode === "mmdb" ? " on" : ""}`} onClick={() => setSGeoMode("mmdb")}>手动 + 本地 .mmdb</button>
            <button class={`b${sGeoMode === "manual" ? " on" : ""}`} onClick={() => setSGeoMode("manual")}>仅手动地区码</button>
          </div>
          {sGeoMode === "mmdb" ? (
            <>
              <input class="inp" value={sMmdb} onInput={(e) => setSMmdb((e.target as HTMLInputElement).value)} />
              <div class="mono" style={{ fontSize: "10.5px", marginTop: "4px" }}>
                状态: {hub.site.mmdb_active ? <span class="ac">MMDB MMAP READY</span> : <span class="wn">未加载（检查路径）</span>}
              </div>
            </>
          ) : null}
        </div>
        <div class="field"><label>修改管理员密码 (留空不修改)</label><input class="inp" type="password" value={sNewPw} onInput={(e) => setSNewPw((e.target as HTMLInputElement).value)} placeholder="新密码" /></div>
        <button
          class="b pri"
          onClick={async () => {
            const payload: Record<string, unknown> = {
              site_title: sTitle.trim() || "culse",
              theme: sTheme,
              globe_open: sGlobe,
              geoip_mode: sGeoMode,
              mmdb_path: sMmdb.trim()
            };
            if (sNewPw.trim()) payload.new_password = sNewPw.trim();
            await api.saveSettings(payload);
            setSNewPw("");
            onToast("配置已原子写回 culse.ini");
            onRefresh();
          }}
        >
          保存配置
        </button>
      </section>

      <section class="pn tk" style={{ padding: "14px" }}>
        <div class="sh"><span class="idx">02</span><h2>SQLITE 366D STORAGE</h2><div class="rule" /></div>
        <dl class="kv" style={{ marginBottom: "14px" }}>
          <dt>DISK</dt><dd>{fmtBytes(hub.site.sqlite_bytes)}</dd>
          <dt>TIERS</dt><dd>1m (7d) · 10m (30d) · 1h (366d)</dd>
          <dt>COMMIT</dt><dd>WAL · 60s Batch Transaction</dd>
          <dt>BACKUP</dt><dd>SQLite VACUUM INTO 热快照</dd>
        </dl>
        <a class="b pri" href="/api/admin/backup" download="culse-backup.db" style={{ textDecoration: "none" }}>
          下载热备份 (.db)
        </a>
      </section>
    </div>
  );
}
