#!/bin/bash
# Distributed-dir 16-way create test, ONE arm.
# Run from the directory that holds the cxl_durable_bench binary (on the client, c3).
#
#   sudo ./run_distdir.sh ArmA      # knobs on BOTH MDS must already be -1
#   sudo ./run_distdir.sh ArmB      # knobs on BOTH MDS must already be 0
#
# Purpose: each of 16 single-thread creators gets its OWN directory, spread
# across MDT0 and MDT1 (DNE), instead of all hammering one shared dir. This
# tells us whether the 16-thread benefit collapse in the shared-dir run was
# directory-lock contention (artifact) or real MDS/RPC saturation.
set -u

LABEL="${1:-run}"
DIRS=16
ITERS=5000          # 16 * 5000 = 80000 ops total, matches the shared-dir run
BASE=/mnt/lustre
BIN=./cxl_durable_bench

[ -x "$BIN" ] || { echo "no $BIN here; run from the bench dir on the client"; exit 2; }

# fresh dirs, alternating MDT index 0/1 via DNE
for k in $(seq 0 $((DIRS-1))); do
	rm -rf "$BASE/dur$k"
	lfs mkdir -i $((k % 2)) "$BASE/dur$k" 2>/dev/null || mkdir -p "$BASE/dur$k"
done
echo "[$LABEL] dir MDT placement (want 0 and 1):"
lfs getdirstripe -i "$BASE/dur0" "$BASE/dur1" 2>/dev/null

# launch one single-thread creator per dir, concurrently
rm -f /tmp/durbench.*.log
for k in $(seq 0 $((DIRS-1))); do
	"$BIN" --create --sync --path "$BASE/dur$k" --threads 1 --iters "$ITERS" \
		> "/tmp/durbench.$k.log" 2>&1 &
done
wait

# aggregate throughput = sum of per-process ops/s; plus per-dir p50 spread
awk -v label="$LABEL" -v dirs="$DIRS" '
	/throughput=/ { for (i=1;i<=NF;i++) if ($i ~ /^throughput=/) { split($i,a,"="); s+=a[2] } }
	END { printf "[%s] AGGREGATE throughput = %d ops/s across %d dirs\n", label, s, dirs }
' /tmp/durbench.*.log
grep -h "latency ns" /tmp/durbench.*.log \
 | sed -n 's/.*p50=\([0-9]*\).*/\1/p' | sort -n \
 | awk '{v[NR]=$1} END{ if(NR) printf "        per-dir p50: min %.1f ms  median %.1f ms  max %.1f ms\n", v[1]/1e6, v[int((NR+1)/2)]/1e6, v[NR]/1e6 }'
