# culse

**English** | [简体中文](README.zh-CN.md)

[![CI](https://github.com/DejavuMoe/culse/actions/workflows/ci.yml/badge.svg)](https://github.com/DejavuMoe/culse/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/DejavuMoe/culse?display_name=tag)](https://github.com/DejavuMoe/culse/releases)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

An ultra-lightweight server monitoring probe written in **C11** for lean Linux VPS fleets. Built from one repository into two standalone static `musl` binaries (`amd64` / `arm64`) with zero runtime dependencies.

| Binary | Approx. Size (static musl) | Role |
| --- | --- | --- |
| `culse-hub` | ~2.7 MiB | `epoll` HTTP/WS server, embedded gzipped Preact UI (~64 KiB), SQLite WAL (config + 366-day tiered metrics), optional `libmaxminddb` mmap GeoIP, outbound `mbedTLS` alerts & `.mmdb` fetch |
| `culse-agent` | ~811 KiB | Minimal Linux collector (`/proc`, cgroup v2/v1, ZRAM, `NETLINK_SOCK_DIAG`, background TCPing) with outbound `mbedTLS` binary WebSocket reporting; zero SQLite or JSON parser |

## Design Highlights

- **Zero control plane**: `culse-agent` never opens a listening port and cannot execute remote commands, open shells, manage files, or self-update. The only Hub → Agent payload beyond session `ACK` is read-only `PING_CONFIG` (up to 8 TCPing targets). `make check-symbols` enforces zero `system`/`popen`/`exec*`/`fork`/`vfork`/`posix_spawn` symbols in `culse-agent`.
- **Direct Linux telemetry**: Collects CPU (with cgroup v2/v1 quota awareness), RAM, disk SWAP, **ZRAM** (`/sys/block/zram*/mm_stat` original/compressed/mem + ratio, cleanly separated from disk SWAP), Disk, Load, live RX/TX, TCP/UDP socket counts (`NETLINK_SOCK_DIAG` with `/proc/net` fallback), uptime, OS/arch/virt, and isolated background TCPing RTT/loss.
- **Clean storage & config split**:
  - `culse.ini` — 4 install-time keys only (`listen_addr`, `listen_port`, `sqlite_path`, `secrets_file`), read once at startup and never written by the Hub.
  - `secrets.ini` (`0600`) — admin username, Argon2id password hash, Telegram bot token, and webhook secret; never enters SQLite.
  - `culse.db` (`0600`, SQLite WAL) — site settings, nodes (with BLAKE2b token hashes), TCPing targets, 366-day 3-tier history (`1m/7d`, `10m/30d`, `1h/366d`), reboot-resilient 3-mode billing traffic ledger (`both` / `outbound` / `max`) + lifetime totals, and streaming `VACUUM INTO` hot backups.
- **Server-side Guest/Admin projection**: All filtering happens on `culse-hub` via allowlist serialization for both HTTP and `/ws/live`. Guests see public nodes, telemetry, billing summary, and `1h`–`1y` charts; hidden nodes, IPv4/IPv6 addresses, kernel/agent versions, private remarks, per-direction cycle counters, alert channels, and admin routes are omitted cleanly without placeholder locks.
- **Self-hosted UI & zero external runtime APIs**: Embedded Preact + TypeScript UI with `light` / `dark` / `auto` themes, collapsible dotted Canvas globe, live sparklines, TCPing strips, lazy-loaded `uPlot` charts, and URL-routed back office (`/login`, `/admin/*`). Node regions come exclusively from an optional local MaxMind-compatible `.mmdb` at `<data_dir>/geoip.mmdb`.
- **Alerts & billing automation**: Outbound Telegram Bot and Webhook (`X-Culse-Secret`) notifications for offline grace period, cycle traffic threshold %, and upcoming expiry reminders (`expiry_warn_days`), plus automatic expiry rollover for online renewing nodes.

See [docs/architecture.md](docs/architecture.md) for the complete protocol, storage, and security specification.

## Quick Installation

The POSIX `sh` installer ([packaging/install.sh](packaging/install.sh)) has zero `bash` dependency, runs under a dedicated unprivileged `culse` user, automatically verifies `SHA256SUMS` for GitHub Release downloads, and auto-detects **Debian/Ubuntu (`systemd`)** or **Alpine (`OpenRC`)**.

### 1. Install Hub

```sh
curl -fsSL https://raw.githubusercontent.com/DejavuMoe/culse/master/packaging/install.sh \
  | sudo sh -s -- --role hub
```

By default `culse-hub` binds to `127.0.0.1:28080` (pass `--listen <addr:port>` to override). Put Nginx or Caddy in front of it for TLS/WSS — see [packaging/reverse-proxy/](packaging/reverse-proxy/). When accessed through a loopback reverse proxy, the Hub honours `X-Real-IP` / `X-Forwarded-For` for per-client login rate limiting and sets `Secure` on session cookies when `X-Forwarded-Proto: https` is present.

On first start, the Hub creates the admin account (`admin` or `$CULSE_ADMIN_USER`) with `$CULSE_ADMIN_PASSWORD` or a generated password printed once to the service log:

```sh
# Debian / Ubuntu (systemd)
journalctl -u culse-hub | grep 'initial admin login'

# Alpine (OpenRC)
grep 'initial admin login' /var/log/culse-hub.log
```

Sign in at `/login`, add a node under **Nodes**, and copy the one-time Agent install command.

### 2. Install Agent

```sh
curl -fsSL https://raw.githubusercontent.com/DejavuMoe/culse/master/packaging/install.sh \
  | sudo sh -s -- \
    --role agent \
    --hub wss://probe.example.com/ws/agent \
    --token culse_tk_...
```

To install from a locally built binary instead of GitHub Releases, add `--binary dist/culse-hub` or `--binary dist/culse-agent`.

## Configuration & Operations

### Install-time `culse.ini`

`/etc/culse/culse.ini` holds only the four bootstrap keys:

```ini
[hub]
listen_addr = 127.0.0.1
listen_port = 28080
sqlite_path = /var/lib/culse/culse.db
secrets_file = /etc/culse/secrets.ini
```

Everything else (site title, default theme, globe toggle, nodes, display priority, billing, traffic corrections, TCPing targets, alert channels/thresholds) is managed in the back office and persisted atomically to SQLite (`synchronous=FULL` on config writes).

- Deleting a node deletes its token hash, traffic ledger, and all metric/ping history in a single transaction.
- Removing a TCPing target deletes that target's latency history; newly added targets never reuse an ID removed in the same save.
- `GET /api/admin/backup` streams a consistent `VACUUM INTO` snapshot containing configuration, node token hashes, and history (no admin password or alert secrets).

### Local GeoIP (`.mmdb`)

Node regions are resolved strictly from `<data_dir>/geoip.mmdb` (`/var/lib/culse/geoip.mmdb` by default). Place a MaxMind-compatible Country/City `.mmdb` there manually, or paste a direct `http(s)://` URL in **Settings → Region** to download and verify it in the background. Without an `.mmdb`, nodes simply render without a region tag; no external GeoIP API is ever called.

## Build from Source

```sh
# 1. Typecheck and build embedded Preact frontend -> src/hub/embed_assets.c
pnpm --dir web install --frozen-lockfile
pnpm --dir web typecheck
pnpm --dir web build

# 2. Build, enforce zero-exec agent symbol gate, and run C11 + ASan/UBSan test suites (Linux)
make all check-symbols test
make test-asan

# 3. Build fully static stripped musl binaries (Hub + embedded UI + Agent) via Alpine 3.21 Docker
make static-alpine
```

## Releases & CI/CD

- **CI** ([.github/workflows/ci.yml](.github/workflows/ci.yml)): runs Web build, POSIX shell checks, Debian GCC + ASan/UBSan + `check-symbols`, and native `amd64` & `arm64` Alpine 3.21 static musl builds with live HTTP/SPA smoke tests on every push and PR.
- **Releases** ([.github/workflows/release.yml](.github/workflows/release.yml)): pushing a `v*` tag runs the full gate, builds static `amd64` and `arm64` binaries, generates `SHA256SUMS`, and publishes the GitHub Release automatically.

## License

MIT — see [LICENSE](LICENSE) and [third_party/README.md](third_party/README.md).
