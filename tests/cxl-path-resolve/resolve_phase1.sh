#!/bin/bash
#
# CXL cross-MDT path resolution -- Phase 1 (STRIPED dirs, DNE2 + LMV).
#
# Fixed version:
#   - captures only new CXL_RESOLVE dmesg lines for this trigger
#   - fails nonzero if the striped walk misses
#   - dumps CXL counters and recent CXL_DIR/CXL_RESOLVE diagnostics
#
set -u
set -o pipefail

MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}
SSH_USER=${SSH_USER:-user}
REMOTE_SUDO_PASSWORD=${REMOTE_SUDO_PASSWORD:-user}
CLIENT_SUDO_PASSWORD=${CLIENT_SUDO_PASSWORD:-$REMOTE_SUDO_PASSWORD}
LUSTRE=${LUSTRE:-/mnt/lustre}
DIR=${DIR:-$LUSTRE/cxl-pr1}
DEPTH=${DEPTH:-4}
STRIPES=${STRIPES:-2}
RUNS=${RUNS:-3}
OBDP=/sys/module/obdclass/parameters

remote_sudo()
{
	local h=$1
	local cmd=$2

	ssh "$SSH_USER@$h" \
		"printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' sh -c '$cmd'" \
		2>/dev/null
}

set_mds()
{
	local param=$1
	local value=$2
	local h
	local failed=0

	for h in $MDS_HOSTS; do
		if ! remote_sudo "$h" "test -e $OBDP/$param && echo $value > $OBDP/$param"; then
			echo "ERROR: failed to set $OBDP/$param=$value on $h" >&2
			failed=1
		fi
	done
	return "$failed"
}

resolve_count()
{
	local h=$1

	remote_sudo "$h" "dmesg | grep -c CXL_RESOLVE || true" | tail -1 | tr -d '\r'
}

dmesg_resolve_since()
{
	local h=$1
	local before=$2
	local start=$((before + 1))

	remote_sudo "$h" "dmesg | grep CXL_RESOLVE | tail -n +$start" | tr -d '\r'
}

trigger()
{
	local h=$1
	local payload=$2

	remote_sudo "$h" "printf '%s' '$payload' > $OBDP/cxl_resolve_test"
}

dump_counters()
{
	local h

	echo
	echo "=== CXL counters and diagnostics after Phase 1 ==="
	for h in $MDS_HOSTS; do
		remote_sudo "$h" "[ -e $OBDP/cxl_xattr_perf_dump ] && echo 1 > $OBDP/cxl_xattr_perf_dump || true"
		echo "  $h:"
		remote_sudo "$h" "dmesg | grep -E 'CXL_XATTR_ARRAY_PERF|DIRENT|CXL_DIR|CXL_RESOLVE' | tail -140" |
			sed 's/^/    /'
	done
}

get_mds()
{
	local h=$1
	local param=$2

	remote_sudo "$h" "cat $OBDP/$param" | tail -1 | tr -d '\r'
}

# Reset the CXL array on $1 and CONFIRM it took via the reset generation counter
# (read-back, not dmesg -- a stale prior-run log line can't fool it). A wipe that
# skipped (cache off) or never reached the node does NOT bump the gen, so this
# aborts loudly instead of measuring on a dirty array.
reset_and_confirm()
{
	local h=$1
	local before after

	before=$(get_mds "$h" cxl_xattr_array_reset)
	remote_sudo "$h" "echo 1 > $OBDP/cxl_xattr_array_reset"
	after=$(get_mds "$h" cxl_xattr_array_reset)
	echo "  $h reset gen ${before:-?} -> ${after:-?}"
	expr "$after" + 0 >/dev/null 2>&1 || { echo "ERROR: bad/empty reset gen on $h ('$after') -- aborting"; exit 3; }
	[ "${after:-0}" -gt "${before:-0}" ] || { echo "ERROR: array reset did not take on $h (gen ${before:-0} -> ${after:-0}) -- aborting"; exit 3; }
}

clear_caches()
{
	printf '%s\n' "$CLIENT_SUDO_PASSWORD" |
		sudo -S -p '' sh -c 'echo 3 > /proc/sys/vm/drop_caches' 2>/dev/null
	sudo lctl set_param 'ldlm.namespaces.*mdc*.lru_size=clear' >/dev/null 2>&1
}

command -v lfs >/dev/null || { echo "run on a Lustre client"; exit 2; }
command -v python3 >/dev/null || { echo "need python3 for ns timing"; exit 2; }

echo "[setup] enable cache + dir_publish + xattr_publish (for LMV) on the MDS ..."
set_mds cxl_xattr_cache_enable 1 || exit 2
set_mds cxl_dir_publish 1 || exit 2
set_mds cxl_xattr_publish_enable 1 || exit 2
set_mds cxl_xattr_perf_debug 1 || exit 2

