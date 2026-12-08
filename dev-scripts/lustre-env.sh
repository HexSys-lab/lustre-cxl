#!/usr/bin/env bash
# lustre-env.sh — Machine-specific configuration for Lustre dev-cycle scripts.
#
# SOURCE this file, do not execute it directly:
#   source "$(dirname "${BASH_SOURCE[0]}")/lustre-env.sh"
#
# Supported machines:
#   lustre-cxl-debugging   /home/cc/lustre-work-local    (CXL node)
#   s6                     /home/user/lustre-work-local
#   s7                     /home/user/lustre-work-local  (fill in FIXME below)
# ---------------------------------------------------------------------------

HOSTNAME_SHORT=$(hostname -s)

case "$HOSTNAME_SHORT" in

    lustre-cxl-debugging)
        LUSTRE_USER="cc"
        LUSTRE_SRC="/home/${LUSTRE_USER}/lustre-work-local"
        CONFIGURE_ARGS=(
            --enable-server
            "--with-linux=/usr/src/kernels/$(uname -r)"
            --with-zfs=/home/cc/zfs-2.3.3
            --disable-ldiskfs
        )
        HAS_CXL=true   # /dev/dax0.0 expected; set false to skip cxl_reset
        ;;

    s6)
        LUSTRE_USER="user"
        LUSTRE_SRC="/home/${LUSTRE_USER}/lustre-work-local"
        CONFIGURE_ARGS=(
            --enable-server
            --with-linux=/home/user/kernel/linux-5.14.0-601.el9
            --with-zfs=/home/user/zfs-2.3.3
            --disable-ldiskfs
        )
        HAS_CXL=false
        ;;

    s7)
        LUSTRE_USER="user"
        LUSTRE_SRC="/home/${LUSTRE_USER}/lustre-work-local"
        CONFIGURE_ARGS=(
            --enable-server
            --with-linux=/home/user/kernel/linux-5.14.0-601.el9
            --with-zfs=/home/user/zfs-2.3.3
            --disable-ldiskfs
        )
        HAS_CXL=false
        ;;

    *)
        echo "ERROR [lustre-env.sh]: Unknown host '${HOSTNAME_SHORT}'." >&2
        echo "  Add a case block for this machine in lustre-env.sh." >&2
        exit 1
        ;;
esac

# ---------------------------------------------------------------------------
# Validate FIXME placeholders weren't left in
# ---------------------------------------------------------------------------
for arg in "${CONFIGURE_ARGS[@]}"; do
    if [[ "$arg" == FIXME* ]]; then
        echo "ERROR [lustre-env.sh]: Unconfigured placeholder in CONFIGURE_ARGS: $arg" >&2
        echo "  Edit lustre-env.sh and fill in the correct value for host '${HOSTNAME_SHORT}'." >&2
        exit 1
    fi
done

# ---------------------------------------------------------------------------
# Shared paths (identical across all machines)
# ---------------------------------------------------------------------------
MDT1_IMG="/var/tmp/mdt1.img"
MDT2_IMG="/var/tmp/mdt2.img"
OST1_IMG="/var/tmp/ost1.img"

MDT1_SIZE="20G"
MDT2_SIZE="20G"
OST1_SIZE="50G"

MDSCOUNT=2
OSTCOUNT=1
FSTYPE=zfs

LLMOUNT_SH="/usr/lib64/lustre/tests/llmount.sh"
LLMOUNTCLEANUP_SH="/usr/lib64/lustre/tests/llmountcleanup.sh"

# The binary is cxl_reset (not cxl_reseet — that name in old scripts was a typo)
CXL_RESET_BIN="${LUSTRE_SRC}/tools/cxl_reset"

# ZFS dataset names created by llmount.sh (used for quota cleanup)
ZFS_MDT1="lustre-mdt1/mdt1"
ZFS_MDT2="lustre-mdt2/mdt2"
ZFS_OST1="lustre-ost1/ost1"

# ---------------------------------------------------------------------------
# Logging
# ---------------------------------------------------------------------------
LOG_DIR="/var/log/lustre-dev"
# LOG_FILE is set by each script after mkdir-ing LOG_DIR, so they can name
# it with their own phase label.  We define the timestamp here so all
# scripts in one invocation share the same timestamp.
LOG_TS=$(date +%Y%m%d_%H%M%S)
