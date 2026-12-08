#!/bin/bash
#
# Baseline verification (eval TODO #10): metadata throughput on vanilla-like
# Lustre behavior.
#
# This is a stricter version of Dr. Ren's scaling_vanilla.sh. It keeps the
# workload unchanged, but records and disables additional CXL/FID/FLD knobs
# discovered in cxl-meta-readoffload-debug-2-fixes.
#
# Run the same script on:
#   BUILD=ours-off   patched branch, knobs forced off
#   BUILD=stock      stock/upstream branch, guarded knob writes are no-ops
#
set -u
set -o pipefail

MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}
SSH_USER=${SSH_USER:-user}
REMOTE_SUDO_PASSWORD=${REMOTE_SUDO_PASSWORD:-user}
LUSTRE=${LUSTRE:-/mnt/lustre}
DIR=${DIR:-$LUSTRE/vbase}
ITEMS=${ITEMS:-50}
DEPTH=${DEPTH:-2}
BRANCH=${BRANCH:-2}
NPS=${NPS:-"96 96 1 1"}
CLIENTS=${CLIENTS:-"c3 c17"}
MDTEST=${MDTEST:-/mnt/lustre/bin/mdtest}
MPIRUN=${MPIRUN:-/usr/bin/mpiexec.mpich}
BUILD=${BUILD:-unlabeled}

OBDP=/sys/module/obdclass/parameters
MDTP=/sys/module/mdt/parameters
OSDP=/sys/module/osd_zfs/parameters
FIDP=/sys/module/fid/parameters
FLDP=/sys/module/fld/parameters

