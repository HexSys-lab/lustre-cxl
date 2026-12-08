#!/bin/bash
#
# CXL read-offload -- single-inode SATURATION SWEEP (the throughput-win test).
#
# The read-offload only raises throughput once the OWNER MDT is saturated
# (queuing). Below saturation, route=0 and route=1 rise together and there is
# nothing to spread. This sweep ramps stat concurrency (PAR) on ONE hot inode
# pinned to MDT0 and, at each level, measures:
#   route=0 : every getattr -> the owner (MDT0). Its rate PLATEAUS at saturation.
#   route=1 : half routed to the idle MDT (served from CXL).  -> up to ~2x at the plateau.
#
# Read the result: find the PAR where the route=0 owner rate stops climbing
# (saturation). At and above that PAR, route=1 / route=0 is the throughput win.
# If route=0 never plateaus on this client, you cannot saturate the MDS from
# here -- add client nodes (MPIRUN across a hostfile).
#
# Run from a Lustre client. Needs the cxl-meta-readoffload branch installed
# (INCLUDING the lmv_cxl_route_tgt RR fix -- rebuild lmv on the client first).
#
#   env MDS_HOSTS="s6 s7" SSH_USER=user REMOTE_SUDO_PASSWORD=user \
#       LUSTRE=/mnt/lustre PARS="64 128 256 512" ./hotfile_saturate.sh
# ---------------------------------------------------------------------------
set -u

MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}
SSH_USER=${SSH_USER:-user}
REMOTE_SUDO_PASSWORD=${REMOTE_SUDO_PASSWORD:-user}
CLIENT_SUDO_PASSWORD=${CLIENT_SUDO_PASSWORD:-$REMOTE_SUDO_PASSWORD}
LUSTRE=${LUSTRE:-/mnt/lustre}
DIR=${DIR:-$LUSTRE/cxl-ro-sat}
PARS=${PARS:-"64 128 256 512"}     # stat-thread sweep (16 was too few; start at 64)
SECS=${SECS:-20}
MAX_RPCS=${MAX_RPCS:-256}          # client mdc.*.max_rpcs_in_flight
MPIRUN=${MPIRUN:-}                 # set to spread statload across client NODES
OUT=${OUT:-$PWD/results-sat-$(hostname -s)}

mkdir -p "$OUT"
printf 'PAR\troute0_rate\troute0_ownerOps\troute1_rate\troute1_ownerOps\troute1_idleOps\troute1_serveHits\n' > "$OUT/sweep.tsv"

mds=($MDS_HOSTS)   # mds[0] = owner side (MDT0), mds[1] = the idle MDT

