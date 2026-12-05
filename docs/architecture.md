# culse Architecture Specification

## 1. System Topology

`culse` is a single-Hub, multi-Agent monitoring probe built in C11 from one repository as two standalone binaries:

- `culse-hub`: plain HTTP server (TLS/WSS terminated by Nginx/Caddy/Cloudflare), embedded gzipped frontend assets, a four-key install-time `culse.ini`, one SQLite database for configuration and the 366-day tiered time-series store, optional `libmaxminddb` GeoIP lookup, and outbound HTTPS alerting (`mbedTLS`) for Telegram Bot and Webhook.
- `culse-agent`: minimal Linux collector with outbound `wss://`/`ws://` binary WebSocket reporting (`mbedTLS`), direct kernel reads (`/proc`, `/sys`, `statvfs`, `NETLINK_INET_DIAG`), and non-blocking TCPing.

## 2. C11 Dependency & Static Build Contract

All dependencies must be permissive (MIT / Apache-2.0 / BSD / CC0 / Public Domain) and statically linkable with `musl` on Alpine Linux (`amd64` / `arm64`):

- **Networking**: Linux `epoll` + bounded HTTP/1.1 & RFC 6455 WebSocket implementation (`CULSE_MAX_FRAME_BYTES = 65536` inbound; `CULSE_MAX_LIVE_FRAME_BYTES = 524288` outbound `/ws/live` snapshots).
- **TLS (outbound)**: `mbedTLS 3.x` for `culse-agent` WSS and `culse-hub` Telegram/Webhook HTTPS and the admin-requested `.mmdb` download.
- **Wire Protocol (Agent ↔ Hub)**: WebSocket binary frames (`opcode = 0x2`) with a versioned compact binary codec (`src/common/wire.c`). `culse-agent` does not link a JSON parser.
- **JSON (Hub only)**: vendored `yyjson` (MIT), bounded to 64 KB payloads and max depth 16.
- **Cryptography**: vendored `monocypher` (CC0/BSD-2) for BLAKE2b token hashing, constant-time equality, and Argon2id admin password hashing.
- **Admin login**: `POST /api/login` with `{"username","password"}`. The username (1–32 of `[A-Za-z0-9_.-]`, `admin_user` in the secrets file, `admin` when the key is absent, `CULSE_ADMIN_USER` at first start) is compared in constant time over a fixed 32-byte block and the Argon2id check always runs, so a wrong username and a wrong password cost the same, both answer `401 {"error":"invalid_credentials"}`, and both count toward the per-IP limit (5 failures a minute, then `429` for 15 minutes). When the socket peer is loopback (behind Nginx/Caddy), the Hub resolves the real client IP from `X-Real-IP` or the rightmost valid address in `X-Forwarded-For` and sets `; Secure` on the session cookie when `X-Forwarded-Proto: https`. `POST /api/admin/settings` takes `admin_username`, `new_password`, `telegram_bot_token` and `webhook_secret`.
- **Storage (Hub only)**: SQLite3 WAL mode, single write thread. Telemetry is committed in 60-second batches into `WITHOUT ROWID` tables keyed `(node_id, ts)`; a configuration change is its own immediate, synced transaction.
- **GeoIP (Hub optional)**: `libmaxminddb` (`mmap` zero-copy lookup) is the only source of a node's region; there is no manual override. The database is read from one fixed path, `<data_dir>/geoip.mmdb`, where the admin's download puts it (section 4) or where it may be placed by hand. An embedded ISO country table supplies the label and a centroid when the database has no coordinates.

## 3. Protocol Summary

- Endpoint: `GET /ws/agent` (plus authenticated `GET /api/agent/ip` egress-IP echo used over forced `AF_INET` when a 1:1 NAT host only holds a private local IPv4)
- Headers:
  - `User-Agent: culse/<version>`
  - `Authorization: Bearer <node_token>` (never in URL query)
