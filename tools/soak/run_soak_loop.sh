#!/usr/bin/env bash
# Continuous soak driver for pacs_system (Tier A CI diagnostic & Tier B 24h Docker soak).
# Runs network_tests stress & resilience suites in a loop until SIGTERM/SIGINT.
set -euo pipefail

BUILD_DIR="${1:-build-soak}"
NET_BIN="${BUILD_DIR}/bin/network_tests"

if [[ ! -x "${NET_BIN}" ]]; then
  echo "Error: network_tests binary not found at ${NET_BIN}" >&2
  exit 2
fi

STOP=0
CHILD_PID=""
handle_stop() {
  STOP=1
  if [[ -n "${CHILD_PID}" ]]; then
    kill -TERM "${CHILD_PID}" 2>/dev/null || true
  fi
}
trap handle_stop TERM INT

run_step() {
  "$@" > /dev/null &
  CHILD_PID=$!
  local rc=0
  wait "${CHILD_PID}" || rc=$?
  CHILD_PID=""
  if [[ "${STOP}" -ne 0 ]]; then
    return 0
  fi
  return "${rc}"
}

ITER=0
while [[ "${STOP}" -eq 0 ]]; do
  ITER=$((ITER + 1))
  run_step "${NET_BIN}" "[stress],[tls]"
  if (( ITER % 5 == 0 )); then
    echo "[soak] completed ${ITER} iterations"
  fi
done

echo "[soak] clean shutdown after ${ITER} iterations"
exit 0
