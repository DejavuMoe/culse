# culse

Ultra-lightweight server monitoring probe written in **C11** for MJJ / LowEndTalk VPS fleets.

- **Zero control plane**: `culse-agent` only reports outbound over WebSocket (`User-Agent: culse/<version>`, `Authorization: Bearer <token>`). No WebShell, no file manager, no remote command execution, no auto-update. `make check-symbols` enforces zero `system`/`popen`/`exec*`/`fork` symbols in `culse-agent`.
- **Single repo, two static binaries**:
  - `culse-hub`: `epoll` HTTP/WS server + embedded gzipped Preact UI (~63 KiB) + SQLite 366-day tiered time-series (`1m/7d`, `10m/30d`, `1h/366d`) + independent 3-mode cycle traffic ledger (`both` / `outbound` / `max`) + site settings, nodes, TCPing targets and alert rules in the same database (`culse.ini` holds only the listen address and two paths) + Telegram/Webhook alerts + optional local MaxMind `.mmdb` (`libmaxminddb` mmap).
  - `culse-agent`: pure-Linux kernel collector (`/proc`, cgroup v2/v1, `/sys/block/zram*/mm_stat`, `NETLINK_SOCK_DIAG`, non-blocking TCPing) with outbound `mbedTLS` WSS and exponential backoff + jitter.
- **Portable Linux deployment**: musl static binaries (`amd64` / `arm64`) with a POSIX `sh` installer supporting **Debian/Ubuntu (`systemd`)** and **Alpine (`OpenRC`)**.
- **Readable data UI**: one light and one dark scheme plus `auto` (follow the OS), with a per-visitor switcher in the header; a one-line summary strip above the nodes (cards or a fixed-column list, ordered by the priority set per node) with a collapsible dotted Canvas globe, eased live figures and scrolling sparklines, TCPing strips, usage meters, per-node billing (price, payment cycle, expiry), lazy-loaded `uPlot` detail charts (`1h` to `1y`, refreshed in place, the same for visitors and admins), and server-side Guest/Admin allowlist projection. The back office (user name + password sign-in at `/login`) edits nodes, their display priority, billing with automatic renewal of the expiry date, cycle and lifetime traffic correction, alerts and settings; node IP addresses and agent versions are shown only there. Every screen has its own URL, actions answer in place (no toasts or dialogs; deletion is a two-press armed button), and no control keeps a browser-default look.

See [docs/architecture.md](docs/architecture.md) for the full design specification.

## Quick Build & Verify

```sh
# 1. Build embedded Preact frontend -> src/hub/embed_assets.c
pnpm --dir web install
pnpm --dir web typecheck
pnpm --dir web build

# 2. Build, verify zero-exec symbol gate, and run C11 + ASan/UBSan tests (Linux)
make all check-symbols test
make test-asan

# 3. Build 100% static musl binaries (Hub with embedded UI + Agent) via Alpine 3.21 Docker
make static-alpine
```

## Deployment (Debian systemd & Alpine OpenRC)

See [packaging/install.sh](packaging/install.sh), [packaging/culse.ini.example](packaging/culse.ini.example), and [packaging/reverse-proxy/](packaging/reverse-proxy/):

```sh
# Install Hub (listens on 127.0.0.1:28080; --listen <addr:port> writes another address into culse.ini)
sh packaging/install.sh --role hub --binary dist/culse-hub

# Install Agent (Debian systemd or Alpine OpenRC auto-detected)
sh packaging/install.sh --role agent --binary dist/culse-agent \
  --hub wss://probe.example.com/ws/agent \
  --token culse_tk_...
```

The first start creates the admin `admin` (or `$CULSE_ADMIN_USER`) with `$CULSE_ADMIN_PASSWORD`, or with a generated password that is logged once: `journalctl -u culse-hub | grep 'initial admin login'` on systemd, `grep 'initial admin login' /var/log/culse-hub.log` on OpenRC. Sign in at `/login`, then add nodes under 节点: each new node shows the agent install command with its token once.

### Configuration

`/etc/culse/culse.ini` holds only what has to be known before the Hub starts, and the Hub never writes to it:

```ini
[hub]
listen_addr = 127.0.0.1
listen_port = 28080
sqlite_path = /var/lib/culse/culse.db
secrets_file = /etc/culse/secrets.ini
```

The Hub listens on `127.0.0.1:28080` by default; publish it through a reverse proxy that owns the domain and TLS (see [packaging/reverse-proxy/](packaging/reverse-proxy/)). Everything else (site title and theme, nodes, TCPing targets, alert thresholds and channels, the MMDB link) is set in the back office and stored in the SQLite database; none of it can be set from the INI. The admin user, password hash, Telegram bot token and webhook secret stay in the `0600` secrets file and never enter the database. A node's token is stored only as a BLAKE2b hash in the node's own row, so a database backup restores nodes together with the tokens their agents already use, and holds nothing an agent could be impersonated with.

Deleting a node in the back office also deletes its token, traffic counters and history; removing a TCPing target deletes that target's latency history.

**Upgrading a Hub that kept node tokens in the secrets file**: nothing to do. At its first start the new Hub moves every `node_token.<id>` line into the database and rewrites the secrets file without them. A token whose node is not in the database yet gets a node named after its id and marked hidden, so every agent keeps reporting with the token it has; open the node in the back office to give it a name, billing and traffic settings, and to publish it.

### Node regions (local MMDB)

A node's region comes only from a MaxMind-compatible country `.mmdb` at `<data dir>/geoip.mmdb`, where the data directory is the one holding the SQLite file (`/var/lib/culse` by default). Put the file there yourself, or paste a direct http(s) link under Settings → 地区识别: the Hub downloads it once into that place, checks that it is an MMDB and loads it. There is no manual region field; without a database nodes simply have no region tag. Zero external GeoIP APIs are ever contacted.

## License

MIT — see [LICENSE](LICENSE) and [third_party/README.md](third_party/README.md).
