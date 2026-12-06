import { useCallback, useEffect, useLayoutEffect, useRef, useState } from "preact/hooks";
import type { HubState, SiteTheme, ThemeId } from "./types";
import { api, connectLiveStream, type LiveSocketStatus } from "./api";
import {
  MODE_LABEL, applyTheme, effectiveMode, loadPref, nextMode, resolveTheme, savePref,
  storageDel, storageGet, storageSet, systemPrefersLight, type ThemePref
} from "./theme";
import { createTrail, recordState, resetTrail } from "./live";
import { follow, hrefOf, navigate, useRoute, type Route } from "./router";
import { BoardView } from "./components/BoardView";
import { DetailView } from "./components/DetailView";
import { LoginView } from "./components/LoginView";
import { Icon, Logo } from "./components/Icon";
import { useThumb } from "./components/ui";

const PROJECT_URL = "https://github.com/DejavuMoe/culse";
/** Remembered so a signed-in reload paints the admin header straight away instead of growing it later. */
const ADMIN_HINT = "culse.admin";
/** A dropped live socket is only worth mentioning once it has stayed down this long. */
const LAG_MS = 2500;

const MODE_ICON: Record<SiteTheme, "auto" | "sun" | "moon"> = { auto: "auto", light: "sun", dark: "moon" };

const NAV: Array<{ key: string; href: string; text: string }> = [
  { key: "board", href: "/", text: "概览" },
  { key: "nodes", href: "/admin/nodes", text: "节点" },
  { key: "alerts", href: "/admin/alerts", text: "告警" },
  { key: "settings", href: "/admin/settings", text: "设置" }
];

type HubBoot =
  | { kind: "booting"; adminHint: boolean; failed: boolean }
  | { kind: "ready"; hub: HubState };

type ConnPhase = "connecting" | "live" | "reconnecting" | "lagging";

type AdminModule = typeof import("./components/AdminView");
type AdminChunk =
  | { kind: "idle" }
  | { kind: "loading" }
  | { kind: "ready"; mod: AdminModule }
  | { kind: "failed" };

function Nav({ route }: { route: Route }) {
  const box = useRef<HTMLElement>(null);
  const cur = route.kind === "admin" ? route.tab : route.kind === "edit" || route.kind === "add" ? "nodes" : "board";
  const live = useThumb(box, '[aria-current="page"]', cur);
  return (
    <nav ref={box} class={`seg nav${live ? " live" : ""}`} aria-label="管理">
      <i class="seg-th" aria-hidden="true" />
      {NAV.map((n) => (
        <a key={n.key} href={n.href} aria-current={cur === n.key ? "page" : undefined} onClick={follow}>{n.text}</a>
      ))}
    </nav>
  );
}

