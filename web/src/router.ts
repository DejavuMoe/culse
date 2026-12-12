import { useEffect, useMemo, useState } from "preact/hooks";
import { holdLeave } from "./guard";

type AdminTab = "nodes" | "alerts" | "settings";

/** Every screen has a URL, so back/forward, reload and a pasted link all land on the same screen. */
export type Route =
  | { kind: "board" }
  | { kind: "detail"; nodeId: string }
  | { kind: "login" }
  | { kind: "admin"; tab: AdminTab }
  | { kind: "edit"; nodeId: string }
  | { kind: "add" };

function parseRoute(pathname: string): Route {
  const seg = pathname.split("/").filter(Boolean).map((s) => {
    try { return decodeURIComponent(s); } catch { return s; }
  });
  if (seg[0] === "node" && seg[1]) return { kind: "detail", nodeId: seg[1] };
  if (seg[0] === "login") return { kind: "login" };
  if (seg[0] === "admin") {
    if (seg[1] === "add") return { kind: "add" };
    if (seg[1] === "nodes" && seg[2]) return { kind: "edit", nodeId: seg[2] };
    if (seg[1] === "alerts" || seg[1] === "settings") return { kind: "admin", tab: seg[1] };
    return { kind: "admin", tab: "nodes" };
  }
  return { kind: "board" };
}

export function hrefOf(r: Route): string {
  switch (r.kind) {
    case "detail": return `/node/${encodeURIComponent(r.nodeId)}`;
    case "login": return "/login";
    case "admin": return `/admin/${r.tab}`;
    case "edit": return `/admin/nodes/${encodeURIComponent(r.nodeId)}`;
    case "add": return "/admin/add";
    default: return "/";
  }
}

const CHANGE = "culse:route";

/**
 * Goes to a route. A page with unsaved work may keep a navigation back (see guard.ts); programmatic
 * redirects (`replace`) are never held.
 */
export function navigate(to: Route | string, replace = false): void {
  const url = typeof to === "string" ? to : hrefOf(to);
  if (url === location.pathname && location.search === "") return;
  const go = () => {
    if (replace) history.replaceState(null, "", url);
    else history.pushState(null, "", url);
    window.dispatchEvent(new Event(CHANGE));
  };
  if (!replace && holdLeave(go)) return;
  go();
}

export function useRoute(): { route: Route; isPop: boolean } {
  const [nav, setNav] = useState<{ path: string; isPop: boolean }>({ path: location.pathname, isPop: false });
  useEffect(() => {
    const onPop = () => setNav({ path: location.pathname, isPop: true });
    const onNav = () => setNav({ path: location.pathname, isPop: false });
    window.addEventListener("popstate", onPop);
    window.addEventListener(CHANGE, onNav);
    return () => {
      window.removeEventListener("popstate", onPop);
      window.removeEventListener(CHANGE, onNav);
    };
  }, []);
  const route = useMemo(() => parseRoute(nav.path), [nav.path]);
  return { route, isPop: nav.isPop };
}

/** onClick for an in-app <a href>: plain left clicks route in place, everything else stays native. */
export function follow(e: MouseEvent): void {
  if (e.defaultPrevented || e.button !== 0 || e.metaKey || e.ctrlKey || e.shiftKey || e.altKey) return;
  const a = (e.currentTarget as HTMLElement).closest("a");
  const url = a?.getAttribute("href");
  if (!url || !url.startsWith("/")) return;
  e.preventDefault();
  navigate(url);
}
