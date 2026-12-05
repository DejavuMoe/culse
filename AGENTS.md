# culse — Contributor & Agent Contract

Read `docs/architecture.md` before changing protocol, storage, or UI contracts.

## Core Invariants (Non-Negotiable)

1. **No control plane**: `culse-agent` must never listen on inbound ports or execute remote commands, shell sessions, file operations, or self-updates. The only Hub-to-Agent payload allowed beyond handshake `ACK` is read-only `PING_CONFIG` (capped at `CULSE_MAX_PING_TARGETS`).
2. **Zero external process execution in Agent**: `culse-agent` reads `/proc`, `/sys`, `statvfs`, and netlink directly. `make check-symbols` enforces that `system`, `popen`, `exec*`, `fork`, `vfork`, and `posix_spawn` never appear in the `culse-agent` binary.
3. **Auth & token hygiene**: Agent connects via WebSocket with `User-Agent: culse/<version>` and `Authorization: Bearer <token>` (never URL query parameters). Hub stores only BLAKE2b hashes of node tokens and Argon2id hashes of the admin password in a `0600` secrets file; comparisons must be constant-time.
4. **Server-side Guest/Admin projection**: All field filtering happens on `culse-hub` via allowlist serialization (both HTTP and WebSocket). Guests see normal public telemetry (1% integers, RAM/SWAP/ZRAM + ratio, Disk, Load, TCP/UDP, TCPing, `24h/7d/30d`), while hidden nodes, real IP/hostname, private remarks, billing prices, `1h/1y` windows, and admin routes are omitted cleanly without placeholder locks.
5. **Storage & config split**: Runtime configuration and node metadata live in `culse.ini` (loaded in memory, updated via atomic temp+fsync+rename). SQLite WAL (single writer, 60s batched transactions) stores only 366-day tiered metrics (`1m/7d`, `10m/30d`, `1h/366d`), TCPing history, and independent 3-mode cycle traffic ledgers.
6. **Zero external runtime dependencies**: No external GeoIP APIs (manual region override + optional local `libmaxminddb` `.mmdb`), no CDN scripts or WebFonts in the UI.
7. **Visual discipline**: Three pure dark retro-precision themes (`green`, `cyan`, `amber`) with no light theme, crisp 1px structural grids, segmented dot-matrix meters, tabular monospace numbers, and zero AI-slop copy or neon glow bloat.

## Development Workflow (Windows Host + WSL Debian)

- Edit source and run Git commands on Windows against `D:\Forgejo\culse`. Never run Git-mutating commands in WSL or edit files inside WSL build mirrors.
- Run Linux compilation, sanitizers, and Docker Alpine static builds via:
  `linux-task.ps1 -Mode build -Project D:\Forgejo\culse -Command '<cmd>'`
- Keep changes small, tested with `make test-asan` and `make check-symbols`, and verify static builds with `make static-alpine` at milestone boundaries.
