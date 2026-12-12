#!/usr/bin/env bash
# Clone pinned kcenon dependencies into parent directory for standalone/soak builds.
# Mirrors .github/actions/checkout-kcenon-deps/action.yml for IEC 62304 SOUP traceability.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PARENT_DIR="$(cd "${REPO_ROOT}/.." && pwd)"
PATCH_ROOT="${REPO_ROOT}/.github/actions/checkout-kcenon-deps/patches"

clone_pinned() {
  local name="$1"
  local sha="$2"
  local dest="${PARENT_DIR}/${name}"
  if [[ -d "${dest}/.git" ]]; then
    return 0
  fi
  echo "[soak-setup] Cloning kcenon/${name} at ${sha}"
  git init "${dest}" >/dev/null
  git -C "${dest}" fetch --depth 1 "https://github.com/kcenon/${name}.git" "${sha}"
  git -C "${dest}" checkout FETCH_HEAD
  if [[ -d "${PATCH_ROOT}/${name}" ]]; then
    for patch in "${PATCH_ROOT}/${name}"/*.patch; do
      [[ -e "${patch}" ]] || continue
      echo "[soak-setup] Applying $(basename "${patch}") to ${name}"
      git -C "${dest}" apply --cached "${patch}"
      git -C "${dest}" checkout -- .
    done
  fi
}

clone_pinned common_system     '47be5fd27650f0ebfa2d029ebed35a1c262e55c4'
clone_pinned container_system  'fa56dc5ed77df9cea2dce1bebd4aec75bd91916d'
clone_pinned thread_system     '6dd5c9e8c224fcd177560623cd7eccad6415f3e4'
clone_pinned logger_system     'f119ecd698fb5a8b25dd730647b9d038034aad5a'
clone_pinned monitoring_system 'da708abbb46d428dfee9373dbd57962ad8ea846d'
clone_pinned network_system    '093691d9523265d672880e2cb7c0ea0e4463a8f8'
clone_pinned database_system   '593a18a7158d5707b8f589c0dae75d6b2ddad931'
