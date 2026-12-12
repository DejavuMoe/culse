import type { AlertChannels, HistoryRange, HubState, NodeHistoryResponse } from "./types";

export class ApiError extends Error {
  readonly status: number;
  readonly code: string;
  constructor(status: number, code: string) {
    super(code);
    this.status = status;
    this.code = code;
  }
}

/** A JSON request. Headers the caller passes are added to, never instead of, the JSON content type. */
export async function jsonReq<T>(url: string, init?: RequestInit): Promise<T> {
  const headers = new Headers(init?.headers);
  if (!headers.has("Content-Type")) headers.set("Content-Type", "application/json");
  const res = await fetch(url, { credentials: "same-origin", ...init, headers });
  if (!res.ok) {
    let code = `HTTP ${res.status}`;
    try {
      const err = (await res.json()) as { error?: string };
      if (err.error) code = err.error;
    } catch {
      /* ignore */
    }
    throw new ApiError(res.status, code);
  }
  return (await res.json()) as T;
}

export const api = {
  getState: (signal?: AbortSignal) => jsonReq<HubState>("/api/state", { signal }),
  getHistory: (nodeId: string, range: HistoryRange, signal?: AbortSignal) =>
    jsonReq<NodeHistoryResponse>(`/api/nodes/${encodeURIComponent(nodeId)}/history?range=${range}`, { signal }),
  login: (username: string, password: string) =>
    jsonReq<{ ok: boolean }>("/api/login", { method: "POST", body: JSON.stringify({ username, password }) }),
  logout: () => jsonReq<{ ok: boolean }>("/api/logout", { method: "POST", body: "{}" }),
  upsertNode: (payload: Record<string, unknown>) =>
    jsonReq<{ ok: boolean; id: string; token?: string }>("/api/admin/nodes", {
      method: "POST",
      body: JSON.stringify(payload)
    }),
  /** Overwrites the current cycle's and the lifetime download/upload totals, in bytes. */
  correctTraffic: (id: string, v: { rx: number; tx: number; totalRx: number; totalTx: number }) =>
    jsonReq<{ ok: boolean }>(`/api/admin/nodes/${encodeURIComponent(id)}/traffic`, {
      method: "POST",
      body: JSON.stringify({
        rx_bytes: Math.round(v.rx),
        tx_bytes: Math.round(v.tx),
        total_rx_bytes: Math.round(v.totalRx),
        total_tx_bytes: Math.round(v.totalTx)
      })
    }),
  /** Starts a background download of an MMDB into the hub's data directory; progress arrives in site.mmdb_dl. */
  downloadMmdb: (url: string) =>
    jsonReq<{ ok: boolean }>("/api/admin/geoip/download", { method: "POST", body: JSON.stringify({ url }) }),
  /** Replaces a node's token: the old one stops working at once and the node's agent is disconnected. */
  reissueToken: (id: string) =>
    jsonReq<{ ok: boolean; token: string }>(`/api/admin/nodes/${encodeURIComponent(id)}/token`, { method: "POST", body: "{}" }),
  deleteNode: (id: string) =>
    jsonReq<{ ok: boolean }>(`/api/admin/nodes/${encodeURIComponent(id)}`, { method: "DELETE" }),
  savePings: (targets: Array<Record<string, unknown>>) =>
    jsonReq<{ ok: boolean }>("/api/admin/pings", {
      method: "POST",
      body: JSON.stringify({ targets })
    }),
  saveSettings: (payload: Record<string, unknown>) =>
    jsonReq<{ ok: boolean }>("/api/admin/settings", {
      method: "POST",
      body: JSON.stringify(payload)
    }),
  /** Starts a test notification with the given channel values (empty or absent ones use the saved ones); the outcome arrives in site.alert_test. */
  testAlert: (channels: AlertChannels) =>
    jsonReq<{ ok: boolean }>("/api/admin/alerts/test", { method: "POST", body: JSON.stringify(channels) })
};

export type LiveSocketStatus = "connecting" | "open" | "reconnecting";

type LiveConnState =
  | { kind: "connecting"; ws: WebSocket; attempt: number }
  | { kind: "open"; ws: WebSocket }
  | { kind: "backoff"; attempt: number; timerId: number }
  | { kind: "closed" };

const BASE_BACKOFF_MS = 1000;
const MAX_BACKOFF_MS = 15000;

function retryDelay(attempt: number): number {
  const exp = Math.min(MAX_BACKOFF_MS, BASE_BACKOFF_MS * 2 ** Math.min(attempt, 4));
  const jitter = 0.8 + Math.random() * 0.4;
  return Math.round(exp * jitter);
}

export function connectLiveStream(
  onState: (st: HubState) => void,
  onStatus: (status: LiveSocketStatus) => void
): () => void {
  let state: LiveConnState = { kind: "closed" };

  const isCurrent = (ws: WebSocket) =>
    (state.kind === "connecting" || state.kind === "open") && state.ws === ws;

  const open = (attempt: number) => {
    const proto = location.protocol === "https:" ? "wss:" : "ws:";
    const ws = new WebSocket(`${proto}//${location.host}/ws/live`);
    state = { kind: "connecting", ws, attempt };
    onStatus(attempt === 0 ? "connecting" : "reconnecting");

    ws.onopen = () => {
      if (!isCurrent(ws)) { ws.close(); return; }
      state = { kind: "open", ws };
      onStatus("open");
    };
    ws.onmessage = (ev) => {
      if (!isCurrent(ws)) return;
      try {
        const data = JSON.parse(String(ev.data)) as HubState;
        onState(data);
      } catch {
        /* ignore malformed */
      }
    };
    ws.onclose = () => {
      if (!isCurrent(ws)) return;
      const nextAttempt = state.kind === "connecting" ? state.attempt + 1 : 1;
      onStatus("reconnecting");
      const timerId = window.setTimeout(() => {
        if (state.kind === "backoff" && state.timerId === timerId) open(nextAttempt);
      }, retryDelay(nextAttempt - 1));
      state = { kind: "backoff", attempt: nextAttempt, timerId };
    };
    ws.onerror = () => {
      if (isCurrent(ws)) ws.close();
    };
  };

  // Wake immediately from backoff when the network or tab returns.
  const wake = () => {
    if (document.hidden || state.kind !== "backoff") return;
    clearTimeout(state.timerId);
    open(1);
  };

  window.addEventListener("online", wake);
  document.addEventListener("visibilitychange", wake);
  open(0);

  return () => {
    const prev = state;
    state = { kind: "closed" };
    window.removeEventListener("online", wake);
    document.removeEventListener("visibilitychange", wake);
    if (prev.kind === "backoff") clearTimeout(prev.timerId);
    else if (prev.kind === "connecting" || prev.kind === "open") prev.ws.close();
  };
}
