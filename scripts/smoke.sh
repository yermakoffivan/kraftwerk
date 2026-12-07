#!/usr/bin/env bash
# Release smoke test: the server lifts its own entry point through the whole
# pipeline down to x86-64 assembly. Catches packages that build but cannot
# lift (e.g. a missing LLVM backend on a non-x86 host), which the lit suite
# does not cover in release builds (no Unicorn there).
#   scripts/smoke.sh PATH/TO/kraftwerk-server[.exe]
set -euo pipefail
server=$1

entry=$("$server" "$server" --tool=list_segments | awk '/^entry/ { sub(",", "", $2); print $2 }')
if [ -z "$entry" ]; then
  echo "smoke: no entry point reported for $server" >&2
  exit 1
fi

out=$("$server" "$server" --tool=lift --tool-args="{\"addr\":\"$entry\",\"view\":\"asm\"}" 2>&1)
if ! grep -q 'intel_syntax' <<<"$out" || grep -q '^error:' <<<"$out"; then
  echo "smoke: lifting the entry point $entry failed:" >&2
  head -20 <<<"$out" >&2
  exit 1
fi
echo "smoke: lifted entry point $entry to x86-64 assembly"
