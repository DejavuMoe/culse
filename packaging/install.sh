#!/bin/sh
# culse POSIX sh installer — supports Debian/Ubuntu (systemd) & Alpine (OpenRC)
# Zero bash dependency. Installs a single static binary under dedicated non-root user `culse`.
set -eu

ROLE="agent"
INIT_SYS="auto"
HUB_URL=""
TOKEN=""
BINARY_SRC=""
LISTEN="127.0.0.1:28080"
REPO="DejavuMoe/culse"
VERSION="latest"
INSTALL_DIR="/usr/local/bin"

usage() {
    cat <<EOF
Usage: $0 [OPTIONS]
  --role <agent|hub>         Component to install (default: agent)
  --hub <ws://|wss://url>    Hub WebSocket URL (required for agent)
  --token <token>            Node bearer token (required for agent)
  --listen <addr:port>       Hub listen address (hub only, default: 127.0.0.1:28080)
  --init <auto|systemd|openrc> Service manager (default: auto)
  --binary <local-path>      Install from an already-downloaded static binary
  --version <tag|latest>     GitHub release tag for the binary (default: latest); fetch this
                             script from the same tag to pin both together
  -h, --help                 Show this help
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --role)    ROLE="$2"; shift 2 ;;
        --hub)     HUB_URL="$2"; shift 2 ;;
        --token)   TOKEN="$2"; shift 2 ;;
        --listen)  LISTEN="$2"; shift 2 ;;
        --init)    INIT_SYS="$2"; shift 2 ;;
        --binary)  BINARY_SRC="$2"; shift 2 ;;
        --version) VERSION="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [ "$(id -u)" -ne 0 ]; then
    echo "Please run as root (needed to create system user and register service)." >&2
    exit 1
fi

case "$VERSION" in
    latest) ;;
    ''|*[!A-Za-z0-9._-]*) echo "Invalid --version: $VERSION (expected a release tag such as v0.1.9, or latest)" >&2; exit 2 ;;
esac

if [ "$ROLE" != "agent" ] && [ "$ROLE" != "hub" ]; then
    echo "Invalid --role: $ROLE (expected agent or hub)" >&2
    exit 2
fi

if [ "$ROLE" = "agent" ] && { [ -z "$HUB_URL" ] || [ -z "$TOKEN" ]; }; then
    echo "Agent installation requires --hub and --token." >&2
    exit 2
fi

if [ "$ROLE" = "agent" ]; then
    case "$HUB_URL" in
        ws://?*|wss://?*) ;;
        *) echo "Invalid --hub: $HUB_URL (expected ws://... or wss://...)" >&2; exit 2 ;;
    esac
    case "$HUB_URL" in
        *[!A-Za-z0-9._~:/?@%+=,-]*) echo "Invalid --hub: unsupported characters in $HUB_URL" >&2; exit 2 ;;
    esac
fi

LISTEN_ADDR="${LISTEN%:*}"
LISTEN_PORT="${LISTEN##*:}"
case "$LISTEN_PORT" in
    ''|*[!0-9]*) echo "Invalid --listen: $LISTEN (expected addr:port, e.g. 127.0.0.1:28080)" >&2; exit 2 ;;
esac
if [ "$LISTEN_ADDR" = "$LISTEN" ] || [ -z "$LISTEN_ADDR" ] || [ "$LISTEN_PORT" -lt 1 ] || [ "$LISTEN_PORT" -gt 65535 ]; then
    echo "Invalid --listen: $LISTEN (expected addr:port, e.g. 127.0.0.1:28080)" >&2
    exit 2
fi

ARCH_RAW="$(uname -m)"
case "$ARCH_RAW" in
    x86_64|amd64)  ARCH="amd64" ;;
    aarch64|arm64) ARCH="arm64" ;;
    *) echo "Unsupported architecture: $ARCH_RAW" >&2; exit 1 ;;
esac

if [ "$INIT_SYS" = "auto" ]; then
    if [ -d /run/systemd/system ] && command -v systemctl >/dev/null 2>&1; then
        INIT_SYS="systemd"
    elif command -v rc-service >/dev/null 2>&1; then
        INIT_SYS="openrc"
    else
        echo "Could not detect systemd or OpenRC; specify --init explicitly." >&2
        exit 1
    fi
fi

# Create dedicated unprivileged user `culse`
if ! id culse >/dev/null 2>&1; then
    if command -v useradd >/dev/null 2>&1; then
        useradd --system --no-create-home --shell /sbin/nologin culse
    elif command -v adduser >/dev/null 2>&1; then
        addgroup -S culse 2>/dev/null || true
        adduser -S -D -H -s /sbin/nologin -G culse culse
    else
        echo "Neither useradd nor adduser found." >&2
        exit 1
    fi
fi

BIN_NAME="culse-${ROLE}"
TARGET_BIN="${INSTALL_DIR}/${BIN_NAME}"