remote_sudo() {
	local h=$1 cmd=$2
	local esc=${cmd//\'/\'\\\'\'}
	ssh "$SSH_USER@$h" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' sh -c '$esc'" 2>/dev/null
}

set_off() {
	local p=$1 h
	for h in $MDS_HOSTS; do
		remote_sudo "$h" "[ -e $p ] && echo 0 > $p || true"
	done
}

dump_knobs() {
	local label=$1 h
	echo
	echo "=== knob snapshot: $label ==="
	for h in $MDS_HOSTS; do
		echo "--- $h ---"
		ssh "$SSH_USER@$h" '
			for p in \
				/sys/module/obdclass/parameters/cxl_xattr_cache_enable \
				/sys/module/obdclass/parameters/cxl_xattr_publish_enable \
				/sys/module/obdclass/parameters/cxl_dir_publish \
				/sys/module/obdclass/parameters/cxl_meta_publish \
				/sys/module/obdclass/parameters/cxl_meta_serve \
				/sys/module/obdclass/parameters/cxl_xattr_lockfree_enable \
				/sys/module/obdclass/parameters/cxl_xattr_perf_debug \
				/sys/module/obdclass/parameters/cxl_alloc_debug \
				/sys/module/obdclass/parameters/force_cxl_alloc \
				/sys/module/obdclass/parameters/cxl_test_dram \
				/sys/module/obdclass/parameters/cxl_fallback_dram \
				/sys/module/obdclass/parameters/cxl_pool_size_mb \
				/sys/module/fid/parameters/seq_cxl_direct_enable \
				/sys/module/fid/parameters/seq_cxl_stats \
				/sys/module/fld/parameters/fld_node_id \
				/sys/module/fld/parameters/fld_grant_stats \
				/sys/module/fld/parameters/fld_seqcount_stats \
				/sys/module/fld/parameters/fld_local_lock_stats \
				/sys/module/fld/parameters/fld_lookup_stats \
				/sys/module/fld/parameters/fld_lifetime_stats \
				/sys/module/mdt/parameters/cxl_resolve_enable \
				/sys/module/osd_zfs/parameters/osd_object_sync_wal_enable
			do
				if [ -e "$p" ]; then
					printf "%s=" "$p"
					cat "$p"
				fi
			done
		'
	done
	echo "=== end knob snapshot: $label ==="
}

rate_of() {
	awk -v pat="$1" '$0 ~ pat {for(i=1;i<=NF;i++) if($i ~ /^[0-9][0-9.]*$/){print $i; exit}}'
}

command -v "$MDTEST" >/dev/null || { echo "mdtest not found (set MDTEST=)"; exit 2; }
command -v "$MPIRUN" >/dev/null || { echo "mpirun not found (set MPIRUN=)"; exit 2; }
command -v lfs >/dev/null || { echo "run on a Lustre client"; exit 2; }

HF=$(mktemp)
for c in $CLIENTS; do echo "$c"; done > "$HF"
me=$(hostname -s 2>/dev/null || hostname)
HFOPT="--hostfile $HF"
if [ "$(echo "$CLIENTS" | wc -w)" -le 1 ] && { [ "$CLIENTS" = "$me" ] || [ "$CLIENTS" = "localhost" ]; }; then
	HFOPT=""
fi

echo "=== BASELINE VERIFY STRICT-OFF  BUILD=$BUILD  clients=$CLIENTS ==="
echo "[setup] mdtest=$MDTEST"
echo "[setup] mpirun=$MPIRUN"

dump_knobs "before disable"

echo
echo "[setup] force vanilla-like behavior (guarded; no-op on stock) ..."
set_off "$OBDP/cxl_xattr_cache_enable"
set_off "$OBDP/cxl_dir_publish"
set_off "$OBDP/cxl_xattr_publish_enable"
set_off "$OBDP/cxl_meta_publish"
set_off "$OBDP/cxl_meta_serve"
set_off "$OBDP/cxl_xattr_lockfree_enable"
set_off "$OBDP/cxl_xattr_perf_debug"
set_off "$OBDP/cxl_alloc_debug"
set_off "$OBDP/force_cxl_alloc"
set_off "$FIDP/seq_cxl_direct_enable"
set_off "$MDTP/cxl_resolve_enable"
set_off "$OSDP/osd_object_sync_wal_enable"

dump_knobs "after disable"

echo
echo "[setup] single-MDT namespace on MDT0 (clean, reproducible baseline) ..."
sudo rm -rf "$DIR"
sudo lfs mkdir -i 0 "$DIR"
sudo lfs setdirstripe -D -i 0 -c 1 "$DIR" 2>/dev/null || true
sudo chown -R "$(id -un)" "$DIR"

echo
echo "=== metadata throughput vs procs  [ops/s]  (BUILD=$BUILD) ==="
printf "  %-4s %14s %14s %14s\n" "np" "create/s" "stat/s" "remove/s"
for np in $NPS; do
	sub="$DIR/n$np"
	mkdir -p "$sub"
	out=$("$MPIRUN" $HFOPT -np "$np" "$MDTEST" -d "$sub" -z "$DEPTH" -b "$BRANCH" -I "$ITEMS" -i 1 -u -w 0 2>&1) \
		|| { echo "  np=$np FAILED:"; echo "$out" | tail -20 | sed 's/^/      /'; continue; }
	cr=$(printf '%s\n' "$out" | rate_of "File creation")
	st=$(printf '%s\n' "$out" | rate_of "File stat")
	rm=$(printf '%s\n' "$out" | rate_of "File removal")
	printf "  %-4s %14s %14s %14s\n" "$np" "${cr:-FAIL}" "${st:-FAIL}" "${rm:-FAIL}"
done
rm -f "$HF"

cat <<EOT

=================================================================
BASELINE VERIFY STRICT-OFF (BUILD=$BUILD).
Compare patched BUILD=ours-off and upstream BUILD=stock using:
  SAME clients
  SAME /mnt/lustre/bin/mdtest
  SAME MPICH launcher
  SAME mdtest args
  RECORDED runtime knobs

If tables still differ materially, patched code paths outside these
runtime knobs are still affecting the baseline.
=================================================================
EOT
