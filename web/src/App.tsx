import { useEffect, useState } from "preact/hooks";
import type { HubState } from "./types";
import { api, connectLiveStream } from "./api";
import { fmtRate } from "./format";
import { BoardView } from "./components/BoardView";
import { DetailView } from "./components/DetailView";
import { AdminView } from "./components/AdminView";

type Route =
  | { kind: "board" }
  | { kind: "detail"; nodeId: string }
  | { kind: "admin"; tab: "nodes" | "alerts" | "settings" };

export function App() {
  const [hub, setHub] = useState<HubState | null>(null);
  const [wsOk, setWsOk] = useState(false);
  const [route, setRoute] = useState<Route>({ kind: "board" });
  const [search, setSearch] = useState("");
  const [globeOpen, setGlobeOpen] = useState<boolean | null>(null);
  const [loginOpen, setLoginOpen] = useState(false);
  const [pw, setPw] = useState("");
  const [loginErr, setLoginErr] = useState("");
  const [toast, setToast] = useState("");

  const notify = (msg: string) => {
    setToast(msg);
    window.setTimeout(() => setToast((cur) => (cur === msg ? "" : cur)), 2600);
  };

  const refresh = () => {
    api.getState().then(setHub).catch(() => {});
  };

  useEffect(() => {
    refresh();
    const stop = connectLiveStream(
      (st) => setHub(st),
      (ok) => setWsOk(ok)
    );
    return stop;
  }, []);

  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      if (e.key === "/" && (document.activeElement as HTMLElement | null)?.tagName !== "INPUT") {
        const el = document.getElementById("culse-search");
        if (el) { e.preventDefault(); el.focus(); }
      } else if (e.key === "Escape") {
        setLoginOpen(false);
      }
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, []);

  useEffect(() => {
    if (hub?.site.title) document.title = hub.site.title;
  }, [hub?.site.title]);

  const theme = hub?.site.theme || "green";
  const effectiveGlobe =
    globeOpen !== null
      ? globeOpen
      : (localStorage.getItem("culse.globe") !== null
          ? localStorage.getItem("culse.globe") === "1"
          : (hub?.site.globe_open ?? true));

  const onlineCnt = hub ? hub.nodes.filter((n) => n.online).length : 0;
  const totalCnt = hub ? hub.nodes.length : 0;
  const sumRx = hub ? hub.nodes.reduce((s, n) => s + (n.rx_bps || 0), 0) : 0;
  const sumTx = hub ? hub.nodes.reduce((s, n) => s + (n.tx_bps || 0), 0) : 0;

  const doLogin = async (e: Event) => {
    e.preventDefault();
    setLoginErr("");
    try {
      await api.login(pw);
      setPw("");
      setLoginOpen(false);
      location.reload(); // Re-open WS with admin session cookie
    } catch (err) {
      setLoginErr((err as Error).message);
    }
  };

  return (
    <div class="culse-app" data-theme={theme}>
      <header class="mh">
        <div class="brand" onClick={() => setRoute({ kind: "board" })}>
          <div class="brand-mark">c_</div>
          <div>
            <div class="brand-n">{hub?.site.title || "culse"}</div>
            <div class="brand-s">v{hub?.version || "0.1.0"} · {wsOk ? "LIVE" : "SYNC"}</div>
          </div>
        </div>

        <div class="gstat">
          <div>
            <span class="cap">NODES</span>
            <span class="v"><span class="ac">{onlineCnt}</span> / {totalCnt}</span>
          </div>
          <div>
            <span class="cap">RX ↓</span>
            <span class="v s3">{fmtRate(sumRx)}</span>
          </div>
          <div>
            <span class="cap">TX ↑</span>
            <span class="v s2">{fmtRate(sumTx)}</span>
          </div>
        </div>

        <div class="mh-r">
          {route.kind === "board" ? (
            <span class="srch">
              <input
                id="culse-search"
                type="text"
                placeholder="筛选节点..."
                value={search}
                onInput={(e) => setSearch((e.target as HTMLInputElement).value)}
              />
              <kbd>/</kbd>
            </span>
          ) : null}

          {hub?.is_admin ? (
            <nav class="nav">
              <button class={route.kind === "board" || route.kind === "detail" ? "on" : ""} onClick={() => setRoute({ kind: "board" })}>看板</button>
              <button class={route.kind === "admin" && route.tab === "nodes" ? "on" : ""} onClick={() => setRoute({ kind: "admin", tab: "nodes" })}>节点</button>
              <button class={route.kind === "admin" && route.tab === "alerts" ? "on" : ""} onClick={() => setRoute({ kind: "admin", tab: "alerts" })}>告警</button>
              <button class={route.kind === "admin" && route.tab === "settings" ? "on" : ""} onClick={() => setRoute({ kind: "admin", tab: "settings" })}>配置</button>
              <button
                onClick={async () => {
                  await api.logout();
                  location.reload();
                }}
              >
                退出
              </button>
            </nav>
          ) : (
            <button class="b" onClick={() => setLoginOpen(true)}>登录</button>
          )}
        </div>
      </header>

      <main class="main">
        {!hub ? (
          <div class="pn" style={{ padding: "36px", textAlign: "center" }}>
            <span class="mono t3">CONNECTING TO CULSE-HUB...</span>
          </div>
        ) : route.kind === "board" ? (
          <BoardView
            hub={hub}
            search={search}
            globeOpen={effectiveGlobe}
            onToggleGlobe={() => {
              const next = !effectiveGlobe;
              setGlobeOpen(next);
              localStorage.setItem("culse.globe", next ? "1" : "0");
            }}
            onOpenNode={(id) => setRoute({ kind: "detail", nodeId: id })}
          />
        ) : route.kind === "detail" ? (
          <DetailView
            hub={hub}
            nodeId={route.nodeId}
            onBack={() => setRoute({ kind: "board" })}
          />
        ) : (
          <AdminView
            hub={hub}
            tab={route.tab}
            onRefresh={refresh}
            onToast={notify}
            onInspectNode={(id) => setRoute({ kind: "detail", nodeId: id })}
          />
        )}
      </main>

      {loginOpen ? (
        <div class="modal-bg" onClick={() => setLoginOpen(false)}>
          <form class="modal-card" onClick={(e) => e.stopPropagation()} onSubmit={doLogin}>
            <div class="sh"><span class="idx">#</span><h2>ADMIN AUTH</h2><div class="rule" /></div>
            <div class="field">
              <label>管理员密码</label>
              <input
                class="inp"
                type="password"
                autoFocus
                value={pw}
                onInput={(e) => setPw((e.target as HTMLInputElement).value)}
              />
            </div>
            {loginErr ? <div class="mono er" style={{ fontSize: "11px", marginBottom: "8px" }}>{loginErr}</div> : null}
            <div style={{ display: "flex", justifyContent: "flex-end", gap: "8px" }}>
              <button type="button" class="b" onClick={() => setLoginOpen(false)}>取消</button>
              <button type="submit" class="b pri">登录</button>
            </div>
          </form>
        </div>
      ) : null}

      {toast ? <div class="toast">&gt; {toast}</div> : null}
    </div>
  );
}
