#!/bin/bash
#
# CXL metadata read-offload -- mdtest ablation (baseline vs hotoffload).
#
# Proves: a metadata-read (stat) hotspot pinned to ONE MDT saturates that MDS
# while the other sits idle; the shared-CXL read-offload lets the idle MDS serve
# the hot MDS's getattrs out of shared memory, raising aggregate throughput
# WITHOUT migrating/striping the data.
#
# Runs the mdtest STAT phase on a directory pinned to MDT0 under three configs
# (driven entirely by CLIENT params; the MDS stays configured throughout):
#   stock        lockless=0 route=0   real stat (IT_GETATTR intent path)
#   offload-off  lockless=1 route=0   lockless getattr, all to the owner (A/B base)
#   offload-on   lockless=1 route=1   lockless getattr, round-robined -> CXL serve
# plus a context run on a STRIPED dir (the "if you could stripe" ceiling).
#
# The clean isolated effect is offload-off vs offload-on (same binary, one knob).
#
# Run from a Lustre client. Needs: lfs, mdtest (+ mpirun), passwordless ssh to
# both MDS, and the cxl-meta-readoffload branch installed on MDS + client.
#
#   env MDS_HOSTS="s6 s7" SSH_USER=user REMOTE_SUDO_PASSWORD=user \
#       LUSTRE=/mnt/lustre NFILES=50000 RANKS=16 ./run_readoffload_mdtest.sh
# ---------------------------------------------------------------------------
set -u

MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}
SSH_USER=${SSH_USER:-user}
REMOTE_SUDO_PASSWORD=${REMOTE_SUDO_PASSWORD:-user}   # MDS sudo password
CLIENT_SUDO_PASSWORD=${CLIENT_SUDO_PASSWORD:-$REMOTE_SUDO_PASSWORD}
LUSTRE=${LUSTRE:-/mnt/lustre}
HOT=${HOT:-$LUSTRE/cxl-ro-hot}     # hotspot dir, pinned to MDT0
BAL=${BAL:-$LUSTRE/cxl-ro-bal}     # balanced dir, striped across MDTs
NFILES=${NFILES:-50000}            # files per rank
RANKS=${RANKS:-16}
ITER=${ITER:-1}
ROUTE_PCT=${ROUTE_PCT:-100}
MDTEST=${MDTEST:-mdtest}
MPIRUN=${MPIRUN:-mpirun -np $RANKS}
OUT=${OUT:-$PWD/results-$(hostname -s)}

mkdir -p "$OUT"

# --- helpers ----------------------------------------------------------------
# run a root command on one MDS (password piped to sudo -S; redirects run as
# root inside sh -c, the silent-failure trap if you redirect as the ssh user).
mds_root(){ # host cmd
	ssh "$SSH_USER@$1" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' sh -c '$2'" 2>/dev/null | tr -d '\r'
}
# set an obdclass module param on every MDS
set_mds(){ # param value
	local h
	for h in $MDS_HOSTS; do
		mds_root "$h" "echo $2 > /sys/module/obdclass/parameters/$1"
	done
}
# set a client module param (local sudo)
set_cli(){ # module param value
	printf '%s\n' "$CLIENT_SUDO_PASSWORD" | sudo -S -p '' sh -c "echo $3 > /sys/module/$1/parameters/$2"
}
# total metadata ops served by one MDS (sum of md_stats sample counts)
mdops(){ # host
	ssh "$SSH_USER@$1" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' lctl get_param -n mdt.*.md_stats 2>/dev/null | awk '/samples/{s+=\$2} END{print s+0}'" 2>/dev/null | tr -d '\r'
}
# dump + print the MDS META read-offload counters
mds_meta(){ # host
	mds_root "$1" "echo 1 > /sys/module/obdclass/parameters/cxl_xattr_perf_dump; dmesg | grep 'META getattr' | tail -1"
}
client_counters(){
	echo "  route_stats   : $(cat /sys/module/lmv/parameters/cxl_meta_route_stats 2>/dev/null)"
	echo "  lockless_stats: $(cat /sys/module/lustre/parameters/cxl_meta_lockless_stats 2>/dev/null)"
}
# run an mdtest phase; $1=flag (-C/-T/-r), $2=dir, $3=label -> saves log, echoes
# the "File stat/creation" rate line
mdt(){ # flag dir label
	local log="$OUT/mdtest-$3.txt"
	$MPIRUN $MDTEST -F "$1" -n "$NFILES" -i "$ITER" -d "$2" >"$log" 2>&1
	grep -E "File (stat|creation|read|removal)" "$log" | sed 's/^/    /'
}

# --- preflight --------------------------------------------------------------
command -v lfs >/dev/null   || { echo "run on a Lustre client"; exit 2; }
command -v "$MDTEST" >/dev/null || command -v mdtest >/dev/null || {
	echo "mdtest not found; install ior/mdtest or set MDTEST=/path/to/mdtest"; exit 2; }