- Keepalive & Reconnect: 25s WebSocket Ping (Cloudflare idle-timeout safe), exponential backoff with jitter (`1s` to `60s`).
- Message Types (Binary Frame `0x2`):
  - `0x01 HELLO` (Agent → Hub): agent version (shown to the admin as `agent_version`), OS/kernel/arch/virt, cores, memory totals, `boot_id`, and the node's outbound IPv4/IPv6 source addresses (found with a UDP `connect()` + `getsockname()` route lookup; no packet is sent; if the local IPv4 is non-public, the agent optionally probes its own Hub's `GET /api/agent/ip` over `AF_INET` with zero external API calls). The Hub prefers a public socket/proxy peer address per family (`CF-Connecting-IP`, `X-Real-IP`, `X-Forwarded-For` from loopback proxies on authenticated agent routes) and falls back to the reported one; loopback is never shown. Wire version 2.
  - `0x02 METRICS` (Agent → Hub, 2–3s): CPU, RAM, SWAP, ZRAM (`orig_data_size`, `compr_data_size`, `mem_used_total`), Disk, Load, Net rx/tx rates & monotonic counters, TCP/UDP counts, uptime.
  - `0x03 PING_RESULT` (Agent → Hub): per-target RTT and loss.
  - `0x81 ACK` (Hub → Agent): session ack and heartbeat interval.
  - `0x82 PING_CONFIG` (Hub → Agent): read-only TCPing target list (max 8 targets).

## 4. Storage & Config Split

Three places, each with one job:

- **`culse.ini` (install-time, read-only)**: what the Hub must know before it can open anything. Read once at start and never written.

  | Key (`[hub]`) | Default | |
  | --- | --- | --- |
  | `listen_addr` | `127.0.0.1` | bind address; a reverse proxy owns the domain and TLS |
  | `listen_port` | `28080` | |
  | `sqlite_path` | `/var/lib/culse/culse.db` | its directory is the data directory |
  | `secrets_file` | `/etc/culse/secrets.ini` | |

  No other key or section is supported. A missing file means all four defaults.
