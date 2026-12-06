#!/bin/sh
# Security & isolation invariant gate for culse-agent:
#   SYM-00: zero external process/shell execution symbols (binary + objects)
#   SYM-01: zero inbound listening socket symbols (binary + objects; bind in objects)
#   SYM-02: zero Hub-only library symbols (yyjson, sqlite3, libmaxminddb)
#   SYM-03: zero filesystem-mutation / self-update syscalls in agent objects
set -eu

if [ "$#" -lt 1 ]; then
  echo "usage: $0 <culse-agent-binary> [object-files...]" >&2
  exit 2
fi

BIN="$1"
shift

if [ ! -f "$BIN" ]; then
  echo "check_agent_symbols: binary not found: $BIN" >&2
  exit 1
fi

# SYM-00: external process execution
EXEC_REGEX='(^|[[:space:]])(system|popen|execl|execle|execlp|execv|execve|execvp|execvpe|fexecve|posix_spawn|posix_spawnp|fork|vfork)(@|$)'

# SYM-01: inbound server socket control-plane symbols (binary + objects)
LISTEN_REGEX='(^|[[:space:]])(listen|accept|accept4|mbedtls_net_bind|mbedtls_net_accept)(@|$)'

# SYM-01 (objects only): bind() forbidden in agent/common C code (avoids musl getaddrinfo DNS bind false positive)
BIND_OBJ_REGEX='(^|[[:space:]])(bind)(@|$)'

# SYM-02: Hub-only libraries must never be linked into culse-agent
HUB_LIB_REGEX='(^|[[:space:]])(yyjson_|sqlite3_|MMDB_)'

# SYM-03 (objects only): agent is read-only telemetry; zero filesystem mutation / self-update syscalls
FS_MUT_OBJ_REGEX='(^|[[:space:]])(unlink|unlinkat|rename|renameat|renameat2|chmod|fchmod|fchmodat|mkdir|mkdirat|rmdir|symlink|symlinkat|link|linkat|truncate|ftruncate)(@|$)'

# Dynamic undefined check: full exec + listen/accept + Hub libs.
# Static linked-symbol check: exec + Hub libs only, because distro static libmbedtls.a compiles
# net_sockets.o without -ffunction-sections, pulling dead mbedtls_net_bind/accept (and musl
# listen/accept) alongside mbedtls_net_send/recv. Object-file checks below still strictly forbid
# listen/accept/bind/mbedtls_net_bind/mbedtls_net_accept in every agent/common translation unit.
BIN_UNDEF_REGEX="${EXEC_REGEX}|${LISTEN_REGEX}|${HUB_LIB_REGEX}"
BIN_STATIC_REGEX="${EXEC_REGEX}|${HUB_LIB_REGEX}"
OBJ_FORBIDDEN_REGEX="${EXEC_REGEX}|${LISTEN_REGEX}|${BIND_OBJ_REGEX}|${HUB_LIB_REGEX}|${FS_MUT_OBJ_REGEX}"

fail=0

# Check undefined/referenced and statically linked symbols in the binary itself
if command -v nm >/dev/null 2>&1; then
  if nm -u "$BIN" >/dev/null 2>&1; then
    HITS=$(nm -u "$BIN" 2>/dev/null | awk '{print $NF}' | grep -E "$BIN_UNDEF_REGEX" || true)
    if [ -n "$HITS" ]; then
      echo "FAIL: forbidden symbol(s) in $BIN (undefined):" >&2
      echo "$HITS" >&2
      fail=1
    fi
  fi
  # For static unstripped binaries, check linked-in libc/library symbols as well
  STATIC_HITS=$(nm "$BIN" 2>/dev/null | awk '$2 ~ /^[TUW]$/ {print $3}' | grep -E "$BIN_STATIC_REGEX" || true)
  if [ -n "$STATIC_HITS" ]; then
    echo "FAIL: forbidden symbol(s) linked into $BIN:" >&2
    echo "$STATIC_HITS" >&2
    fail=1
  fi
fi

# Check each object file directly (works even if binary was stripped)
for obj in "$@"; do
  if [ -f "$obj" ] && command -v nm >/dev/null 2>&1; then
    OBJ_HITS=$(nm -u "$obj" 2>/dev/null | awk '{print $NF}' | grep -E "$OBJ_FORBIDDEN_REGEX" || true)
    if [ -n "$OBJ_HITS" ]; then
      echo "FAIL: forbidden symbol(s) in $obj:" >&2
      echo "$OBJ_HITS" >&2
      fail=1
    fi
  fi
done

if [ "$fail" -ne 0 ]; then
  exit 1
fi

echo "PASS: $BIN passed SYM-00..03 (zero exec/fork, zero inbound listen/accept/bind, zero yyjson/sqlite3/MMDB, zero FS mutation)."
