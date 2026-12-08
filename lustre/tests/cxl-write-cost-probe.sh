#!/bin/bash
#
# cxl-write-cost-probe.sh
#
# Quantify WHERE metadata create/delete time goes on an MDS: storage
# commit (ZFS txg sync / device I/O) vs. in-DRAM/CPU work (DMU, ZAP,
# LDLM, RPC). Snapshot-based; NO kernel rebuild needed.
#
# Why this exists: on ZFS, Lustre batches metadata writes into txgs
# (async, ~5 s) rather than fsync-ing each op. So a create's latency
# may already be DRAM-bound, not storage-bound — in which case a CXL
# persistent log would not help. This probe settles that before we
# design anything. See docs/cxl-redesign/05-read-path-value-boundary.md.
#
# Run ON an MDS node (S6 or S7). Symmetric — one node is enough, but
# running both is cheap.
#
# Usage:
#   sudo bash cxl-write-cost-probe.sh <zpool> <label> -- <mdtest cmd...>
#
# Example (Test 1, np48):
#   sudo bash cxl-write-cost-probe.sh lustre-mdt0 t1 -- \
#     mpirun --hostfile $HOME/hfile -np 48 ./mdtest \
#       -n 1000 -i 1 -u -F -d /mnt/lustre/mdtest-1 -w 1024
#
# Output: a per-phase mdtest table + four deltas (txg, dmu_tx, arc,
# device iostat) + Lustre md_stats delta. Interpretation guide at the
# bottom of this file.

set -u