- **`secrets.ini` (`0600`, written by the Hub)**: admin user name, Argon2id password hash, Telegram bot token, webhook secret. None of these enter the database.
- **SQLite (`culse.db`, created `0600`)**: everything else.
  - **Configuration**, loaded into memory at start and edited only through the admin API. Each change is written in its own `BEGIN IMMEDIATE` transaction with `synchronous=FULL` before the request is answered, and adopted in memory only if that write succeeded (`500 save_failed` otherwise, nothing changed).
    - `settings(key TEXT PRIMARY KEY, value TEXT NOT NULL)`: `site_title`, `theme` (`auto` | `light` | `dark`; visitors may override locally), `globe_default_open`, `mmdb_url` (the link the GeoIP database was last downloaded from), `offline_grace_sec`, `traffic_warn_pct`, `expiry_warn_days`, `telegram_chat_id`, `webhook_url`. A missing key means its default.
    - `ping_targets(id INTEGER PRIMARY KEY, pos, name, host, port, interval_sec, enabled)`: at most `CULSE_MAX_PING_TARGETS`, replaced as a list by `POST /api/admin/pings`; `pos` keeps the order, an id named twice keeps its first use, and a target sent without an id gets the lowest one that neither the new list nor the one it replaces uses, so it never takes over the id of a target removed in the same save. When a save drops a target, the same transaction deletes that target's rows from `ping_1m` and `ping_1h`, and the Hub discards the samples it had buffered for it.
    - `nodes(id TEXT PRIMARY KEY, name, priority, hidden, region, lat, lon, billing_mode, traffic_quota_gb, reset_day, price, currency, bill_cycle, expires_at, auto_renew, public_remark, private_remark)`: upserted by `POST /api/admin/nodes`, read back in creation order. `priority` is an integer clamped to `-9999..9999` (default `0`, anything that is not an integer is `400 invalid_priority`); it is public and only decides display order (higher first, then name). `region` / `lat` / `lon` are written by the Hub, never by a request. There are no node groups.
    - `nodes.token_hash BLOB`: the BLAKE2b hash of the node's bearer token, written in the same statement that creates the node (`500 token_failed` if no token could be generated, nothing stored) and left alone by every later edit. The plaintext token exists only in the answer to that request. At start the Hub fills its verification table from this column.
    - `DELETE /api/admin/nodes/<id>` is one transaction over `nodes`, `traffic_ledger`, `metrics_1m`, `metrics_10m`, `metrics_1h`, `ping_1m` and `ping_1h`. Only after it has committed does the Hub forget the node in memory: configuration, token, agent connection, live state with its ledger, and the samples waiting for the next batch, so the 60 s flush cannot write any of it back. A node added again under the same id gets a new token and starts from zero.
    - **Tokens from an older secrets file**: a Hub that kept the hashes in `secrets.ini` wrote them as `node_token.<id>` lines. At start each such line is moved into its node's row (a row that already has a hash keeps its own). A token whose node has no row gets one: named after its id, `hidden`, everything else default. Once every line is in the database the secrets file is rewritten without them; if a row could not be written, the tokens stay valid from the file and the move is tried again at the next start.
    - A new database starts with the defaults, no TCPing targets and no nodes.
  - **Time series**
    - `metrics_1m`: 7 days
    - `metrics_10m`: 30 days (`avg`, `min`, `max`)
    - `metrics_1h`: 366 days (`avg`, `min`, `max`, `sample_count`)
    - `ping_1m` (7d) & `ping_1h` (366d)
    - `traffic_ledger`: independent per-cycle accounting supporting bidirectional (`rx+tx`), outbound (`tx`), and max (`max(rx,tx)`) billing modes, resilient across reboots via `boot_id` and active interface hashes. Each row also keeps lifetime `total_rx` / `total_tx`, fed by the same deltas and never reset by a cycle rollover (the sample that crosses the boundary still counts toward them); a database created before these columns existed gets them added on open, seeded with what the running cycle had counted. `POST /api/admin/nodes/<id>/traffic` overwrites the current cycle's pair (`rx_bytes` + `tx_bytes`), the lifetime pair (`total_rx_bytes` + `total_tx_bytes`), or both, to match a provider's meter; a pair must be complete and at least one is required (`400 invalid_traffic` otherwise).
  - All tables are `CREATE TABLE IF NOT EXISTS`, so a database that only holds history gains the configuration tables, empty, on open. `GET /api/admin/backup` (`VACUUM INTO` streamed in chunks from a `0600` unlinked temp file in `<data_dir>`) therefore contains settings, nodes with their token hashes, and history: restored, it brings the nodes back with the tokens their agents already use. It contains no other credentials.
