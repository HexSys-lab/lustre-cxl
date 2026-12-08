#!/usr/bin/env bash
# lustre-dev-cycle.sh — Master orchestrator for the full Lustre dev cycle.
#
# Runs all three phases in sequence:
#   Phase 1 — lustre-cleanup.sh   (teardown everything)
#   Phase 2 — lustre-build.sh     (pull, configure, build, install)
#   Phase 3 — lustre-testbed.sh   (recreate images, mount, verify)
#
# Each phase script logs to its own file under /var/log/lustre-dev/.
# This master script also writes a summary log.
#
# Usage:
#   sudo bash lustre-dev-cycle.sh [options]
#
# Options:
#   --skip-pull     Pass through to lustre-build.sh  (skip git pull)
#   --skip-cxl      Pass through to lustre-cleanup.sh (skip CXL reset)
#   --only-cleanup  Run Phase 1 only
#   --only-build    Run Phase 2 only  (skips cleanup and testbed)
#   --only-testbed  Run Phase 3 only  (skips cleanup and build)
#   --help          Show this help
#
# Recommended tmux invocation (unattended, log visible in pane):
#   tmux new-session -d -s lustre 'sudo bash ~/lustre-dev-scripts/lustre-dev-cycle.sh 2>&1 | tee /tmp/lustre-dev-cycle.log; bash'
#
# To attach and watch:
#   tmux attach -t lustre
#
# To run in an existing tmux window:
#   sudo bash ~/lustre-dev-scripts/lustre-dev-cycle.sh | tee /tmp/lustre-cycle.log
# ---------------------------------------------------------------------------
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "${SCRIPT_DIR}/lustre-env.sh"

# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------
RUN_CLEANUP=true
RUN_BUILD=true
RUN_TESTBED=true
CLEANUP_EXTRA_ARGS=()
BUILD_EXTRA_ARGS=()

for arg in "$@"; do
    case "$arg" in
        --skip-pull)    BUILD_EXTRA_ARGS+=(--skip-pull) ;;
        --skip-cxl)     CLEANUP_EXTRA_ARGS+=(--skip-cxl) ;;
        --only-cleanup) RUN_BUILD=false; RUN_TESTBED=false ;;
        --only-build)   RUN_CLEANUP=false; RUN_TESTBED=false ;;
        --only-testbed) RUN_CLEANUP=false; RUN_BUILD=false ;;
        --help|-h)
            grep '^#' "$0" | head -30 | sed 's/^# \?//'
            exit 0
            ;;
        *) echo "Unknown option: $arg" >&2; exit 1 ;;
    esac
done

# ---------------------------------------------------------------------------
# Logging
# ---------------------------------------------------------------------------
sudo mkdir -p "$LOG_DIR"
MASTER_LOG="${LOG_DIR}/master-${LOG_TS}.log"
exec > >(sudo tee -a "$MASTER_LOG") 2>&1

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------
log()  { echo "[$(date '+%H:%M:%S')] $*"; }
die()  { echo "[$(date '+%H:%M:%S')] FATAL: $*" >&2; exit 1; }

# run_phase <label> <script> [extra args...]
run_phase() {
    local label="$1"; shift
    local script="$1"; shift
    log ""
    log "##########################################################"
    log "##  PHASE: ${label}"
    log "##########################################################"
    local t0=$SECONDS
    sudo bash "$script" "$@"
    local elapsed=$(( SECONDS - t0 ))
    log "##  PHASE DONE: ${label}  (${elapsed}s)"
}

log "=========================================================="
log "  LUSTRE DEV CYCLE  —  host: ${HOSTNAME_SHORT}"
log "  Phases: cleanup=${RUN_CLEANUP} build=${RUN_BUILD} testbed=${RUN_TESTBED}"
log "  Master log: ${MASTER_LOG}"
log "  Start: $(date)"
log "=========================================================="

CYCLE_START=$SECONDS

# ---------------------------------------------------------------------------
# Phase 1: Cleanup
# ---------------------------------------------------------------------------
if [[ "$RUN_CLEANUP" == true ]]; then
    run_phase "Cleanup" "${SCRIPT_DIR}/lustre-cleanup.sh" "${CLEANUP_EXTRA_ARGS[@]}"
else
    log "Phase 1 (Cleanup) skipped."
fi

# ---------------------------------------------------------------------------
# Phase 2: Build
# ---------------------------------------------------------------------------
if [[ "$RUN_BUILD" == true ]]; then
    run_phase "Build" "${SCRIPT_DIR}/lustre-build.sh" "${BUILD_EXTRA_ARGS[@]}"
else
    log "Phase 2 (Build) skipped."
fi

# ---------------------------------------------------------------------------
# Phase 3: Testbed
# ---------------------------------------------------------------------------
if [[ "$RUN_TESTBED" == true ]]; then
    run_phase "Testbed" "${SCRIPT_DIR}/lustre-testbed.sh"
else
    log "Phase 3 (Testbed) skipped."
fi

TOTAL=$(( SECONDS - CYCLE_START ))
log ""
log "=========================================================="
log "  DEV CYCLE COMPLETE"
log "  Total time: ${TOTAL}s  ($(( TOTAL / 60 ))m $(( TOTAL % 60 ))s)"
log "  Logs in: ${LOG_DIR}/"
log "  End: $(date)"
log "=========================================================="
