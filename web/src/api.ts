import type { HistoryRange, HubState, NodeHistoryResponse } from "./types";

async function jsonReq<T>(url: string, init?: RequestInit): Promise<T> {
  const res = await fetch(url, {
    credentials: "same-origin",
    headers: { "Content-Type": "application/json", ...(init?.headers || {}) },
    ...init
  });
  if (!res.ok) {
    let msg = `HTTP ${res.status}`;
    try {
      const err = (await res.json()) as { error?: string };
      if (err.error) msg = err.error;
    } catch {
      /* ignore */
    }
    throw new Error(msg);
  }
  return (await res.json()) as T;
}

export const api = {
  getState: () => jsonReq<HubState>("/api/state"),
  getHistory: (nodeId: string, range: HistoryRange) =>
    jsonReq<NodeHistoryResponse>(`/api/nodes/${encodeURIComponent(nodeId)}/history?range=${range}`),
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
  testAlert: () =>
    jsonReq<{ ok: boolean }>("/api/admin/alerts/test", { method: "POST", body: "{}" })
};

export function connectLiveStream(
  onState: (st: HubState) => void,
  onStatus: (connected: boolean) => void
): () => void {
  let closed = false;
  let ws: WebSocket | null = null;
  let backoff = 1000;
  let timer: number | null = null;

  const open = () => {
    if (closed) return;
    const proto = location.protocol === "https:" ? "wss:" : "ws:";
    ws = new WebSocket(`${proto}//${location.host}/ws/live`);
    ws.onopen = () => {
      backoff = 1000;
      onStatus(true);
    };
    ws.onmessage = (ev) => {
      try {
        const data = JSON.parse(String(ev.data)) as HubState;
        onState(data);
      } catch {
        /* ignore malformed */
      }
    };
    ws.onclose = () => {
      if (closed) return; // replaced on purpose (login/logout): the next socket reports its own status
      onStatus(false);
      timer = window.setTimeout(() => {
        backoff = Math.min(backoff * 2, 15000);
        open();
      }, backoff);
    };
    ws.onerror = () => {
      ws?.close();
    };
  };

  open();
  return () => {
    closed = true;
    if (timer !== null) clearTimeout(timer);
    ws?.close();
  };
}
