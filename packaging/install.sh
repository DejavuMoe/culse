#!/bin/sh
# culse POSIX sh installer — supports Debian/Ubuntu (systemd) & Alpine (OpenRC)
# Zero bash dependency. Installs a single static binary under dedicated non-root user `culse`.
set -eu

ROLE="agent"
INIT_SYS="auto"
HUB_URL=""
TOKEN=""
BINARY_SRC=""
REPO="DejavuMoe/culse"
VERSION="latest"
INSTALL_DIR="/usr/local/bin"

usage() {
    cat <<EOF
Usage: $0 [OPTIONS]
  --role <agent|hub>         Component to install (default: agent)
  --hub <ws://|wss://url>    Hub WebSocket URL (required for agent)
  --token <token>            Node bearer token (required for agent)
  --init <auto|systemd|openrc> Service manager (default: auto)
  --binary <local-path>      Install from an already-downloaded static binary
  --version <tag|latest>     GitHub release tag (default: latest)
  -h, --help                 Show this help
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --role)    ROLE="$2"; shift 2 ;;
        --hub)     HUB_URL="$2"; shift 2 ;;
        --token)   TOKEN="$2"; shift 2 ;;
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

if [ "$ROLE" != "agent" ] && [ "$ROLE" != "hub" ]; then
    echo "Invalid --role: $ROLE (expected agent or hub)" >&2
    exit 2
fi

if [ "$ROLE" = "agent" ] && { [ -z "$HUB_URL" ] || [ -z "$TOKEN" ]; }; then
    echo "Agent installation requires --hub and --token." >&2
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

mkdir -p "$INSTALL_DIR" /etc/culse

if [ -n "$BINARY_SRC" ]; then
    cp "$BINARY_SRC" "${TARGET_BIN}.tmp"
else
    if [ "$VERSION" = "latest" ]; then
        DL_URL="https://github.com/${REPO}/releases/latest/download/${BIN_NAME}-linux-${ARCH}"
    else
        DL_URL="https://github.com/${REPO}/releases/download/${VERSION}/${BIN_NAME}-linux-${ARCH}"
    fi
    echo "Downloading ${DL_URL} ..."
    download_file "$DL_URL" "${TARGET_BIN}.tmp"
fi

chmod 0755 "${TARGET_BIN}.tmp"
mv "${TARGET_BIN}.tmp" "$TARGET_BIN"

if [ "$ROLE" = "agent" ]; then
    umask 077
    printf '%s\n' "$TOKEN" > /etc/culse/agent.token
    printf 'CULSE_HUB=%s\n' "$HUB_URL" > /etc/culse/agent.env
    chown culse:culse /etc/culse/agent.token /etc/culse/agent.env
    chmod 0600 /etc/culse/agent.token /etc/culse/agent.env
else
    mkdir -p /var/lib/culse
    chown culse:culse /var/lib/culse /etc/culse
    if [ ! -f /etc/culse/culse.ini ]; then
        cat > /etc/culse/culse.ini <<'INIEOF'
[hub]
listen_addr = 127.0.0.1
listen_port = 8080
site_title = culse
theme = green
globe_default_open = true
sqlite_path = /var/lib/culse/culse.db
secrets_file = /etc/culse/secrets.ini

[geoip]
mode = manual
mmdb_path = /var/lib/culse/GeoLite2-Country.mmdb

[alerts]
offline_grace_sec = 90
traffic_warn_pct = 85
expiry_warn_days = 7
INIEOF
        chown culse:culse /etc/culse/culse.ini
        chmod 0640 /etc/culse/culse.ini
    fi
fi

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
NoNewPrivileges=true
ProtectSystem=strict
ProtectHome=true
PrivateTmp=true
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
NoNewPrivileges=true
ProtectSystem=strict
ProtectHome=true
PrivateTmp=true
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
[ -r /etc/culse/agent.env ] && . /etc/culse/agent.env
command_args="--hub ${CULSE_HUB} --token-file /etc/culse/agent.token"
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
EOF
    fi
    chmod 0755 "$SVC"
    rc-update add "$BIN_NAME" default
    rc-service "$BIN_NAME" restart
    echo "Installed and started ${BIN_NAME} via OpenRC."
else
    echo "Unsupported --init: $INIT_SYS" >&2
    exit 2
fi