download_file() {
    url="$1"
    dest="$2"
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL "$url" -o "$dest"
    elif command -v wget >/dev/null 2>&1; then
        wget -qO "$dest" "$url"
    else
        echo "Need curl or wget to download $url" >&2
        exit 1
    fi
}

file_sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{ print $1 }'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{ print $1 }'
    else
        return 1
    fi
}

mkdir -p "$INSTALL_DIR" /etc/culse

if [ -n "$BINARY_SRC" ]; then
    cp "$BINARY_SRC" "${TARGET_BIN}.tmp"
else
    ASSET_NAME="${BIN_NAME}-linux-${ARCH}"
    if [ "$VERSION" = "latest" ]; then
        BASE_URL="https://github.com/${REPO}/releases/latest/download"
    else
        BASE_URL="https://github.com/${REPO}/releases/download/${VERSION}"
    fi
    DL_URL="${BASE_URL}/${ASSET_NAME}"
    SUMS_URL="${BASE_URL}/SHA256SUMS"
    echo "Downloading ${DL_URL} ..."
    download_file "$DL_URL" "${TARGET_BIN}.tmp"
    SUMS_TMP="${TARGET_BIN}.sha256.tmp"
    if ! download_file "$SUMS_URL" "$SUMS_TMP"; then
        rm -f "$SUMS_TMP" "${TARGET_BIN}.tmp"
        echo "Could not download ${SUMS_URL}; refusing to install an unverified binary." >&2
        exit 1
    fi
    EXPECTED="$(awk -v f="$ASSET_NAME" '$2 == f || $2 == ("*" f) { print $1; exit }' "$SUMS_TMP")"
    rm -f "$SUMS_TMP"
    if [ -z "$EXPECTED" ]; then
        rm -f "${TARGET_BIN}.tmp"
        echo "No SHA-256 entry for ${ASSET_NAME} in SHA256SUMS; refusing to install an unverified binary." >&2
        exit 1
    fi
    ACTUAL="$(file_sha256 "${TARGET_BIN}.tmp")" || {
        rm -f "${TARGET_BIN}.tmp"
        echo "Neither sha256sum nor shasum is available; cannot verify the download." >&2
        exit 1
    }
    if [ "$ACTUAL" != "$EXPECTED" ]; then
        rm -f "${TARGET_BIN}.tmp"
        echo "SHA-256 mismatch for ${ASSET_NAME} (expected ${EXPECTED}, got ${ACTUAL})." >&2
        exit 1
    fi
    echo "Verified SHA-256 checksum for ${ASSET_NAME}."
fi

chmod 0755 "${TARGET_BIN}.tmp"
mv "${TARGET_BIN}.tmp" "$TARGET_BIN"

if [ "$ROLE" = "agent" ]; then
    umask 077
    printf '%s\n' "$TOKEN" > /etc/culse/agent.token
    printf 'CULSE_HUB=%s\n' "$HUB_URL" > /etc/culse/agent.env
    # Readable by the service through its group, never writable by it: the OpenRC script runs as
    # root and reads agent.env.
    chown root:culse /etc/culse/agent.token /etc/culse/agent.env
    chmod 0640 /etc/culse/agent.token /etc/culse/agent.env
else
    # Data directory: the SQLite database (settings, nodes, history) and the GeoIP database
    mkdir -p /var/lib/culse
    chown culse:culse /var/lib/culse /etc/culse
    chmod 0750 /var/lib/culse
    # culse.ini holds only what the hub needs before it can start; it reads the file and never
    # writes it. Everything else is set in the back office and stored in the database.
    if [ ! -f /etc/culse/culse.ini ]; then
        cat > /etc/culse/culse.ini <<INIEOF
[hub]
listen_addr = ${LISTEN_ADDR}
listen_port = ${LISTEN_PORT}
sqlite_path = /var/lib/culse/culse.db
secrets_file = /etc/culse/secrets.ini
INIEOF
        chown root:culse /etc/culse/culse.ini
        chmod 0640 /etc/culse/culse.ini
        HUB_LISTEN="${LISTEN_ADDR}:${LISTEN_PORT}"
    else
        echo "Keeping existing /etc/culse/culse.ini (--listen is not applied to it)."
        HUB_LISTEN=""
    fi
fi

hub_notes() {
    [ "$ROLE" = "hub" ] || return 0
    if [ -n "$HUB_LISTEN" ]; then
        echo "culse-hub listens on http://${HUB_LISTEN}; put a TLS reverse proxy in front of it"
        echo "(examples: packaging/reverse-proxy/). To change the address, edit /etc/culse/culse.ini."
    fi
    echo "First sign-in: user \"admin\"; the generated password is printed once in the service log"
    echo "(change it in the back office; the log line stays until the log is rotated)"
    if [ "$INIT_SYS" = "systemd" ]; then
        echo "  journalctl -u culse-hub | grep 'initial admin login'"
    else
        echo "  grep 'initial admin login' /var/log/culse-hub.log"
    fi
    echo "Nodes, TCPing targets, alerts and the GeoIP database are set up in the back office."
}

