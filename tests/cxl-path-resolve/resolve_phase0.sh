#!/bin/bash
#
# CXL cross-MDT path resolution -- Phase 0 measurement (PLACED dirs, no LMV).
#
# Fixed version:
#   - captures only new CXL_RESOLVE dmesg lines for this trigger
#   - fails nonzero if the current walk does not resolve DEPTH+1 components
#   - optionally dumps CXL xattr counters after the phase
#
set -u
set -o pipefail

MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}
SSH_USER=${SSH_USER:-user}
REMOTE_SUDO_PASSWORD=${REMOTE_SUDO_PASSWORD:-user}
CLIENT_SUDO_PASSWORD=${CLIENT_SUDO_PASSWORD:-$REMOTE_SUDO_PASSWORD}
LUSTRE=${LUSTRE:-/mnt/lustre}
DIR=${DIR:-$LUSTRE/cxl-pr}
DEPTH=${DEPTH:-4}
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
	echo "=== CXL counters after Phase 0 ==="
	for h in $MDS_HOSTS; do
		remote_sudo "$h" "[ -e $OBDP/cxl_xattr_perf_dump ] && echo 1 > $OBDP/cxl_xattr_perf_dump || true"
		echo "  $h:"
		remote_sudo "$h" "dmesg | grep -E 'CXL_XATTR_ARRAY_PERF|DIRENT' | tail -80" |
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
ssh "$SSH_USER@${MDS_HOSTS%% *}" "test -e $OBDP/cxl_dir_publish" 2>/dev/null ||
	{ echo "branch not installed on the MDS (no cxl_dir_publish)"; exit 2; }

echo "[setup] enable cache + dir_publish on the MDS (BEFORE creating the path) ..."
set_mds cxl_xattr_cache_enable 1 || exit 2
set_mds cxl_dir_publish 1 || exit 2
set_mds cxl_xattr_perf_debug 1 || exit 2

# Guard against the "no difference" trap: if cxl_xattr_cache_enable did not
# actually take on some MDS, the array reset AND the whole resolve path are a
# silent no-op, and we would measure on an inactive/dirty cache without
# noticing. Read the knob back on EVERY MDS and abort if it is not 1.
echo "[setup] verify cxl_xattr_cache_enable=1 on every MDS ..."
for h in $MDS_HOSTS; do
	v=$(get_mds "$h" cxl_xattr_cache_enable)
	echo "  $h cxl_xattr_cache_enable=$v"
	[ "$v" = "1" ] || { echo "ERROR: cxl_xattr_cache_enable != 1 on $h (knob did not take) -- aborting"; exit 3; }
done

# The CXL array persists across reloads and is direct-mapped (collision ->
# eviction), so entries from prior runs accumulate and can evict this run's
# dirents. Wipe it so each measurement starts on a clean array, and CONFIRM
# the wipe took on every MDS via the reset generation (reset_and_confirm
# aborts if it did not) -- never measure on a dirty array silently.
if ssh "$SSH_USER@${MDS_HOSTS%% *}" "test -e $OBDP/cxl_xattr_array_reset" 2>/dev/null; then
	echo "[setup] reset CXL array on the MDS (clean slate for this run) ..."
	for h in $MDS_HOSTS; do reset_and_confirm "$h"; done
else
	echo "[setup] WARN: no cxl_xattr_array_reset knob on the MDS; results may carry prior-run entries"
fi

echo "[setup] build a ${DEPTH}-deep cross-MDT placed path under $DIR ..."
sudo rm -rf "$DIR"
sudo lfs mkdir -i 0 "$DIR"
p="$DIR"
names=""
for k in $(seq 1 "$DEPTH"); do
	nm=$(printf "\\$(printf '%03o' $((96 + k)))")
	sudo lfs mkdir -i $((k % 2)) "$p/$nm"
	p="$p/$nm"
	names="$names$nm/"
done
sudo touch "$p/file"
names="${names}file"
target="$p/file"

echo "  path components from $DIR: $names"
echo "  MDT placement (want alternating 0/1):"
lvl="$DIR"
for c in $(echo "$names" | tr '/' ' '); do
	[ "$c" = file ] && break
	lvl="$lvl/$c"
	printf "    %-40s MDT%s\n" "$lvl" "$(lfs getdirstripe -i "$lvl" 2>/dev/null)"
done

startfid=$(lfs path2fid "$DIR")
fid=${startfid#[}
fid=${fid%]}
seq=${fid%%:*}
rest=${fid#*:}
oid=${rest%%:*}
echo "  start FID $startfid  ->  seq=$seq oid=$oid"
[ -n "$seq" ] && [ -n "$oid" ] ||
	{ echo "ERROR: could not parse start FID from '$startfid'"; exit 1; }

echo
echo "=== BASELINE: cold client stat ($((DEPTH + 1)) serial cross-MDT lookup RPCs) ==="
base_ns=0
for i in $(seq 1 "$RUNS"); do
	clear_caches
	stat "$DIR" >/dev/null 2>&1
	ns=$(python3 -c "import os,time;t=time.perf_counter_ns();os.stat('$target');print(time.perf_counter_ns()-t)")
	printf "  cold stat run %d: %s ns  (%.3f ms)\n" "$i" "$ns" "$(awk -v n="$ns" 'BEGIN{print n/1e6}')"
	base_ns="$ns"
done

echo
echo "=== 1-RPC reference: cold stat of \$DIR/a (one lookup) ==="
clear_caches
stat "$DIR" >/dev/null 2>&1
one_ns=$(python3 -c "import os,time;t=time.perf_counter_ns();os.stat('$DIR/a');print(time.perf_counter_ns()-t)")
printf "  1-deep cold stat: %s ns  (%.3f ms)\n" "$one_ns" "$(awk -v n="$one_ns" 'BEGIN{print n/1e6}')"

echo
echo "=== CXL WALK: MDS resolves the same path from shared CXL ($((DEPTH + 1)) CXL reads) ==="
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

echo
echo "=== PHASE-2 (end-to-end) ESTIMATE -- no build needed ==="
awk -v b="$base_ns" -v o="$one_ns" 'BEGIN{
  if (o>0) printf "  baseline %d ns (N RPCs)  vs  end-to-end ~= 1 RPC + walk ~= %d ns  ->  ~%.1fx\n", b, o, b/o;
  else print "  (1-deep stat unavailable)";
}'

dump_counters

cat <<EOT

=================================================================
READ THE RESULT
 - BASELINE 'cold stat ... ns' = the client doing $expected serial lookup
   RPCs across alternating MDTs.
 - CXL WALK must show 'resolved $expected component(s)' for each MDS and no MISS
   in the new dmesg lines collected for this trigger.
cleanup: sudo rm -rf $DIR
=================================================================
EOT

if [ "$phase_failed" -ne 0 ]; then
	echo "ERROR: Phase 0 CXL walk did not cleanly resolve $expected component(s)" >&2
	exit 1
fi