- **Nothing else is read from `culse.ini`**: site, GeoIP, alert, TCPing and node entries have no meaning there. A file that carries them starts the Hub exactly like one that does not (defaults, no targets, no nodes); the Hub logs one warning with the number of ignored entries. An existing database file loses its world-access bits on open, since it holds private remarks and webhook URLs.
- **Region**: when an agent connects or says `HELLO`, and after a new `.mmdb` has been loaded, the Hub looks up the node's known addresses in the local database (public IPv4, public IPv6, then peer address, continuing across candidates on miss so a private VPC IPv4 never blocks a public IPv6 lookup) and stores the answer (`region`, plus exact coordinates from a City database or the country centroid) with the node. An offline node, a restart or a removed database file therefore keep showing the last answer; a node that was never resolved has an empty region. Nothing else can set it: `region` in an API request is ignored.
- **Expiry auto-renew**: once a minute the Hub looks at every node with `auto_renew`, a non-empty `expires_at`, a cycle other than `once`, and an agent connected right now. If the date is strictly before today (UTC) it becomes the first `expires_at + k × cycle` (k ≥ 1) that is not before today, always computed from the original date so a month-end day is clamped per month (Jan 31 → Feb 28/29 → Mar 31) instead of drifting. Each renewed node is written to the database and logged; a write that fails leaves the date as it was and is retried on the next tick. A node whose agent is gone keeps its expired date; it catches up when the agent reconnects.
- **GeoIP download**: `POST /api/admin/geoip/download` with `{"url":"http(s)://…"}` answers `202` at once and hands the transfer to a worker thread (`src/hub/fetch.c`); `400 invalid_url` for anything that is not a plain http(s) link of at most 511 characters, `400 https_unsupported` when the Hub was built without mbedTLS, `409 download_running` while one is in flight. The worker follows up to 5 redirects (absolute or relative, never from https down to http), reads `Content-Length`, chunked and close-delimited bodies with a 20 s I/O timeout, a 30 min overall deadline and a 512 MiB cap, streams to `<data_dir>/geoip.mmdb.part`, requires the MaxMind metadata marker in the last 128 KiB, then `fsync`s and renames onto `<data_dir>/geoip.mmdb`. `data_dir` is the directory of the SQLite database; nothing is written anywhere else, and on failure the `.part` file is removed and the previous database stays in place. The epoll thread notices completion on its next tick and only then records `mmdb_url` in `settings`, reopens the reader and re-resolves the region of every node it has an address for. The same file is loaded at start when it exists. Progress is in the admin state as `site.mmdb_dl` (`state` `idle`/`running`/`done`/`error`, `received`, `total`, `error`); `site.mmdb_path` is the fixed path (read-only) and `site.mmdb_active` says whether a database is loaded.
- **Without SQLite** (`CULSE_HAVE_SQLITE3=0`): the Hub still starts, warns once, and keeps configuration, node tokens included, in memory only.

## 5. Guest vs Admin Projection

- **Guest (unauthenticated)**: public nodes only (omits `hidden=true`), display `priority`, region, the site's `traffic_warn_pct` (it only colours the traffic bar), 1% integer CPU/RAM/SWAP/ZRAM (with capacity & ZRAM ratio), Disk, Load, TCP/UDP counts, Uptime, OS/arch/virt, live rx/tx, cycle traffic quota/usage/mode, lifetime rx/tx totals, TCPing RTT/loss, price/currency/payment cycle/expiry, public remark, and history.
- **Admin (authenticated)**: all nodes including hidden, each node's IPv4/IPv6 address, kernel version, agent version, private remarks, per-direction cycle counters, the `auto_renew` flag, the admin username, the GeoIP path / link / data directory / load and download state, alert thresholds and channels, TCPing target hosts, and the management views (node editor with billing and traffic correction, alerts, settings).
- **History (`GET /api/nodes/<id>/history?range=`)** is the same document for both: `1h`, `24h`, `7d`, `30d`, `1y` (default `24h`), up to 360 points, with the `min`/`max` envelope (`cpu_min`/`cpu_max`, `mem_min`/`mem_max`, `rx_max`, `tx_max`, `rtt_min`/`rtt_max`). An unknown range is `400 bad_range`. Visibility is decided per node, not per range: a hidden node answers a guest `404 not_found`, exactly like a node that does not exist.

## 6. Frontend & Deployment

- **Frontend (`web/`)**: Preact + TypeScript + semantic CSS design tokens (`light` + `dark`, `auto` follows the OS; per-visitor override in `localStorage`) + Canvas 2D dotted globe over an embedded Natural Earth land mask + client-side live trail buffer for sparklines and TCPing strips + lazy-loaded `uPlot` detail charts, gzipped into `src/hub/embed_assets.c`.
- **Deployment (`packaging/`)**: POSIX `sh` installer supporting Debian (`systemd` with strict sandboxing, no `DynamicUser`) and Alpine (`OpenRC` `supervise-daemon` / `start-stop-daemon`), running under a dedicated non-root `culse` user. For the Hub it writes the four-key `/etc/culse/culse.ini` (`root:culse`, `0640`; `--listen <addr:port>`, default `127.0.0.1:28080`), creates `/var/lib/culse` (`0750`) and leaves the rest to the back office. The Hub is published through a reverse proxy that owns the domain and TLS (`packaging/reverse-proxy/` forwards to `127.0.0.1:28080`).
