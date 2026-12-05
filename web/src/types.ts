export type ThemeId = "green" | "cyan" | "amber";
export type BillingMode = "both" | "outbound" | "max";
export type HistoryRange = "1h" | "24h" | "7d" | "30d" | "1y";

export interface SiteState {
  title: string;
  theme: ThemeId;
  globe_open: boolean;
  geoip_mode?: "mmdb" | "manual";
  mmdb_path?: string;
  mmdb_active?: boolean;
  sqlite_bytes?: number;
  offline_grace_sec?: number;
  traffic_warn_pct?: number;
  expiry_warn_days?: number;
  telegram_chat_id?: string;
  webhook_url?: string;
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
}

export interface NodeState {
  id: string;
  name: string;
  group: string;
  region: string;
  region_name: string;
  lat?: number;
  lon?: number;
  online: boolean;
  public_remark: string;
  cycle_mode: BillingMode;
  cycle_quota_gb: number;
  reset_day: number;
  cycle_used_bytes: number;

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
  geo_source?: string;
  ip?: string;
  price?: string;
  expires_at?: string;
  private_remark?: string;
}

export interface HubState {
  version: string;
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
  rtt_ms: number;
  loss: number;
  rtt_min?: number;
  rtt_max?: number;
}

export interface NodeHistoryResponse {
  node_id: string;
  range: HistoryRange;
  fine: boolean;
  metrics: HistoryMetricPoint[];
  pings: HistoryPingPoint[];
}