export function App() {
  const { route, isPop } = useRoute();
  const path = hrefOf(route);
  const [boot, setBoot] = useState<HubBoot>(() => ({
    kind: "booting",
    adminHint: storageGet(ADMIN_HINT) === "1",
    failed: false
  }));
  const [conn, setConn] = useState<ConnPhase>("connecting");
  const [session, setSession] = useState(0);
  const [signingOut, setSigningOut] = useState(false);
  const [adminChunk, setAdminChunk] = useState<AdminChunk>({ kind: "idle" });
  const [adminTry, setAdminTry] = useState(0);
  const [pref, setPref] = useState<ThemePref>(loadPref);
  const [sysLight, setSysLight] = useState(systemPrefersLight);

  const trail = useRef(createTrail()).current;
  const reqGen = useRef(0);
  const fetchAc = useRef<AbortController | null>(null);
  const skipNextFetch = useRef(false);
  const prevAdmin = useRef(false);

  const accept = useCallback((st: HubState) => {
    // Drop hidden nodes from client trail immediately when leaving an admin session.
    if (prevAdmin.current && !st.is_admin) resetTrail(trail);
    prevAdmin.current = st.is_admin;
    recordState(trail, st);
    setBoot({ kind: "ready", hub: st });
  }, [trail]);

  const refresh = useCallback(async () => {
    const gen = ++reqGen.current;
    fetchAc.current?.abort();
    const ac = new AbortController();
    fetchAc.current = ac;
    try {
      const st = await api.getState(ac.signal);
      if (gen === reqGen.current) accept(st);
    } catch (err) {
      if (err instanceof DOMException && err.name === "AbortError") return;
      if (gen === reqGen.current) {
        setBoot((cur) => (cur.kind === "booting" ? { ...cur, failed: true } : cur));
      }
    }
  }, [accept]);

  // The live socket carries whatever the session cookie allowed when it opened, so signing in or out replaces it.
  useEffect(() => {
    if (skipNextFetch.current) {
      skipNextFetch.current = false;
    } else {
      void refresh();
    }
    const onWsStatus = (st: LiveSocketStatus) => {
      if (st === "open") setConn("live");
      else if (st === "connecting") setConn((c) => (c === "lagging" ? "lagging" : "connecting"));
      else setConn((c) => (c === "lagging" ? "lagging" : "reconnecting"));
    };
    const disconnect = connectLiveStream(accept, onWsStatus);
    return () => {
      disconnect();
      fetchAc.current?.abort();
    };
  }, [session, accept, refresh]);

  useEffect(() => {
    if (conn === "live" || conn === "lagging") return;
    const t = window.setTimeout(() => setConn("lagging"), LAG_MS);
    return () => clearTimeout(t);
  }, [conn]);

  useEffect(() => {
    if (typeof window.matchMedia !== "function") return;
    const mq = window.matchMedia("(prefers-color-scheme: light)");
    const on = () => setSysLight(mq.matches);
    mq.addEventListener("change", on);
    return () => mq.removeEventListener("change", on);
  }, []);

  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      const el = document.activeElement as HTMLElement | null;
      if (e.key !== "/" || el?.tagName === "INPUT" || el?.tagName === "TEXTAREA") return;
      const box = document.getElementById("culse-search");
      if (box) { e.preventDefault(); box.focus(); }
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, []);

  const hub = boot.kind === "ready" ? boot.hub : null;
  const isAdmin = boot.kind === "ready" ? boot.hub.is_admin : boot.adminHint;
  const adminRoute = route.kind === "admin" || route.kind === "edit" || route.kind === "add";

  useEffect(() => {
    if (hub?.site.title) document.title = hub.site.title;
  }, [hub?.site.title]);

  // Preserve scroll position on browser back/forward; reset to top on forward clicks.
  useEffect(() => {
    if (!isPop) window.scrollTo(0, 0);
  }, [path, isPop]);

  useEffect(() => {
    if (!hub) return;
    if (hub.is_admin) storageSet(ADMIN_HINT, "1");
    else storageDel(ADMIN_HINT);
    if (adminRoute && !hub.is_admin) navigate("/login", true);
    else if (route.kind === "login" && hub.is_admin) navigate("/admin/nodes", true);
  }, [hub?.is_admin, adminRoute, route.kind]);

  // Lazy-load AdminView only when an authenticated admin opens a back-office route.
  useEffect(() => {
    if (!hub?.is_admin || !adminRoute || adminChunk.kind === "ready") return;
    let alive = true;
    setAdminChunk({ kind: "loading" });
    import("./components/AdminView")
      .then((mod) => { if (alive) setAdminChunk({ kind: "ready", mod }); })
      .catch(() => { if (alive) setAdminChunk({ kind: "failed" }); });
    return () => { alive = false; };
  }, [hub?.is_admin, adminRoute, adminTry]);

  const mode = effectiveMode(pref, hub?.site.theme);
  const theme: ThemeId = hub || pref !== "site"
    ? resolveTheme(mode, sysLight)
    : ((document.documentElement.dataset.theme as ThemeId | undefined) || "dark");

  // Layout effect so canvas/uPlot children read the new tokens in their passive effects.
  useLayoutEffect(() => {
    if (hub || pref !== "site") applyTheme(theme);
  }, [theme, !!hub, pref]);

  const cycleTheme = () => {
    const next = nextMode(mode);
    setPref(next);
    savePref(next);
  };

  const signIn = async (username: string, password: string) => {
    await api.login(username, password);
    const gen = ++reqGen.current;
    fetchAc.current?.abort();
    const st = await api.getState();
    if (gen === reqGen.current) accept(st);
    skipNextFetch.current = true;
    setSession((n) => n + 1);
    navigate("/admin/nodes", true);
  };

  const signOut = async () => {
    if (signingOut) return;
    setSigningOut(true);
    try {
      await api.logout().catch(() => {});
      resetTrail(trail);
      const gen = ++reqGen.current;
      fetchAc.current?.abort();
      const st = await api.getState().catch(() => null);
      if (st && gen === reqGen.current) {
        accept(st);
        skipNextFetch.current = true;
      }
      setSession((n) => n + 1);
      navigate("/");
    } finally {
      setSigningOut(false);
    }
  };

  const lagging = conn === "lagging";

  let page = null;
  if (hub) {
    if (route.kind === "board") page = <BoardView hub={hub} theme={theme} trail={trail} />;
    else if (route.kind === "detail") page = <DetailView hub={hub} theme={theme} trail={trail} nodeId={route.nodeId} />;
    else if (route.kind === "login") page = hub.is_admin ? <div class="ph" /> : <LoginView onSignIn={signIn} />;
    else if (!hub.is_admin) page = <div class="ph" />;
    else if (adminChunk.kind === "ready") page = <adminChunk.mod.AdminView hub={hub} route={route} wsLive={conn === "live"} onRefresh={refresh} />;
    else if (adminChunk.kind === "failed") {
      page = (
        <div class="empty">
          <p>管理界面加载失败</p>
          <button type="button" class="btn sm" onClick={() => setAdminTry((n) => n + 1)}>重试</button>
        </div>
      );
    } else {
      page = <div class="ph" />;
    }
  }

  return (
    <div class="wrap">
      <header class="hd">
        <a class="brand" href="/" onClick={follow}>
          <Logo live={!lagging} />
          <span class="brand-t">{hub?.site.title || "culse"}</span>
        </a>

        <div class="hd-r">
          {isAdmin ? <Nav route={route} /> : null}
          <button type="button" class="btn ghost sq" data-tip={`配色：${MODE_LABEL[mode]}`} aria-label={`配色：${MODE_LABEL[mode]}，点击切换`} onClick={cycleTheme}>
            <Icon name={MODE_ICON[mode]} size={16} />
          </button>
          {isAdmin ? (
            <button type="button" class="btn ghost" disabled={signingOut} onClick={signOut}><Icon name="logout" size={15} />退出</button>
          ) : (
            <a class="btn ghost" href="/login" aria-current={route.kind === "login" ? "page" : undefined} onClick={follow}>
              <Icon name="login" size={15} />登录
            </a>
          )}
        </div>
      </header>

      <main>
        {boot.kind === "ready" ? (
          <div class="pg" key={path}>{page}</div>
        ) : (
          <div class="empty wait">
            {boot.failed ? (
              <>
                <p>无法连接到 Hub，正在重试</p>
                <button type="button" class="btn sm" onClick={() => void refresh()}>立即重试</button>
              </>
            ) : "正在连接 Hub"}
          </div>
        )}
      </main>

      <footer class="foot">
        <span class="pw">
          <span>Powered by</span>
          <a href={PROJECT_URL} target="_blank" rel="noreferrer"><Logo size={14} /><span>culse</span></a>
          {adminRoute && hub?.is_admin && hub.version ? <span>v{hub.version}</span> : null}
        </span>
        <span class="lag" role="status" aria-live="polite">
          {lagging ? <><i />连接中断，正在重连</> : null}
        </span>
      </footer>
    </div>
  );
}