if [ "$INIT_SYS" = "systemd" ]; then
    UNIT="/etc/systemd/system/${BIN_NAME}.service"
    if [ "$ROLE" = "agent" ]; then
        cat > "$UNIT" <<'EOF'
[Unit]
Description=culse monitoring agent (outbound telemetry only)
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=culse
Group=culse
EnvironmentFile=-/etc/culse/agent.env
ExecStart=/usr/local/bin/culse-agent --hub ${CULSE_HUB} --token-file /etc/culse/agent.token
Restart=always
RestartSec=3s

# Hardening (zero write paths, no inbound ports, LXC-safe)
NoNewPrivileges=true
ProtectSystem=strict
ProtectHome=true
PrivateTmp=true
LockPersonality=yes
RestrictSUIDSGID=yes
SystemCallArchitectures=native
UMask=0077
CapabilityBoundingSet=
RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX AF_NETLINK
MemoryMax=32M

[Install]
WantedBy=multi-user.target
EOF
    else
        cat > "$UNIT" <<'EOF'
[Unit]
Description=culse monitoring hub
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=culse
Group=culse
ExecStart=/usr/local/bin/culse-hub -c /etc/culse/culse.ini
Restart=on-failure
RestartSec=3s

# Hardening (LXC-safe: avoids DynamicUser)
NoNewPrivileges=true
ProtectSystem=strict
ProtectHome=true
PrivateTmp=true
LockPersonality=yes
RestrictSUIDSGID=yes
SystemCallArchitectures=native
UMask=0077
# No capabilities: a listen port below 1024 needs AmbientCapabilities=CAP_NET_BIND_SERVICE here
# (and the same in CapabilityBoundingSet), or keep the hub on a high port behind a proxy.
CapabilityBoundingSet=
ReadWritePaths=/var/lib/culse /etc/culse
RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX
MemoryMax=256M

[Install]
WantedBy=multi-user.target
EOF
    fi
    systemctl daemon-reload
    systemctl enable --now "$BIN_NAME"
    echo "Installed and started ${BIN_NAME} via systemd."
    hub_notes
elif [ "$INIT_SYS" = "openrc" ]; then
    SVC="/etc/init.d/${BIN_NAME}"
    if [ "$ROLE" = "agent" ]; then
        cat > "$SVC" <<'EOF'
#!/sbin/openrc-run

name="culse-agent"
description="culse monitoring agent (outbound telemetry only)"
command="/usr/local/bin/culse-agent"
command_user="culse:culse"
pidfile="/run/${RC_SVCNAME}.pid"

# This script runs as root, so agent.env is read as data and never sourced.
culse_hub="$(sed -n 's/^CULSE_HUB=//p' /etc/culse/agent.env 2>/dev/null | head -n 1)"
case "$culse_hub" in
    ws://?*|wss://?*) ;;
    *) culse_hub="" ;;
esac
case "$culse_hub" in
    *[!A-Za-z0-9._~:/?@%+=,-]*) culse_hub="" ;;
esac

command_args="--hub ${culse_hub} --token-file /etc/culse/agent.token"

if command -v supervise-daemon >/dev/null 2>&1; then
    supervisor="supervise-daemon"
    respawn_delay=5
else
    command_background="yes"
fi

depend() {
    need net
    after firewall
}

start_pre() {
    if [ -z "$culse_hub" ]; then
        eerror "CULSE_HUB in /etc/culse/agent.env is missing or not a plain ws:// or wss:// URL"
        return 1
    fi
}
EOF
    else
        cat > "$SVC" <<'EOF'
#!/sbin/openrc-run

name="culse-hub"
description="culse monitoring hub"
command="/usr/local/bin/culse-hub"
command_args="-c /etc/culse/culse.ini"
command_user="culse:culse"
pidfile="/run/${RC_SVCNAME}.pid"
# The hub logs to stderr, and the first start prints the generated admin password there, so the
# log is private to the service. OpenRC does not rotate it: add a logrotate rule with
# copytruncate for /var/log/culse-hub.log on long-lived hosts.
output_log="/var/log/culse-hub.log"
error_log="/var/log/culse-hub.log"

if command -v supervise-daemon >/dev/null 2>&1; then
    supervisor="supervise-daemon"
    respawn_delay=5
else
    command_background="yes"
fi

depend() {
    need net
    after firewall
}

start_pre() {
    checkpath --file --owner culse:culse --mode 0600 /var/log/culse-hub.log
}
EOF
    fi
    chmod 0755 "$SVC"
    rc-update add "$BIN_NAME" default
    rc-service "$BIN_NAME" restart
    echo "Installed and started ${BIN_NAME} via OpenRC."
    hub_notes
else
    echo "Unsupported --init: $INIT_SYS" >&2
    exit 2
fi
