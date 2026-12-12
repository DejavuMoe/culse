export type ThemeId = "light" | "dark";
export type SiteTheme = "auto" | ThemeId;
export type BillingMode = "both" | "outbound" | "max";
export type BillCycle = "month" | "quarter" | "halfyear" | "year" | "2year" | "3year" | "once";
export type Currency = "USD" | "CNY" | "EUR" | "GBP" | "JPY";
export type HistoryRange = "1h" | "24h" | "7d" | "30d" | "1y";

export interface SiteState {
  title: string;
  theme: SiteTheme;
  globe_open: boolean;
  sqlite_bytes?: number;
  offline_grace_sec?: number;
  traffic_warn_pct?: number;
  expiry_warn_days?: number;
  telegram_chat_id?: string;
  telegram_token_set?: boolean;
  webhook_url?: string;
  webhook_secret_set?: boolean;

  /* Admin-only */
  admin_username?: string;
  /** directory the hub keeps its database in; the MMDB lives here as geoip.mmdb */
  data_dir?: string;
  /** whether a region database is loaded: regions come from it and from nowhere else */
  mmdb_active?: boolean;
  /** the link the database was last downloaded from */
  mmdb_url?: string;
  mmdb_dl?: MmdbDownload;
  /** the outcome of the last test notification; it stays until the next test or a hub restart */
  alert_test?: AlertTest;
}

export interface AlertTest {
  state: "idle" | "running" | "ok" | "error";
  /** telegram_http_<status>, webhook_http_<status>, telegram_failed or webhook_failed */
  error?: string;
}

/** What a test notification may carry: a field left out or empty uses the saved value. */
export interface AlertChannels {
  telegram_bot_token?: string;
  telegram_chat_id?: string;
  webhook_url?: string;
  webhook_secret?: string;
}

export interface MmdbDownload {
  state: "idle" | "running" | "done" | "error";
  received: number;
  /** 0 when the server did not announce a length */
  total: number;
  error: string;
}

export interface PingTarget {
  id: number;
  name: string;
  host?: string;
  port?: number;
  interval_sec?: number;
  enabled?: boolean;
}

export interface NodePingSample {
  target_id: number;
  rtt_ms: number;
  ok: boolean;
  /** Recent periodic 1-minute buckets (oldest -> newest; -1 for timeout/loss); present on HTTP /api/state. */
  hist?: number[];
}

export interface NodeState {
  id: string;
  name: string;
  /** display order: higher first, names break ties */
  priority: number;
  /** resolved by the hub from the node's address; empty until it has been */
  region: string;
  region_name: string;
  lat?: number;
  lon?: number;
  online: boolean;
  /** unix seconds of the last report; only while offline, and only when the hub knows it */
  last_seen?: number;
  public_remark: string;
  cycle_mode: BillingMode;
  cycle_quota_gb: number;
  reset_day: number;
  cycle_used_bytes: number;
  /** this cycle's download and upload; cycle_used_bytes is made from them by cycle_mode */
  cycle_rx_bytes: number;
  cycle_tx_bytes: number;
  /** lifetime totals: they keep counting across cycle resets */
  total_rx_bytes: number;
  total_tx_bytes: number;
  /** omitted when the node is free / unpriced */
  price?: number;
  currency?: Currency;
  bill_cycle: BillCycle;
  /** YYYY-MM-DD, empty when the node never expires */
  expires_at: string;

  os_family?: string;
  os_full?: string;
  arch?: string;
  virt?: string;
  cores?: number;
  kernel?: string;

  cpu?: number;
  ram_pct?: number;
  ram_used_mb?: number;
  ram_total_mb?: number;
  swap_pct?: number;
  swap_used_mb?: number;
  swap_total_mb?: number;
  zram_pct?: number;
  zram_orig_mb?: number;
  zram_compr_mb?: number;
  zram_orig_bytes?: number;
  zram_compr_bytes?: number;
  zram_total_mb?: number;
  disk_pct?: number;
  disk_used_gb?: number;
  disk_total_gb?: number;
  rx_bps?: number;
  tx_bps?: number;
  load1?: number;
  load5?: number;
  load15?: number;
  tcp?: number;
  udp?: number;
  uptime?: number;
  pings: NodePingSample[];

  /* Admin-only fields (omitted by server in Guest JSON) */
  hidden?: boolean;
  ip4?: string;
  ip6?: string;
  private_remark?: string;
  /** e.g. "0.1.0"; empty until the agent has said hello */
  agent_version?: string;
  /** push expires_at forward by one payment cycle when it passes while the node is still reporting */
  auto_renew?: boolean;
}

export interface HubState {
  /** Admin-only; omitted by server in Guest JSON. */
  version?: string;
  is_admin: boolean;
  server_ts: number;
  site: SiteState;
  ping_targets: PingTarget[];
  nodes: NodeState[];
}

export interface HistoryMetricPoint {
  ts: number;
  cpu: number;
  mem: number;
  zram: number;
  swap: number;
  rx: number;
  tx: number;
  cpu_min?: number;
  cpu_max?: number;
  mem_min?: number;
  mem_max?: number;
  rx_max?: number;
  tx_max?: number;
}

export interface HistoryPingPoint {
  ts: number;
  target_id: number;
  /** omitted, with rtt_min and rtt_max, when no probe in the bucket answered (loss 100) */
  rtt_ms?: number;
  loss: number;
  rtt_min?: number;
  rtt_max?: number;
}

export interface NodeHistoryResponse {
  node_id: string;
  range: HistoryRange;
  /** the hub's clock (unix seconds) when it cut the window */
  now: number;
  fine: boolean;
  metrics: HistoryMetricPoint[];
  pings: HistoryPingPoint[];
}