POOL="${1:?need zpool name (e.g. lustre-mdt0; see 'zpool list')}"
LABEL="${2:?need a label, e.g. t1}"
shift 2
[ "${1:-}" = "--" ] && shift
MDTEST_CMD=("$@")
[ ${#MDTEST_CMD[@]} -gt 0 ] || { echo "need an mdtest command after --"; exit 1; }

KS="/proc/spl/kstat/zfs"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

snap_kstat() {  # snap_kstat <file> <tag>
	local f="$1" tag="$2"
	[ -r "$f" ] && cp "$f" "$TMP/$tag" 2>/dev/null
}

# kstat name/value delta for a named counter (col 1 = name, col 3 = value)
kv_delta() {  # kv_delta <before> <after> <name>
	local b a
	b=$(awk -v n="$3" '$1==n{print $3}' "$1" 2>/dev/null)
	a=$(awk -v n="$3" '$1==n{print $3}' "$2" 2>/dev/null)
	[ -n "$b" ] && [ -n "$a" ] && echo $((a - b)) || echo "n/a"
}

echo "=================================================================="
echo "[$LABEL] pool=$POOL  cmd=${MDTEST_CMD[*]}"
echo "=================================================================="

# ---- pre-run snapshots ----------------------------------------------
snap_kstat "$KS/$POOL/txgs"   txgs.before
snap_kstat "$KS/dmu_tx"       dmu.before
snap_kstat "$KS/$POOL/dmu_tx" dmu_pool.before   # some versions: per-pool
snap_kstat "$KS/arcstats"     arc.before
MAX_TXG_BEFORE=$(awk 'NR>2{print $1}' "$TMP/txgs.before" 2>/dev/null | sort -n | tail -1)
lctl get_param -n 'mdt.*.md_stats' > "$TMP/md.before" 2>/dev/null

# ---- device iostat logger (background, 1 s samples) -----------------
( zpool iostat -ny "$POOL" 1 > "$TMP/iostat.log" 2>/dev/null ) &
IOSTAT_PID=$!

# ---- run the workload ----------------------------------------------
echo "--- mdtest stdout (per-phase rates) ------------------------------"
"${MDTEST_CMD[@]}" 2>&1 | tee "$TMP/mdtest.out" | \
	grep -Ei 'creation|stat|read|removal|rate|Operation' || true
echo "------------------------------------------------------------------"

kill "$IOSTAT_PID" 2>/dev/null; wait "$IOSTAT_PID" 2>/dev/null

# ---- post-run snapshots ---------------------------------------------
snap_kstat "$KS/$POOL/txgs"   txgs.after
snap_kstat "$KS/dmu_tx"       dmu.after
snap_kstat "$KS/$POOL/dmu_tx" dmu_pool.after
snap_kstat "$KS/arcstats"     arc.after
lctl get_param -n 'mdt.*.md_stats' > "$TMP/md.after" 2>/dev/null

# ---- (1) txgs born during the run -----------------------------------
echo
echo "### (1) ZFS txgs during run  [otime/qtime/wtime/stime in ns]"
echo "    storage-bound  => stime large AND back-to-back (sum stime ~ wall)"
echo "    dram-bound     => stime small, txgs sparse (one every ~5 s)"
if [ -r "$TMP/txgs.after" ]; then
	awk -v t="${MAX_TXG_BEFORE:-0}" 'NR<=2{print;next} $1>t{print}' \
		"$TMP/txgs.after" | \
		awk 'NR<=2{print;next}
		     {ndirty=$5; nwr=$7; ot=$(NF-3); qt=$(NF-2); wt=$(NF-1); st=$NF;
		      printf "  txg=%s ndirty=%s nwritten=%s otime=%s qtime=%s wtime=%s stime=%s\n",
		             $1, ndirty, nwr, ot, qt, wt, st; sum+=st; n++}
		     END{if(n)printf "  -> %d txgs, sum(stime)=%d ns (%.1f ms)\n", n, sum, sum/1e6}'
else
	echo "  (no txgs kstat for pool '$POOL' — check 'zpool list')"
fi

# ---- (2) dmu_tx throttle/delay --------------------------------------
echo
echo "### (2) dmu_tx counters delta"
echo "    write pressure => dmu_tx_dirty_throttle / dmu_tx_delay climb"
DB="$TMP/dmu.before"; DA="$TMP/dmu.after"
[ -r "$TMP/dmu_pool.before" ] && DB="$TMP/dmu_pool.before" && DA="$TMP/dmu_pool.after"
for c in dmu_tx_assigned dmu_tx_delay dmu_tx_dirty_throttle \
         dmu_tx_dirty_delay dmu_tx_dirty_over_max dmu_tx_quota; do
	printf "  %-26s %s\n" "$c" "$(kv_delta "$DB" "$DA" "$c")"
done

# ---- (3) ARC metadata hit rate --------------------------------------
echo
echo "### (3) ARC delta (confirms reads are DRAM-served)"
for c in demand_metadata_hits demand_metadata_misses \
         demand_data_hits demand_data_misses; do
	printf "  %-24s %s\n" "$c" "$(kv_delta "$TMP/arc.before" "$TMP/arc.after" "$c")"
done
MH=$(kv_delta "$TMP/arc.before" "$TMP/arc.after" demand_metadata_hits)
MM=$(kv_delta "$TMP/arc.before" "$TMP/arc.after" demand_metadata_misses)
if [ "$MH" != "n/a" ] && [ "$MM" != "n/a" ] && [ $((MH+MM)) -gt 0 ]; then
	awk -v h="$MH" -v m="$MM" 'BEGIN{printf "  -> metadata ARC hit rate = %.2f%%\n", 100*h/(h+m)}'
fi

# ---- (4) device busy during run -------------------------------------
echo
echo "### (4) zpool iostat (per-second; non-zero rows = device active)"
echo "    storage-bound => sustained write IOPS/bandwidth during creates"
echo "    dram-bound    => devices ~idle, bursts only at txg sync"
if [ -s "$TMP/iostat.log" ]; then
	grep -E "^${POOL}[[:space:]]" "$TMP/iostat.log" | \
		awk '{print "  "$0} {if($4+0||$5+0||$6+0||$7+0)act++} END{
		      printf "  -> %d/%d samples showed device I/O\n", act+0, NR}'
else
	echo "  (no iostat samples captured)"
fi

# ---- (5) Lustre per-op server latency -------------------------------
echo
echo "### (5) Lustre md_stats delta (per-op count; [usec] sum if present)"
if [ -s "$TMP/md.after" ]; then
	join -j1 \
	  <(awk '{print $1, $2, $7}' "$TMP/md.before" | sort) \
	  <(awk '{print $1, $2, $7}' "$TMP/md.after"  | sort) 2>/dev/null | \
	  awk '$2~/[0-9]/{dc=$4-$2; ds=$5-$3; if(dc>0)
	        printf "  %-18s count=%-8d sum_usec=%-12d avg_usec=%.1f\n",
	               $1, dc, ds, (ds>0?ds/dc:0)}'
else
	echo "  (md_stats not readable — run on the MDS, not a client)"
fi

echo
echo "=== done [$LABEL]. See interpretation guide at bottom of script. ==="

# =====================================================================
# INTERPRETATION
# ---------------------------------------------------------------------
# First-order answer is in the mdtest per-phase rates:
#   * If "File creation" / "removal" ops/sec  <<  "File stat" ops/sec,
#     the WRITE path dominates. Then sections (1)(2)(4) tell us why:
#
#       - (1) sum(stime) ~ wall-clock AND (4) devices busy AND (2)
#         dirty_throttle/delay climbing  => STORAGE-COMMIT bound.
#         => A CXL persistent metadata log is worth designing.
#
#       - (1) stime small/sparse AND (4) devices idle AND (2) no
#         throttle, yet creates are still slow  => DRAM/CPU/LOCK/RPC
#         bound (DMU alloc, ZAP, LDLM, PtlRPC).
#         => CXL log will NOT help. Look at RPC/LDLM path instead.
#
#   * (3) metadata ARC hit rate near 100% reconfirms: reads come from
#     DRAM, so a CXL read cache cannot win (already established).
# =====================================================================
