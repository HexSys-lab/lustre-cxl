#!/usr/bin/env bash
# lustre-testbed.sh — Phase 3: Recreate loop images, mount Lustre testbed,
#                     clear ZFS quotas, and verify the filesystem.
#
# Steps:
#   1. Create sparse image files  (mdt1=20G, mdt2=20G, ost1=50G)
#   2. Attach each image to a free loop device via losetup -fP
#   3. Resolve which loop device was assigned to each image
#   4. Run llmount.sh with the resolved device names
#   5. Basic filesystem verification  (df -h, lfs df -h)
#   6. Clear ZFS quotas on all datasets
#   7. Final lfs df -h
#
# Usage:
#   sudo bash lustre-testbed.sh
#
# The loop device resolution is DYNAMIC — nothing is hardcoded.
# ---------------------------------------------------------------------------
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "${SCRIPT_DIR}/lustre-env.sh"

# ---------------------------------------------------------------------------
# Logging
# ---------------------------------------------------------------------------
sudo mkdir -p "$LOG_DIR"
LOG_FILE="${LOG_DIR}/testbed-${LOG_TS}.log"
exec > >(sudo tee -a "$LOG_FILE") 2>&1

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------
log()  { echo "[$(date '+%H:%M:%S')] $*"; }
die()  { echo "[$(date '+%H:%M:%S')] FATAL: $*" >&2; exit 1; }

# resolve_loop <image_path> — print the loop device backing <image_path>,
# or die if the image isn't attached.
resolve_loop() {
    local img="$1"
    local dev
    dev=$(sudo losetup -j "$img" 2>/dev/null | awk -F: '{print $1}')
    if [[ -z "$dev" ]]; then
        die "Could not resolve loop device for $img — was losetup -fP successful?"
    fi
    echo "$dev"
}

log "=========================================================="
log "  LUSTRE TESTBED SETUP  —  host: ${HOSTNAME_SHORT}"
log "=========================================================="
log "  Log: ${LOG_FILE}"
log "=========================================================="

# ---------------------------------------------------------------------------
# 1. Create sparse image files
# ---------------------------------------------------------------------------
log "--- Step 1/7: Create image files"

log "  ${MDT1_IMG}  (${MDT1_SIZE})"
sudo truncate -s "$MDT1_SIZE" "$MDT1_IMG"

log "  ${MDT2_IMG}  (${MDT2_SIZE})"
sudo truncate -s "$MDT2_SIZE" "$MDT2_IMG"

log "  ${OST1_IMG}  (${OST1_SIZE})"
sudo truncate -s "$OST1_SIZE" "$OST1_IMG"

# ---------------------------------------------------------------------------
# 2. Attach images to loop devices
# ---------------------------------------------------------------------------
log "--- Step 2/7: Attach images to loop devices"
# -f picks the next free device, -P scans partitions
sudo losetup -fP "$MDT1_IMG"
sudo losetup -fP "$MDT2_IMG"
sudo losetup -fP "$OST1_IMG"

# ---------------------------------------------------------------------------
# 3. Resolve loop devices dynamically
# ---------------------------------------------------------------------------
log "--- Step 3/7: Resolve loop device assignments"
MDSDEV1=$(resolve_loop "$MDT1_IMG")
MDSDEV2=$(resolve_loop "$MDT2_IMG")
OSTDEV1=$(resolve_loop "$OST1_IMG")

log "  MDSDEV1 = ${MDSDEV1}  (${MDT1_IMG})"
log "  MDSDEV2 = ${MDSDEV2}  (${MDT2_IMG})"
log "  OSTDEV1 = ${OSTDEV1}  (${OST1_IMG})"

# Sanity: all three must be different devices
if [[ "$MDSDEV1" == "$MDSDEV2" || "$MDSDEV1" == "$OSTDEV1" || "$MDSDEV2" == "$OSTDEV1" ]]; then
    die "Loop device collision: MDSDEV1=${MDSDEV1} MDSDEV2=${MDSDEV2} OSTDEV1=${OSTDEV1}"
fi

# Confirm they exist as block devices
for dev in "$MDSDEV1" "$MDSDEV2" "$OSTDEV1"; do
    [[ -b "$dev" ]] || die "Expected block device not found: $dev"
done

# Print current losetup state for the log
log "  Current losetup attachments for our images:"
sudo losetup -a | grep -E '/var/tmp/(mdt1|mdt2|ost1)\.img' || true

# ---------------------------------------------------------------------------
# 4. llmount.sh
# ---------------------------------------------------------------------------
log "--- Step 4/7: llmount.sh"
[[ -x "$LLMOUNT_SH" ]] || die "$LLMOUNT_SH not found or not executable"

log "  MDSCOUNT=${MDSCOUNT} OSTCOUNT=${OSTCOUNT} FSTYPE=${FSTYPE}"
log "  MDSDEV1=${MDSDEV1} MDSDEV2=${MDSDEV2} OSTDEV1=${OSTDEV1}"

sudo MDSCOUNT="$MDSCOUNT" \
     OSTCOUNT="$OSTCOUNT" \
     FSTYPE="$FSTYPE" \
     MDSDEV1="$MDSDEV1" \
     MDSDEV2="$MDSDEV2" \
     OSTDEV1="$OSTDEV1" \
     "$LLMOUNT_SH"

log "  llmount.sh complete"

# ---------------------------------------------------------------------------
# 5. Basic filesystem verification
# ---------------------------------------------------------------------------
log "--- Step 5/7: Filesystem verification"
log "  df -h /mnt/lustre:"
sudo df -h /mnt/lustre || log "  WARNING: df /mnt/lustre failed (non-fatal)"

log "  lfs df -h:"
sudo lfs df -h || log "  WARNING: lfs df -h failed (non-fatal)"

# ---------------------------------------------------------------------------
# 6. Clear ZFS quotas
# ---------------------------------------------------------------------------
log "--- Step 6/7: Clear ZFS quotas"

for ds in "$ZFS_MDT1" "$ZFS_MDT2" "$ZFS_OST1"; do
    if sudo zfs list "$ds" &>/dev/null; then
        log "  quota=none on $ds"
        sudo zfs set quota=none "$ds" || log "  WARNING: zfs set quota=none $ds failed"
    else
        log "  Dataset not found (skipping): $ds"
    fi
done

log "  Current quota values:"
sudo zfs get quota "$ZFS_MDT1" "$ZFS_MDT2" "$ZFS_OST1" || log "  WARNING: zfs get quota failed"

# ---------------------------------------------------------------------------
# 7. Final lfs df -h
# ---------------------------------------------------------------------------
log "--- Step 7/7: Final filesystem check"
sudo lfs df -h || log "  WARNING: final lfs df -h failed"

log "=========================================================="
log "  TESTBED SETUP COMPLETE"
log "  Log: ${LOG_FILE}"
log "=========================================================="