# Guard against the "no difference" trap: a striped walk MUST have both the
# cache active AND xattr publish on (the latter is what puts each striped dir's
# LMV into CXL -- without it the walk can never route to a stripe and every
# striped level MISSes). Read both knobs back on EVERY MDS; abort if not 1.
echo "[setup] verify cache + publish knobs took on every MDS ..."
for h in $MDS_HOSTS; do
	ce=$(get_mds "$h" cxl_xattr_cache_enable)
	pe=$(get_mds "$h" cxl_xattr_publish_enable)
	echo "  $h cxl_xattr_cache_enable=$ce cxl_xattr_publish_enable=$pe"
	[ "$ce" = "1" ] || { echo "ERROR: cxl_xattr_cache_enable != 1 on $h -- aborting"; exit 3; }
	[ "$pe" = "1" ] || { echo "ERROR: cxl_xattr_publish_enable != 1 on $h (no LMV will be published) -- aborting"; exit 3; }
done

# Clean array so prior-run entries can't evict this run's LMVs/dirents, and
# CONFIRM the wipe took on every MDS via the reset generation (aborts if not).
if ssh "$SSH_USER@${MDS_HOSTS%% *}" "test -e $OBDP/cxl_xattr_array_reset" 2>/dev/null; then
	echo "[setup] reset CXL array on the MDS (clean slate for this run) ..."
	for h in $MDS_HOSTS; do reset_and_confirm "$h"; done
else
	echo "[setup] WARN: no cxl_xattr_array_reset knob on the MDS; results may carry prior-run entries"
fi

echo "[setup] build a ${DEPTH}-deep STRIPED path (c=$STRIPES per dir) under $DIR ..."
sudo rm -rf "$DIR"
sudo lfs setdirstripe -c "$STRIPES" "$DIR"
p="$DIR"
names=""
for k in $(seq 1 "$DEPTH"); do
	nm=$(printf "\\$(printf '%03o' $((96 + k)))")
	sudo lfs setdirstripe -c "$STRIPES" "$p/$nm"
	p="$p/$nm"
	names="$names$nm/"
done
sudo touch "$p/file"
names="${names}file"
target="$p/file"

echo "  path components from $DIR: $names"
echo "  stripe layout of $DIR (want $STRIPES stripes across MDTs):"
lfs getdirstripe "$DIR" 2>/dev/null | head -6 | sed 's/^/    /'

startfid=$(lfs path2fid "$DIR")
seq=$(echo "$startfid" | sed -n 's/.*\[\(0x[0-9a-f]*\):.*/\1/p')
oid=$(echo "$startfid" | sed -n 's/.*\[0x[0-9a-f]*:\(0x[0-9a-f]*\):.*/\1/p')
echo "  start (master) FID $startfid  ->  seq=$seq oid=$oid"
[ -n "$seq" ] && [ -n "$oid" ] ||
	{ echo "ERROR: could not parse start FID from '$startfid'"; exit 1; }

echo
echo "=== BASELINE: cold stat of the $((DEPTH + 1)) under-\$DIR components (striped routing) ==="
for i in $(seq 1 "$RUNS"); do
	clear_caches
	stat "$DIR" >/dev/null 2>&1
	ns=$(python3 -c "import os,time;t=time.perf_counter_ns();os.stat('$target');print(time.perf_counter_ns()-t)")
	printf "  cold stat run %d: %s ns  (%.3f ms)\n" "$i" "$ns" "$(awk -v n="$ns" 'BEGIN{print n/1e6}')"
done

echo
echo "=== CXL WALK: MDS resolves via LMV+dirent from CXL ($((DEPTH + 1)) components) ==="
expected=$((DEPTH + 1))
phase_failed=0
for h in $MDS_HOSTS; do
	before=$(resolve_count "$h")
	trigger "$h" "$seq $oid $names" || phase_failed=1
	sleep 0.2
	out=$(dmesg_resolve_since "$h" "${before:-0}")
	last=$(printf '%s\n' "$out" | grep CXL_RESOLVE | tail -1)
	echo "  $h: ${last:-NO NEW CXL_RESOLVE LINE}"

	if ! printf '%s\n' "$last" | grep -q "resolved $expected component(s)"; then
		phase_failed=1
	fi
	if printf '%s\n' "$out" | grep -q "MISS"; then
		phase_failed=1
	fi
done

# If a striped level MISSed, the cause is almost always the dir's LMV not being
# readable from CXL. Surface WHY directly: the validator logs the exact rejection
# reason (magic / truncation / zero FID) under [CXL_LMV_VALIDATE].
echo
echo "=== LMV validation rejections (why a striped dir's LMV was not usable) ==="
for h in $MDS_HOSTS; do
	echo "  $h:"
	remote_sudo "$h" "dmesg | grep -F 'CXL_LMV_VALIDATE' | tail -8 || true" | sed 's/^/    /'
done

dump_counters

cat <<EOT

=================================================================
READ THE RESULT
 - Expected: 'resolved $expected component(s)' with no MISS on each MDS.
 - If this fails, use the CXL_DIR/CXL_RESOLVE logs above to determine whether
   LMV lookup missed, selected the wrong stripe FID, or dirent lookup missed
   under the selected stripe FID.
cleanup: sudo rm -rf $DIR
=================================================================
EOT

if [ "$phase_failed" -ne 0 ]; then
	echo "ERROR: Phase 1 striped CXL walk did not cleanly resolve $expected component(s)" >&2
	exit 1
fi
