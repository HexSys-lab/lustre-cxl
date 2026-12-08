#!/usr/bin/env bash
# lustre-cleanup.sh — Phase 1: Full Lustre teardown for a clean dev cycle.
#
# Performs (in order):
#   1. make clean  in the Lustre source tree
#   2. git stash   any uncommitted changes
#   3. llmountcleanup.sh  (twice — handles stubborn mounts)
#   4. Force-unmount any stray /mnt/lustre-mds2 mounts
#   5. Remove all /mnt/lustre* mount-point directories
#   6. Destroy every ZFS pool whose name starts with "lustre"
#   7. Detach loop devices backing the image files
#   8. Delete the image files
#   9. CXL reset  (--all --force; skipped if HAS_CXL=false or no /dev/dax0.0)
#
# Usage:
#   sudo bash lustre-cleanup.sh
#   sudo bash lustre-cleanup.sh --skip-cxl    # skip CXL reset even on CXL node
#
# Safe to re-run; every destructive step uses "|| true" for non-fatal errors.
# ---------------------------------------------------------------------------
set -uo pipefail    # -e intentionally omitted so "|| true" lines don't abort us

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "${SCRIPT_DIR}/lustre-env.sh"

# ---------------------------------------------------------------------------
# Logging setup
# ---------------------------------------------------------------------------
sudo mkdir -p "$LOG_DIR"
LOG_FILE="${LOG_DIR}/cleanup-${LOG_TS}.log"
exec > >(sudo tee -a "$LOG_FILE") 2>&1

SKIP_CXL=false
for arg in "$@"; do
    [[ "$arg" == "--skip-cxl" ]] && SKIP_CXL=true
done

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------
log() { echo "[$(date '+%H:%M:%S')] $*"; }
die() { echo "[$(date '+%H:%M:%S')] FATAL: $*" >&2; exit 1; }

log "=========================================================="
log "  LUSTRE CLEANUP  —  host: ${HOSTNAME_SHORT}"
log "=========================================================="
log "  Source:  ${LUSTRE_SRC}"
log "  Log:     ${LOG_FILE}"
log "=========================================================="

# ---------------------------------------------------------------------------
# 1. make clean
# ---------------------------------------------------------------------------
log "--- Step 1/9: make clean"
if [[ -f "${LUSTRE_SRC}/Makefile" ]]; then
    (cd "${LUSTRE_SRC}" && sudo make clean) || log "  WARNING: make clean exited non-zero (continuing)"
else
    log "  Skipped: no Makefile found at ${LUSTRE_SRC}"
fi

# ---------------------------------------------------------------------------
# 2. git stash
# ---------------------------------------------------------------------------
log "--- Step 2/9: git stash"
if [[ -d "${LUSTRE_SRC}/.git" ]]; then
    (cd "${LUSTRE_SRC}" && git stash) || log "  WARNING: git stash exited non-zero (continuing)"
else
    log "  Skipped: ${LUSTRE_SRC} is not a git repository"
fi

# ---------------------------------------------------------------------------
# 3. llmountcleanup.sh  (first pass)
# ---------------------------------------------------------------------------
log "--- Step 3/9: llmountcleanup.sh (first pass)"
if [[ -x "$LLMOUNTCLEANUP_SH" ]]; then
    sudo "$LLMOUNTCLEANUP_SH" || log "  First cleanup pass exited non-zero (non-fatal)"
else
    log "  WARNING: $LLMOUNTCLEANUP_SH not found or not executable — skipping"
fi

# Force-unmount any stray /mnt/lustre-mds2 mount left behind
log "--- Step 3b/9: Force-unmount /mnt/lustre-mds2 (if mounted)"
if mountpoint -q /mnt/lustre-mds2 2>/dev/null; then
    sudo umount -f /mnt/lustre-mds2 || log "  WARNING: umount /mnt/lustre-mds2 failed (non-fatal)"
else
    log "  Not mounted — nothing to do"
fi

# Second pass to catch anything the first pass missed
log "--- Step 3c/9: llmountcleanup.sh (second pass)"
if [[ -x "$LLMOUNTCLEANUP_SH" ]]; then
    sudo "$LLMOUNTCLEANUP_SH" || log "  Second cleanup pass exited non-zero (non-fatal)"
fi

