# culse

Ultra-lightweight server monitoring probe written in **C11** for MJJ / LowEndTalk VPS fleets.

- **Zero control plane**: `culse-agent` only reports outbound over WebSocket (`User-Agent: culse/<version>`, `Authorization: Bearer <token>`). No WebShell, no file manager, no remote command execution, no auto-update. `make check-symbols` enforces zero `system`/`popen`/`exec*`/`fork` symbols in `culse-agent`.
- **Single repo, two static binaries**:
  - `culse-hub`: `epoll` HTTP/WS server + embedded gzipped Preact UI (~47 KiB) + SQLite 366-day tiered time-series (`1m/7d`, `10m/30d`, `1h/366d`) + independent 3-mode cycle traffic ledger (`both` / `outbound` / `max`) + atomic `culse.ini` config + Telegram/Webhook alerts + optional local MaxMind `.mmdb` (`libmaxminddb` mmap).
  - `culse-agent`: pure-Linux kernel collector (`/proc`, cgroup v2/v1, `/sys/block/zram*/mm_stat`, `NETLINK_SOCK_DIAG`, non-blocking TCPing) with outbound `mbedTLS` WSS and exponential backoff + jitter.
- **Portable Linux deployment**: musl static binaries (`amd64` / `arm64`) with a POSIX `sh` installer supporting **Debian/Ubuntu (`systemd`)** and **Alpine (`OpenRC`)**.
- **Retro-precision dark UI**: three pure dark themes (`green`, `cyan`, `amber` — no light theme), live dotted globe with RX/TX traffic arcs, segmented dot-matrix meters, lazy-loaded `uPlot` detail oscilloscopes, and server-side Guest/Admin allowlist projection.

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
# Install Hub
sh packaging/install.sh --role hub --binary dist/culse-hub

# Install Agent (Debian systemd or Alpine OpenRC auto-detected)
sh packaging/install.sh --role agent --binary dist/culse-agent \
  --hub wss://probe.example.com/ws/agent \
  --token culse_tk_...
```

### Optional Local GeoIP (`GeoLite.mmdb`)

Place a MaxMind-compatible `.mmdb` file (e.g. `GeoLite2-Country.mmdb`) at `/var/lib/culse/GeoLite2-Country.mmdb` and switch `[geoip] mode = mmdb` in `culse.ini` (or via Admin UI). Manually configured node regions always take precedence. Zero external GeoIP APIs are ever contacted.

## License

MIT — see [LICENSE](LICENSE) and [third_party/README.md](third_party/README.md).
