#!/bin/bash
#
# CXL cross-MDT path resolution -- Phase 2 (REAL end-to-end, one client RPC).
#
# Fixed version:
#   - writes cxl_resolve_enable to /sys/module/mdt/parameters, not obdclass
#   - fails nonzero if cxl_resolve_tool fails
#   - enables perf debug and dumps counters/diagnostics after the phase
#
set -u
set -o pipefail

MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}
SSH_USER=${SSH_USER:-user}
REMOTE_SUDO_PASSWORD=${REMOTE_SUDO_PASSWORD:-user}
CLIENT_SUDO_PASSWORD=${CLIENT_SUDO_PASSWORD:-$REMOTE_SUDO_PASSWORD}
LUSTRE=${LUSTRE:-/mnt/lustre}
DIR=${DIR:-$LUSTRE/cxl-pr2}
DEPTH=${DEPTH:-4}
RUNS=${RUNS:-3}
WARMUP=${WARMUP:-3}
OBDP=/sys/module/obdclass/parameters
MDTP=/sys/module/mdt/parameters
TOOL=./cxl_resolve_tool

remote_sudo()
{
	local h=$1
	local cmd=$2
	# The remote runs CMD via `sh -c '<cmd>'` (single-quoted). If CMD itself
	# contains single quotes -- e.g. `printf '%s' '$payload'` or `grep -E 'A|B'`
	# -- they collide with the wrapper's quotes: the command is mis-parsed, the
	# payload leaks to stdout, and nothing runs (this silently broke the Phase 0
	# trigger -> "NO NEW CXL_RESOLVE LINE"). Escape every ' in CMD as '\'' so any
	# command embeds safely; callers then never have to think about quoting.
	local esc=${cmd//\'/\'\\\'\'}

	ssh "$SSH_USER@$h" \
		"printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' sh -c '$esc'" \
		2>/dev/null
}

set_remote_param()
{
	local path=$1
	local value=$2
	local h
	local failed=0

	for h in $MDS_HOSTS; do
		if ! remote_sudo "$h" "test -e $path && echo $value > $path"; then
			echo "ERROR: failed to set $path=$value on $h" >&2
			failed=1
		fi
	done
	return "$failed"
}

dump_counters()
{
	local h

	echo
	echo "=== CXL counters and diagnostics after Phase 2 ==="
	for h in $MDS_HOSTS; do
		remote_sudo "$h" "[ -e $OBDP/cxl_xattr_perf_dump ] && echo 1 > $OBDP/cxl_xattr_perf_dump || true"
		echo "  $h:"
		remote_sudo "$h" "printf 'cxl_resolve_enable='; cat $MDTP/cxl_resolve_enable; dmesg | grep -E 'CXL_XATTR_ARRAY_PERF|DIRENT|CXL_DIR|CXL_RESOLVE|getattr' | tail -160" |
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
command -v python3 >/dev/null || { echo "need python3"; exit 2; }

if [ ! -x "$TOOL" ]; then
	echo "[setup] building cxl_resolve_tool ..."
	cc -O2 -Wall -o cxl_resolve_tool cxl_resolve_tool.c -llustreapi || {
		echo "build failed -- need lustre devel headers + liblustreapi"; exit 2; }
fi

echo "[setup] enable cache + dir_publish + RESOLVE on the MDS ..."
set_remote_param "$OBDP/cxl_xattr_cache_enable" 1 || exit 2
set_remote_param "$OBDP/cxl_dir_publish" 1 || exit 2
set_remote_param "$OBDP/cxl_xattr_perf_debug" 1 || exit 2
set_remote_param "$MDTP/cxl_resolve_enable" 1 || exit 2

echo "[setup] verify cxl_resolve_enable is enabled on both MDS nodes ..."
for h in $MDS_HOSTS; do
	val=$(remote_sudo "$h" "cat $MDTP/cxl_resolve_enable" | tail -1 | tr -d '\r')
	echo "  $h cxl_resolve_enable=$val"
	case "$val" in
		Y|y|1|true|TRUE) ;;
		*) echo "ERROR: cxl_resolve_enable is not enabled on $h" >&2; exit 2 ;;
	esac
done

# Clean array so prior-run entries can't evict this run's dirents, and CONFIRM
# the wipe took on every MDS via the reset generation (aborts if not).
if ssh "$SSH_USER@${MDS_HOSTS%% *}" "test -e $OBDP/cxl_xattr_array_reset" 2>/dev/null; then
	echo "[setup] reset CXL array on the MDS (clean slate for this run) ..."
	for h in $MDS_HOSTS; do reset_and_confirm "$h"; done
else
	echo "[setup] WARN: no cxl_xattr_array_reset knob on the MDS; results may carry prior-run entries"
fi

echo "[setup] build a ${DEPTH}-deep PLACED cross-MDT path under $DIR ..."
sudo rm -rf "$DIR"
sudo mkdir -p "$DIR"
p="$DIR"
rel=""
for k in $(seq 1 "$DEPTH"); do
	nm=$(printf "\\$(printf '%03o' $((96 + k)))")
	sudo lfs mkdir -i $((k % 2)) "$p/$nm" 2>/dev/null || sudo mkdir "$p/$nm"
	p="$p/$nm"
	rel="$rel$nm/"
done
sudo touch "$p/file"
rel="${rel}file"
target="$p/file"
echo "  start dir: $DIR   relative path: $rel"

echo
echo "=== BASELINE: cold stat of the $((DEPTH + 1)) under-\$DIR components (serial RPCs) ==="
base_best_ns=0
for i in $(seq 1 "$RUNS"); do
	clear_caches
	stat "$DIR" >/dev/null 2>&1
	ns=$(python3 -c "import os,time;t=time.perf_counter_ns();os.stat('$target');print(time.perf_counter_ns()-t)")
	printf "  cold stat run %d: %s ns  (%.3f ms)\n" "$i" "$ns" "$(awk -v n="$ns" 'BEGIN{print n/1e6}')"
	if [ "$base_best_ns" -eq 0 ] || [ "$ns" -lt "$base_best_ns" ]; then
		base_best_ns=$ns
	fi
done

echo
echo "=== WARM-UP: $WARMUP resolve(s) to populate the CXL array (NOT timed) ==="
echo "    steady-state regime: dirents/LMV become resident in CXL here; the"
echo "    client cache is still cleared before each run, so every resolve below"
echo "    is a real cold-client RPC against a warm server array."
for i in $(seq 1 "$WARMUP"); do
	clear_caches
	"$TOOL" "$DIR" "$rel" 1 >/dev/null 2>&1 || true
done

echo
echo "=== PHASE 2: ONE RPC resolve via CXL (cxl_resolve_tool), warm steady-state ==="
resolve_failed=0
for i in $(seq 1 "$RUNS"); do
	clear_caches
	if ! "$TOOL" "$DIR" "$rel" 1; then
		resolve_failed=1
	fi
done

dump_counters

cat <<EOT

=================================================================
READ THE RESULT
 - BASELINE 'cold stat ... ms' = the client walking the path itself = $((DEPTH + 1))
   serial cross-MDT lookup RPCs.
 - PHASE 2 must print 'RESOLVE best ... ms'. If cxl_resolve_tool reports
   FAILED, this script exits nonzero.
cleanup: sudo rm -rf $DIR ; and reset knobs (see README)
=================================================================
EOT

if [ "$resolve_failed" -ne 0 ]; then
	echo "ERROR: Phase 2 cxl_resolve_tool failed for $rel under $DIR" >&2
	exit 1
fi
