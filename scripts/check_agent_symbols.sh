#!/bin/sh
# Security invariant gate: culse-agent must never invoke external shells or processes.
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

FORBIDDEN_REGEX='(^|[[:space:]])(system|popen|execl|execle|execlp|execv|execve|execvp|execvpe|fexecve|posix_spawn|posix_spawnp|fork|vfork)(@|$)'

fail=0

# Check undefined/referenced symbols in the binary itself
if command -v nm >/dev/null 2>&1; then
  # For dynamic binaries: inspect undefined symbols; for static binaries: inspect defined/undefined symbols
  if nm -u "$BIN" >/dev/null 2>&1; then
    HITS=$(nm -u "$BIN" 2>/dev/null | awk '{print $NF}' | grep -E "$FORBIDDEN_REGEX" || true)
    if [ -n "$HITS" ]; then
      echo "FAIL: forbidden process-execution symbol(s) in $BIN (undefined):" >&2
      echo "$HITS" >&2
      fail=1
    fi
  fi
  # For static unstripped binaries, check linked-in libc symbols as well
  STATIC_HITS=$(nm "$BIN" 2>/dev/null | awk '$2 ~ /^[TUW]$/ {print $3}' | grep -E "$FORBIDDEN_REGEX" || true)
  if [ -n "$STATIC_HITS" ]; then
    echo "FAIL: forbidden process-execution symbol(s) linked into $BIN:" >&2
    echo "$STATIC_HITS" >&2
    fail=1
  fi
fi

# Also check each object file directly (works even if binary was stripped)
for obj in "$@"; do
  if [ -f "$obj" ] && command -v nm >/dev/null 2>&1; then
    OBJ_HITS=$(nm -u "$obj" 2>/dev/null | awk '{print $NF}' | grep -E "$FORBIDDEN_REGEX" || true)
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

echo "PASS: $BIN contains zero forbidden exec/popen/system/fork symbols."
