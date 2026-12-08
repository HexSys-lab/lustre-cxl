#!/bin/bash
#
# CXL read-offload -- correctness check.
#
# A served-from-CXL stat must return the SAME attributes as the owner would.
# This stats a pinned file with the offload OFF (reference) and then ON, many
# times, and fails if any served stat disagrees -- and confirms via the client
# counter that the reads were actually served by a non-owner MDT (not just the
# owner). Uses a NON-empty file so the size/glimpse path is exercised, not only
# the trivial empty-file case.
#
# Run from a Lustre client (no mpirun needed).
#   env MDS_HOSTS="s6 s7" SSH_USER=user REMOTE_SUDO_PASSWORD=user \
#       LUSTRE=/mnt/lustre ./verify_correctness.sh
# ---------------------------------------------------------------------------
set -u

MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}
SSH_USER=${SSH_USER:-user}
REMOTE_SUDO_PASSWORD=${REMOTE_SUDO_PASSWORD:-user}
CLIENT_SUDO_PASSWORD=${CLIENT_SUDO_PASSWORD:-$REMOTE_SUDO_PASSWORD}
LUSTRE=${LUSTRE:-/mnt/lustre}
HOT=${HOT:-$LUSTRE/cxl-ro-hot}
LOOPS=${LOOPS:-200}

set_mds(){ local h; for h in $MDS_HOSTS; do
	ssh "$SSH_USER@$h" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' sh -c 'echo $2 > /sys/module/obdclass/parameters/$1'" 2>/dev/null
done; }
set_cli(){ printf '%s\n' "$CLIENT_SUDO_PASSWORD" | sudo -S -p '' sh -c "echo $3 > /sys/module/$1/parameters/$2"; }
# Compare the unambiguous inode attrs: raw-mode, size, uid, gid, nlink. (size is
# the key check -- it exercises the glimpse path on a served, EA-less reply.)
# mtime/ctime are intentionally excluded: for a regular file they can come from
# the OST glimpse vs the MDS record and differ benignly, which would be a flaky
# false-positive in a correctness gate.
sig(){ stat -c '%f %s %u %g %h' "$1"; }
route_served(){ awk -F'served=' '{print $2+0}' /sys/module/lmv/parameters/cxl_meta_route_stats 2>/dev/null; }

command -v lfs >/dev/null || { echo "run on a Lustre client"; exit 2; }

echo "[setup] pinned non-empty file on MDT0 ..."
sudo lfs mkdir -i 0 "$HOT" 2>/dev/null; sudo chown "$(id -un)" "$HOT"
F="$HOT/verify.dat"
# enable publish so the record exists; create the file (4 KiB, non-empty)
set_mds cxl_meta_publish 1
set_mds cxl_meta_serve   1
set_mds cxl_xattr_perf_debug 1
dd if=/dev/urandom of="$F" bs=1024 count=4 conv=fsync >/dev/null 2>&1
echo "  $F  ->  MDT$(lfs getstripe -m "$F" 2>/dev/null)"

echo "[ref] stat with offload OFF ..."
set_cli lustre cxl_meta_lockless_stat 0
set_cli lmv    cxl_meta_route         0
sudo lctl set_param 'ldlm.namespaces.*mdc*.lru_size=clear' >/dev/null 2>&1
REF=$(sig "$F"); echo "  ref = [$REF]"

echo "[test] stat $LOOPS times with offload ON (lockless + route) ..."
set_cli lustre cxl_meta_lockless_stat 1
set_cli lmv    cxl_meta_route_pct     100
set_cli lmv    cxl_meta_route         1
before=$(route_served); fails=0 i=0
while [ "$i" -lt "$LOOPS" ]; do
	# clear the lock cache periodically so stats keep reaching the MDS
	[ $(( i % 20 )) -eq 0 ] && sudo lctl set_param 'ldlm.namespaces.*mdc*.lru_size=clear' >/dev/null 2>&1
	s=$(sig "$F")
	if [ "$s" != "$REF" ]; then
		echo "  MISMATCH on iter $i: got [$s] want [$REF]"; fails=$((fails+1))
	fi
	i=$((i+1))
done
after=$(route_served)

set_cli lustre cxl_meta_lockless_stat 0
set_cli lmv    cxl_meta_route         0

echo
echo "================= RESULT ================="
echo "  served-by-non-owner during test: $(( ${after:-0} - ${before:-0} ))  (must be > 0 to have exercised the serve path)"
echo "  attribute mismatches:            $fails / $LOOPS"
if [ "$fails" -eq 0 ] && [ "$(( ${after:-0} - ${before:-0} ))" -gt 0 ]; then
	echo "  PASS: every served stat matched the owner, and the serve path ran."
else
	[ "$fails" -ne 0 ] && echo "  FAIL: served stat disagreed with the owner (correctness bug)."
	[ "$(( ${after:-0} - ${before:-0} ))" -le 0 ] && echo "  INCONCLUSIVE: nothing was served by a non-owner (need >1 MDT, route on, serve on)."
fi
echo "  cleanup: sudo rm -f $F"