# ---------------------------------------------------------------------------
# 4. Remove /mnt/lustre* mount-point directories
# ---------------------------------------------------------------------------
log "--- Step 4/9: Remove /mnt/lustre* directories"
# List before removing so the log is clear about what's being deleted
mapfile -t MNTDIRS < <(sudo find /mnt -maxdepth 1 -name 'lustre*' -type d 2>/dev/null || true)
if [[ ${#MNTDIRS[@]} -gt 0 ]]; then
    for d in "${MNTDIRS[@]}"; do
        log "  Removing: $d"
        sudo rm -rf "$d" || log "  WARNING: rm -rf $d failed (non-fatal)"
    done
else
    log "  No /mnt/lustre* directories found — nothing to do"
fi

# ---------------------------------------------------------------------------
# 5. Destroy Lustre ZFS pools
# ---------------------------------------------------------------------------
log "--- Step 5/9: Destroy ZFS pools matching ^lustre"
mapfile -t ZPOOLS < <(sudo zpool list -H -o name 2>/dev/null | grep -E '^lustre' || true)
if [[ ${#ZPOOLS[@]} -gt 0 ]]; then
    for pool in "${ZPOOLS[@]}"; do
        log "  Destroying pool: $pool"
        sudo zpool destroy "$pool" || log "  WARNING: zpool destroy $pool failed (non-fatal)"
    done
else
    log "  No Lustre ZFS pools found — nothing to do"
fi

# ---------------------------------------------------------------------------
# 6. Detach loop devices backing our image files
# ---------------------------------------------------------------------------
log "--- Step 6/9: Detach loop devices for mdt1/mdt2/ost1 images"
# Resolve which loop devices are attached to our specific images, then detach
# each one individually.  Avoids accidentally detaching unrelated loop devices.
declare -a LODEVS=()
for img in "$MDT1_IMG" "$MDT2_IMG" "$OST1_IMG"; do
    dev=$(sudo losetup -j "$img" 2>/dev/null | awk -F: '{print $1}')
    if [[ -n "$dev" ]]; then
        LODEVS+=("$dev")
    fi
done

# Also catch any loop device that losetup -a reports for these images
# (handles cases where losetup -j misses them due to deleted-file backing)
mapfile -a LODEVS_EXTRA < <(
    sudo losetup -a 2>/dev/null \
        | awk -F: '/\/var\/tmp\/(mdt1|mdt2|ost1)\.img/ {print $1}' \
        || true
)
# Merge and deduplicate
ALL_LODEVS=($(printf '%s\n' "${LODEVS[@]}" "${LODEVS_EXTRA[@]}" | sort -u))

if [[ ${#ALL_LODEVS[@]} -gt 0 ]]; then
    for dev in "${ALL_LODEVS[@]}"; do
        log "  Detaching: $dev"
        sudo losetup -d "$dev" || log "  WARNING: losetup -d $dev failed (non-fatal)"
    done
else
    log "  No matching loop devices found — nothing to detach"
fi

# ---------------------------------------------------------------------------
# 7. Delete image files
# ---------------------------------------------------------------------------
log "--- Step 7/9: Delete image files"
for img in "$MDT1_IMG" "$MDT2_IMG" "$OST1_IMG"; do
    if [[ -f "$img" ]]; then
        log "  Deleting: $img"
        sudo rm -f "$img" || log "  WARNING: rm $img failed (non-fatal)"
    else
        log "  Not found (already gone): $img"
    fi
done

# ---------------------------------------------------------------------------
# 8. CXL reset
# ---------------------------------------------------------------------------
log "--- Step 8/9: CXL reset"

if [[ "$SKIP_CXL" == true ]]; then
    log "  Skipped (--skip-cxl flag was passed)"
elif [[ "$HAS_CXL" != true ]]; then
    log "  Skipped (HAS_CXL=false for host ${HOSTNAME_SHORT})"
elif [[ ! -e /dev/dax0.0 ]]; then
    log "  Skipped (/dev/dax0.0 not present — no CXL hardware detected)"
elif [[ ! -x "$CXL_RESET_BIN" ]]; then
    log "  WARNING: $CXL_RESET_BIN not found or not executable — skipping"
else
    log "  Running: sudo $CXL_RESET_BIN --all --force"
    # --all   zeroes the entire 2 MB CXL region (not just the header)
    # --force skips the interactive 'yes' confirmation prompt
    sudo "$CXL_RESET_BIN" --all --force \
        || log "  WARNING: cxl_reset exited non-zero (non-fatal)"
fi

# ---------------------------------------------------------------------------
# Done
# ---------------------------------------------------------------------------
log "--- Step 9/9: Cleanup complete"
log "  Log written to: ${LOG_FILE}"
