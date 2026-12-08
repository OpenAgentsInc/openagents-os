#!/usr/bin/env bash
# Firm reason: 5 (thin verification wrapper invoking ./coax/bin/coax check/test/mutate across core/policy)
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
coax="${COAX:-$repo/coax/bin/coax}"

if [[ ! -x "$coax" ]]; then
  echo "error: missing Coax binary at $coax; run ./coax/build.sh first" >&2
  exit 2
fi

cd "$repo"

shopt -s nullglob

for policy in core/policy/*.coax core/agent/*.coax bare/llm/oaci_bare_security.coax; do
  echo "==> check: $policy"
  "$coax" check "$policy"
  echo "==> test: $policy"
  "$coax" test "$policy"
  echo "==> mutate: $policy"
  "$coax" mutate "$policy"
done

for unit in core/host/*.coax core/hal/*.coax; do
  echo "==> check: $unit"
  "$coax" check "$unit"
  echo "==> test: $unit"
  "$coax" test "$unit"
done

echo "ALL CHECKS & MUTATION GATES PASSED"
