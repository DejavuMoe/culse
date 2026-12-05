# culse

Ultra-lightweight server monitoring probe written in **C11** for MJJ / LowEndTalk VPS fleets.

- **Zero control plane**: `culse-agent` only reports outbound over WebSocket (`User-Agent: culse/<version>`, `Authorization: Bearer <token>`). No WebShell, no file manager, no remote command execution, no auto-update.
- **Single repo, two static binaries**:
  - `culse-hub`: plain HTTP + embedded frontend assets + SQLite 366-day tiered time-series + `culse.ini` hot-reloaded config + Telegram/Webhook alerts + optional local MaxMind `.mmdb`.
  - `culse-agent`: minimal Linux collector (`/proc`, `/sys/block/zram*/mm_stat`, `NETLINK_INET_DIAG`, non-blocking TCPing) with zero external process spawning.
- **Portable Linux deployment**: musl static binaries (`amd64` / `arm64`) supporting Debian (`systemd`) and Alpine (`OpenRC`).
- **Retro-precision dark UI**: three pure dark themes (Phosphor Green, Oscilloscope Cyan, Vintage Amber), live dotted globe with inbound/outbound traffic pulses, segmented dot-matrix meters, and server-side Guest/Admin projection.

See [docs/architecture.md](docs/architecture.md) for the full design specification.

## Build & Check (Linux)

```sh
make                 # Build build/culse-hub and build/culse-agent
make test            # Run C11 unit tests
make test-asan       # Run tests with ASan + UBSan
make check-symbols   # Verify culse-agent contains zero exec/popen/system symbols
make static-alpine   # Build musl static binaries in Alpine 3.21 via Docker
```