set_mds(){ local h; for h in $MDS_HOSTS; do
	ssh "$SSH_USER@$h" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' sh -c 'echo $2 > /sys/module/obdclass/parameters/$1'" 2>/dev/null
done; }
set_cli(){ printf '%s\n' "$CLIENT_SUDO_PASSWORD" | sudo -S -p '' sh -c "echo $3 > /sys/module/$1/parameters/$2"; }
mdops(){ ssh "$SSH_USER@$1" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' lctl get_param -n mdt.*.md_stats 2>/dev/null | awk '/samples/{s+=\$2} END{print s+0}'" 2>/dev/null | tr -d '\r'; }
# serve_hits on the non-owner; ALWAYS prints a number (0 if no META line) so the
# 4-field runone output never collapses to 3 and breaks ${r[3]} under set -u.
mds_hits(){ local v; v=$(ssh "$SSH_USER@$1" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' sh -c 'echo 1 > /sys/module/obdclass/parameters/cxl_xattr_perf_dump; dmesg | grep \"META getattr\" | tail -1'" 2>/dev/null | tr -d '\r' | sed -n 's/.*serve_hits=\([0-9]*\).*/\1/p'); echo "${v:-0}"; }

command -v lfs >/dev/null || { echo "run on a Lustre client"; exit 2; }
[ -e /sys/module/lmv/parameters/cxl_meta_route ] || { echo "branch not installed here"; exit 2; }
[ "${#mds[@]}" -ge 2 ] || { echo "need >= 2 MDS in MDS_HOSTS"; exit 2; }

echo "[build] statload"; make >/dev/null || { echo "build failed"; exit 2; }
echo "[setup] MDS publish+serve+counters on; pin ONE hot inode to MDT0 ..."
set_mds cxl_meta_publish 1; set_mds cxl_meta_serve 1; set_mds cxl_xattr_perf_debug 1
sudo rm -rf "$DIR"; sudo lfs mkdir -i 0 "$DIR"; sudo chown "$(id -un)" "$DIR"
touch "$DIR/f1"
echo "  f1 -> MDT$(lfs getstripe -m "$DIR/f1" 2>/dev/null)  (owner = ${mds[0]})"
echo "[setup] client max_rpcs_in_flight=$MAX_RPCS, lockless stat on"
sudo lctl set_param "mdc.*.max_rpcs_in_flight=$MAX_RPCS" >/dev/null 2>&1
set_cli lustre cxl_meta_lockless_stat 1
set_cli lmv    cxl_meta_route_pct     100

# one measured run -> echoes "rate ownerOps idleOps serveHits"
runone(){ # par route
	set_cli lmv cxl_meta_route "$2"
	set_mds cxl_xattr_perf_dump 2 >/dev/null 2>&1
	sudo lctl set_param 'ldlm.namespaces.*mdc*.lru_size=clear' >/dev/null 2>&1
	local b0 b1; b0=$(mdops "${mds[0]}"); b1=$(mdops "${mds[1]}")
	local out rate; out=$($MPIRUN ./statload "$DIR" 1 "$1" "$SECS" 2>/dev/null)
	rate=$(printf '%s\n' "$out" | sed -n 's/.*= \([0-9]*\) stat\/s/\1/p' | awk '{s+=$1} END{print s+0}')
	local a0 a1; a0=$(mdops "${mds[0]}"); a1=$(mdops "${mds[1]}")
	echo "${rate:-0} $(( a0 - b0 )) $(( a1 - b1 )) $(mds_hits "${mds[1]}")"
}

echo
printf '%-6s | %-22s | %-34s | %-7s\n' "PAR" "route=0 (owner only)" "route=1 (CXL spread)" "speedup"
printf '%-6s | %-10s %-10s | %-9s %-9s %-9s | \n' "" "rate" "ownerOps" "rate" "ownerOps" "idleOps"
echo  "-------+------------------------+------------------------------------+--------"
for par in $PARS; do
	r0=($(runone "$par" 0))
	r1=($(runone "$par" 1))
	sp=$(awk -v a="${r0[0]}" -v b="${r1[0]}" 'BEGIN{ if(a>0) printf "%.2f", b/a; else printf "?" }')
	printf '%-6s | r=%-8s s6=%-8s | r=%-8s s6=%-8s s7=%-8s | %sx  (hits=%s)\n' \
		"$par" "${r0[0]}" "${r0[1]}" "${r1[0]}" "${r1[1]}" "${r1[2]}" "$sp" "${r1[3]}"
	printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
		"$par" "${r0[0]}" "${r0[1]}" "${r1[0]}" "${r1[1]}" "${r1[2]}" "${r1[3]}" >> "$OUT/sweep.tsv"
done

set_cli lmv    cxl_meta_route         0
set_cli lustre cxl_meta_lockless_stat 0

cat <<EOT

=================================================================
READ THE RESULT  (sweep saved to $OUT/sweep.tsv)
 - route=0 'ownerOps' (s6) is the owner MDT's load. As PAR rises it climbs,
   then PLATEAUS -> that plateau is the single-MDT saturation point.
 - At/above the plateau, route=1 should show s6 ~= s7 and rate ~2x of route=0:
   that ratio is the throughput win (the single-inode case striping can't fix).
 - If the route=0 ownerOps/rate KEEPS rising to the largest PAR (never flat),
   this client cannot saturate the MDS -> add client nodes via MPIRUN and rerun.
 - 'hits' must be ~= the idle-MDT ops; if hits<<idleOps the records are being
   evicted (array too small) -- shrink the working set is already 1 file here,
   so high hits is expected.
cleanup: sudo rm -rf $DIR ; reset MDS: cxl_meta_publish=0 cxl_meta_serve=0
=================================================================
EOT
