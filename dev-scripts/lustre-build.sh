#!/usr/bin/env bash
# lustre-build.sh — Phase 2: Pull latest code, configure, build, and install Lustre.
#
# Steps:
#   1. git pull  (with optional stash pop from a prior cleanup)
#   2. sudo sh autogen.sh
#   3. sudo ./configure  (machine-specific args from lustre-env.sh)
#   4. make -j$(nproc)
#   5. sudo make install
#   6. sudo depmod -a
#
# Usage:
#   bash lustre-build.sh               # normal build
#   bash lustre-build.sh --skip-pull   # rebuild without pulling (useful after local edits)
#
# Note: configure and install require root; the build itself does not.
# ---------------------------------------------------------------------------
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "${SCRIPT_DIR}/lustre-env.sh"

# ---------------------------------------------------------------------------
# Logging
# ---------------------------------------------------------------------------
sudo mkdir -p "$LOG_DIR"
LOG_FILE="${LOG_DIR}/build-${LOG_TS}.log"
exec > >(sudo tee -a "$LOG_FILE") 2>&1

SKIP_PULL=false
for arg in "$@"; do
    [[ "$arg" == "--skip-pull" ]] && SKIP_PULL=true
done

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------
log()  { echo "[$(date '+%H:%M:%S')] $*"; }
die()  { echo "[$(date '+%H:%M:%S')] FATAL: $*" >&2; exit 1; }

log "=========================================================="
log "  LUSTRE BUILD  —  host: ${HOSTNAME_SHORT}"
log "=========================================================="
log "  Source:  ${LUSTRE_SRC}"
log "  CPUs:    $(nproc)"
log "  Log:     ${LOG_FILE}"
log "=========================================================="

[[ -d "$LUSTRE_SRC" ]] || die "Source directory not found: ${LUSTRE_SRC}"
cd "$LUSTRE_SRC"

# ---------------------------------------------------------------------------
# 1. git pull
# ---------------------------------------------------------------------------
if [[ "$SKIP_PULL" == true ]]; then
    log "--- Step 1/6: git pull (skipped via --skip-pull)"
else
    log "--- Step 1/6: git pull"
    # Pop any stash left by a preceding lustre-cleanup.sh run
    if git stash list | grep -q .; then
        log "  Found stashed changes — popping stash before pull"
        git stash pop || log "  WARNING: stash pop failed; continuing with pull anyway"
    fi
    git pull
    log "  git pull complete"
fi

# ---------------------------------------------------------------------------
# 2. autogen.sh
# ---------------------------------------------------------------------------
log "--- Step 2/6: sudo sh autogen.sh"
sudo sh autogen.sh
log "  autogen.sh complete"

# ---------------------------------------------------------------------------
# 3. configure
# ---------------------------------------------------------------------------
log "--- Step 3/6: sudo ./configure"
log "  Args: ${CONFIGURE_ARGS[*]}"
sudo ./configure "${CONFIGURE_ARGS[@]}"
log "  configure complete"

# ---------------------------------------------------------------------------
# 4. make -j$(nproc)
# ---------------------------------------------------------------------------
NCPU=$(nproc)
log "--- Step 4/6: make -j${NCPU}"
make -j"${NCPU}"
log "  make complete"

# ---------------------------------------------------------------------------
# 5. sudo make install
# ---------------------------------------------------------------------------
log "--- Step 5/6: sudo make install"
sudo make install
log "  make install complete"

# ---------------------------------------------------------------------------
# 6. depmod -a
# ---------------------------------------------------------------------------
log "--- Step 6/6: sudo depmod -a"
sudo depmod -a
log "  depmod complete"

log "=========================================================="
log "  BUILD COMPLETE"
log "  Log: ${LOG_FILE}"
log "=========================================================="
