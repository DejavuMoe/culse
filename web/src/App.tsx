import { useEffect, useLayoutEffect, useRef, useState } from "preact/hooks";
import type { HubState, SiteTheme, ThemeId } from "./types";
import { api, connectLiveStream } from "./api";
import { MODE_LABEL, applyTheme, effectiveMode, loadPref, nextMode, resolveTheme, savePref, systemPrefersLight, type ThemePref } from "./theme";
import { createTrail, recordState } from "./live";
import { follow, hrefOf, navigate, useRoute, type Route } from "./router";
import { BoardView } from "./components/BoardView";
import { DetailView } from "./components/DetailView";
import { AdminView } from "./components/AdminView";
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

function Nav({ route }: { route: Route }) {
  const box = useRef<HTMLElement>(null);
  const live = useThumb(box, '[aria-current="page"]');
  const cur = route.kind === "admin" ? route.tab : route.kind === "edit" || route.kind === "add" ? "nodes" : "board";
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
  const route = useRoute();
  const path = hrefOf(route);
  const [hub, setHub] = useState<HubState | null>(null);
  const [wsOk, setWsOk] = useState(false);
  const [lagging, setLagging] = useState(false);
  const [session, setSession] = useState(0);
  const [pref, setPref] = useState<ThemePref>(loadPref);
  const [sysLight, setSysLight] = useState(systemPrefersLight);
  const trail = useRef(createTrail()).current;

  const accept = (st: HubState) => {
    recordState(trail, st);
    setHub(st);
  };
  const refresh = () => api.getState().then(accept).catch(() => {});

  // The live socket carries whatever the session cookie allowed when it opened, so signing in or out replaces it.
  useEffect(() => {
    refresh();
    return connectLiveStream(accept, setWsOk);
  }, [session]);

  useEffect(() => {
    if (wsOk) { setLagging(false); return; }
    const t = window.setTimeout(() => setLagging(true), LAG_MS);
    return () => clearTimeout(t);
  }, [wsOk]);

  useEffect(() => {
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

  useEffect(() => {
    if (hub?.site.title) document.title = hub.site.title;
  }, [hub?.site.title]);

  useEffect(() => { window.scrollTo(0, 0); }, [path]);

  const isAdmin = hub ? hub.is_admin : localStorage.getItem(ADMIN_HINT) === "1";
  const adminRoute = route.kind === "admin" || route.kind === "edit" || route.kind === "add";

  useEffect(() => {
    if (!hub) return;
    if (hub.is_admin) localStorage.setItem(ADMIN_HINT, "1");
    else localStorage.removeItem(ADMIN_HINT);
    if (adminRoute && !hub.is_admin) navigate("/login", true);
    else if (route.kind === "login" && hub.is_admin) navigate("/admin/nodes", true);
  }, [hub?.is_admin, path]);

  const mode = effectiveMode(pref, hub?.site.theme);
  const theme: ThemeId = hub
    ? resolveTheme(mode, sysLight)
    : ((document.documentElement.dataset.theme as ThemeId | undefined) || "dark");

  // Layout effect so canvas/uPlot children read the new tokens in their passive effects.
  useLayoutEffect(() => {
    if (hub) applyTheme(theme);
  }, [theme, !!hub]);

  const cycleTheme = () => {
    const next = nextMode(mode);
    setPref(next);
    savePref(next);
  };

  const signIn = async (username: string, password: string) => {
    await api.login(username, password);
    accept(await api.getState());
    setSession((n) => n + 1);
    navigate("/admin/nodes", true);
  };
  const signOut = async () => {
    await api.logout().catch(() => {});
    await refresh();
    setSession((n) => n + 1);
    navigate("/");
  };

  let page = null;
  if (hub) {
    if (route.kind === "board") page = <BoardView hub={hub} theme={theme} trail={trail} />;
    else if (route.kind === "detail") page = <DetailView hub={hub} theme={theme} trail={trail} nodeId={route.nodeId} />;
    else if (route.kind === "login") page = hub.is_admin ? null : <LoginView onSignIn={signIn} />;
    else page = hub.is_admin ? <AdminView hub={hub} route={route} onRefresh={refresh} /> : null;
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
          <button class="btn ghost sq" data-tip={`配色：${MODE_LABEL[mode]}`} aria-label={`配色：${MODE_LABEL[mode]}，点击切换`} onClick={cycleTheme}>
            <Icon name={MODE_ICON[mode]} size={16} />
          </button>
          {isAdmin ? (
            <button class="btn ghost" onClick={signOut}><Icon name="logout" size={15} />退出</button>
          ) : (
            <a class="btn ghost" href="/login" aria-current={route.kind === "login" ? "page" : undefined} onClick={follow}>
              <Icon name="login" size={15} />登录
            </a>
          )}
        </div>
      </header>

      <main>
        {hub ? <div class="pg" key={path}>{page}</div> : <div class="empty wait">正在连接 Hub</div>}
      </main>

      <footer class="foot">
        <span class="pw">
          <span>Powered by</span>
          <a href={PROJECT_URL} target="_blank" rel="noreferrer"><Logo size={14} /><span>culse</span></a>
          <span>v{hub?.version || "0.1.0"}</span>
        </span>
        {lagging ? <span class="lag" role="status"><i />连接中断，正在重连</span> : null}
      </footer>
    </div>
  );
}
