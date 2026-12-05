# culse Architecture Specification

## 1. System Topology

`culse` is a single-Hub, multi-Agent monitoring probe built in C11 from one repository as two standalone binaries:

- `culse-hub`: plain HTTP server (TLS/WSS terminated by Nginx/Caddy/Cloudflare), embedded gzipped frontend assets, in-memory `culse.ini` config, SQLite 366-day tiered time-series store, optional `libmaxminddb` GeoIP lookup, and outbound HTTPS alerting (`mbedTLS`) for Telegram Bot and Webhook.
- `culse-agent`: minimal Linux collector with outbound `wss://`/`ws://` binary WebSocket reporting (`mbedTLS`), direct kernel reads (`/proc`, `/sys`, `statvfs`, `NETLINK_INET_DIAG`), and non-blocking TCPing.

## 2. C11 Dependency & Static Build Contract

All dependencies must be permissive (MIT / Apache-2.0 / BSD / CC0 / Public Domain) and statically linkable with `musl` on Alpine Linux (`amd64` / `arm64`):

- **Networking**: Linux `epoll` + bounded HTTP/1.1 & RFC 6455 WebSocket implementation (`CULSE_MAX_FRAME_BYTES = 65536`).
- **TLS (outbound)**: `mbedTLS 3.x` for `culse-agent` WSS and `culse-hub` Telegram/Webhook HTTPS.
- **Wire Protocol (Agent ↔ Hub)**: WebSocket binary frames (`opcode = 0x2`) with a versioned compact binary codec (`src/common/wire.c`). `culse-agent` does not link a JSON parser.
- **JSON (Hub only)**: vendored `yyjson` (MIT), bounded to 64 KB payloads and max depth 16.
- **Cryptography**: vendored `monocypher` (CC0/BSD-2) for BLAKE2b token hashing, constant-time equality, and Argon2id admin password hashing.
- **Storage (Hub only)**: SQLite3 WAL mode, single write thread, 60-second batched commits, `WITHOUT ROWID` composite primary keys `(node_id, ts)`.
- **GeoIP (Hub optional)**: `libmaxminddb` (`mmap` zero-copy lookup) with manual node region override taking precedence and an embedded 249-country ISO centroid table.

## 3. Protocol Summary

- Endpoint: `GET /ws/agent`
- Headers:
  - `User-Agent: culse/<version>`
  - `Authorization: Bearer <node_token>` (never in URL query)
- Keepalive & Reconnect: 25s WebSocket Ping (Cloudflare idle-timeout safe), exponential backoff with jitter (`1s` to `60s`).
- Message Types (Binary Frame `0x2`):
  - `0x01 HELLO` (Agent → Hub): agent version, OS/kernel/arch/virt, cores, memory totals, `boot_id`.
  - `0x02 METRICS` (Agent → Hub, 2–3s): CPU, RAM, SWAP, ZRAM (`orig_data_size`, `compr_data_size`, `mem_used_total`), Disk, Load, Net rx/tx rates & monotonic counters, TCP/UDP counts, uptime.
  - `0x03 PING_RESULT` (Agent → Hub): per-target RTT and loss.
  - `0x81 ACK` (Hub → Agent): session ack and heartbeat interval.
  - `0x82 PING_CONFIG` (Hub → Agent): read-only TCPing target list (max 8 targets).

## 4. Storage & Config Split

- **Configuration (`culse.ini` + `0600` `secrets.ini`)**: site title, theme (`green` | `cyan` | `amber`), default globe state, GeoIP mode/path, node definitions (group, region, billing cycle/price/expiry, traffic quota/reset day/mode, hidden flag, public/private remarks), TCPing targets, and alert rules. Loaded into memory; admin updates write atomically (temp + `fsync` + `rename`) and hot-reload.
- **SQLite Time-Series (`culse.db`)**:
  - `metrics_1m`: 7 days
  - `metrics_10m`: 30 days (`avg`, `min`, `max`)
  - `metrics_1h`: 366 days (`avg`, `min`, `max`, `sample_count`)
  - `ping_1m` (7d) & `ping_1h` (366d)
  - `traffic_ledger`: independent per-cycle accounting supporting bidirectional (`rx+tx`), outbound (`tx`), and max (`max(rx,tx)`) billing modes, resilient across reboots via `boot_id` and active interface hashes.

## 5. Guest vs Admin Projection

- **Guest (unauthenticated)**: public nodes only (omits `hidden=true`), 1% integer CPU/RAM/SWAP/ZRAM (with capacity & ZRAM ratio), Disk, Load, TCP/UDP counts, Uptime, OS/arch/virt, live rx/tx, cycle traffic quota/usage/mode, TCPing RTT/loss, public remark, and `24h / 7d / 30d` charts.
- **Admin (authenticated)**: all nodes including hidden, real IP & hostname, billing price/expiry details, private remarks, `1h / 24h / 7d / 30d / 1y` charts with `min/max` spike envelopes, and unified admin management views.

## 6. Frontend & Deployment

- **Frontend (`web/`)**: Preact + TypeScript + scoped CSS design tokens (3 pure dark retro-precision themes) + micro WebGL dotted globe with offscreen Canvas 2D fallback + lazy-loaded `uPlot` detail charts, gzipped into `src/hub/embed_assets.c`.
- **Deployment (`packaging/`)**: POSIX `sh` installer supporting Debian (`systemd` with strict sandboxing, no `DynamicUser`) and Alpine (`OpenRC` `supervise-daemon` / `start-stop-daemon`), running under a dedicated non-root `culse` user.