echo "checking the branch params exist on an MDS ..."
[ -n "$(mds_root "${MDS_HOSTS%% *}" "ls /sys/module/obdclass/parameters/cxl_meta_publish 2>/dev/null")" ] \
	|| { echo "cxl_meta_* params absent on MDS -- is the branch installed?"; exit 2; }
[ -e /sys/module/lmv/parameters/cxl_meta_route ] \
	|| { echo "cxl_meta_route absent on client -- is the branch installed here?"; exit 2; }

echo "=================================================================="
echo " CXL read-offload mdtest ablation"
echo "   MDS=$MDS_HOSTS  client=$(hostname -s)  ranks=$RANKS  files/rank=$NFILES"
echo "   results -> $OUT"
echo "=================================================================="

# --- MDS config: publish + serve + counters ON for the whole run ------------
# (serve only fires for requests the client actually routes, so leaving it on
#  during the stock/offload-off runs is harmless.)
echo "[setup] MDS: cxl_meta_publish=1 cxl_meta_serve=1 cxl_xattr_perf_debug=1"
set_mds cxl_meta_publish 1
set_mds cxl_meta_serve   1
set_mds cxl_xattr_perf_debug 1

# --- setup dirs + create (the create phase publishes the getattr records) ----
echo "[setup] HOTSPOT dir on MDT0 + BALANCED striped dir; mdtest create ..."
sudo rm -rf "$HOT" "$BAL" 2>/dev/null
sudo lfs mkdir -i 0 "$HOT"; sudo lfs setdirstripe -c 2 "$BAL"
sudo chown "$(id -un)" "$HOT" "$BAL"
echo "  hot -> MDT$(lfs getdirstripe -i "$HOT" 2>/dev/null)"
echo "  create on HOT (publishes records):"; mdt -C "$HOT" hot-create
echo "  create on BAL:";                     mdt -C "$BAL" bal-create

# --- the stat-phase ablation on the pinned (hotspot) dir --------------------
run_stat(){ # label lockless route dir
	echo
	echo "=== $1  (lockless=$2 route=$3) on $4 ==="
	set_cli lustre cxl_meta_lockless_stat "$2"
	set_cli lmv    cxl_meta_route         "$3"
	set_cli lmv    cxl_meta_route_pct     "$ROUTE_PCT"
	# reset the MDS META counters so this run's serve_hits are isolated
	set_mds cxl_xattr_perf_dump 2 >/dev/null 2>&1
	# clear the client lock cache + snapshot per-MDS load
	sudo lctl set_param 'ldlm.namespaces.*mdc*.lru_size=clear' >/dev/null 2>&1
	declare -A B; local h
	for h in $MDS_HOSTS; do B[$h]=$(mdops "$h"); done
	# the measured phase
	mdt -T "$4" "$1"
	# per-MDS distribution
	echo "  per-MDS metadata ops (delta over the stat phase):"
	for h in $MDS_HOSTS; do
		local a; a=$(mdops "$h")
		printf "    %-12s += %d\n" "$h" "$(( a - ${B[$h]} ))"
	done
	echo "  MDS META counters:"; for h in $MDS_HOSTS; do echo "    $h: $(mds_meta "$h")"; done
	echo "  client counters:"; client_counters
}

run_stat stock        0 0 "$HOT"
run_stat offload-off  1 0 "$HOT"
run_stat offload-on   1 1 "$HOT"
# context: the "if you could stripe" ceiling (stock stat on a striped dir)
run_stat balanced     0 0 "$BAL"

# --- reset client params + summary ------------------------------------------
set_cli lustre cxl_meta_lockless_stat 0
set_cli lmv    cxl_meta_route         0

cat <<EOT

=================================================================
READ THE RESULT
 - The headline number is mdtest's "File stat" rate per run
   (full logs in $OUT/mdtest-<label>.txt).
 - The clean A/B is offload-off vs offload-on (same binary, one knob):
     offload-off: per-MDS delta heavily on MDT0, MDT1 ~0     (the hotspot)
     offload-on : per-MDS delta ~50/50, MDT1 META serve_hits>0,
                  client route_stats served>0, File stat rate UP.
 - 'balanced' is the ceiling you would get by striping/migrating (which CXL
   recovers WITHOUT moving data). 'stock' is the real-world starting point.
 - If MDT0 is not saturated (few ranks) the per-MDS SPLIT is still the robust
   signal; raise RANKS / drive from more client nodes for a clean 2x.
 - Ablation vs the durable WAL is orthogonal: set
   osd_object_sync_wal_enable on the MDS independently of cxl_meta_*.

cleanup:  sudo rm -rf $HOT $BAL
          (MDS params left on; reset with cxl_meta_publish=0 cxl_meta_serve=0)
=================================================================
EOT
