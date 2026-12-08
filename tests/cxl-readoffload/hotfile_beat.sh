#!/bin/bash
#
# CXL read-offload -- the BEAT case: a single (or tiny) hot inode.
#
# DNE striping distributes files BY NAME HASH, so it cannot split one inode
# across MDTs: a single hot file sits on one MDT and striping gives ZERO
# balancing. CXL routes that inode's getattrs round-robin, so every MDS serves
# it -- the one case where shared CXL strictly BEATS balanced/striping.
#
# This stats HOTSET file(s) in a STRIPED directory (so "balanced" is genuinely
# applied) from PAR threads, under route=0 (best striping can do) vs route=1
# (CXL), and reports the aggregate stat/s + the per-MDS split. With HOTSET=1 the
# striped baseline is pinned to one MDT and CXL ~doubles it; sweep HOTSET up to
# watch the win shrink as striping's hash distribution finally balances the set.
#
# Run from a Lustre client (single node; multiple client nodes amplify it).
#   env MDS_HOSTS="s6 s7" SSH_USER=user REMOTE_SUDO_PASSWORD=user \
#       LUSTRE=/mnt/lustre HOTSET=1 PAR=16 SECS=20 ./hotfile_beat.sh
# ---------------------------------------------------------------------------
set -u

MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}
SSH_USER=${SSH_USER:-user}
REMOTE_SUDO_PASSWORD=${REMOTE_SUDO_PASSWORD:-user}
CLIENT_SUDO_PASSWORD=${CLIENT_SUDO_PASSWORD:-$REMOTE_SUDO_PASSWORD}
LUSTRE=${LUSTRE:-/mnt/lustre}
DIR=${DIR:-$LUSTRE/cxl-ro-beat}
HOTSET=${HOTSET:-1}        # number of hot inodes (1 = the cleanest beat)
PAR=${PAR:-16}             # stat threads per statload process
SECS=${SECS:-20}
# Multi-node: set MPIRUN to launch one statload PER rank across client nodes for
# a harder saturation, e.g. MPIRUN="mpirun -np 4 -hostfile ~/clients". statload
# must exist at this same path on every node (shared FS, or copy it). Each rank
# runs PAR threads -> ranks*PAR total stat streams; the script sums their rates.
# Empty (default) = this client only.
MPIRUN=${MPIRUN:-}
OUT=${OUT:-$PWD/results-beat-$(hostname -s)}

mkdir -p "$OUT"; : > "$OUT/rates.txt"

set_mds(){ local h; for h in $MDS_HOSTS; do
	ssh "$SSH_USER@$h" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' sh -c 'echo $2 > /sys/module/obdclass/parameters/$1'" 2>/dev/null
done; }
set_cli(){ printf '%s\n' "$CLIENT_SUDO_PASSWORD" | sudo -S -p '' sh -c "echo $3 > /sys/module/$1/parameters/$2"; }
mdops(){ ssh "$SSH_USER@$1" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' lctl get_param -n mdt.*.md_stats 2>/dev/null | awk '/samples/{s+=\$2} END{print s+0}'" 2>/dev/null | tr -d '\r'; }
mds_meta(){ ssh "$SSH_USER@$1" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' sh -c 'echo 1 > /sys/module/obdclass/parameters/cxl_xattr_perf_dump; dmesg | grep \"META getattr\" | tail -1'" 2>/dev/null | tr -d '\r'; }

command -v lfs >/dev/null || { echo "run on a Lustre client"; exit 2; }
[ -e /sys/module/lmv/parameters/cxl_meta_route ] || { echo "branch not installed on this client"; exit 2; }

echo "[build] statload"; make >/dev/null || { echo "build failed"; exit 2; }

echo "[setup] MDS publish+serve+counters on; striped dir; create $HOTSET hot inode(s) ..."
set_mds cxl_meta_publish 1; set_mds cxl_meta_serve 1; set_mds cxl_xattr_perf_debug 1
sudo rm -rf "$DIR"; sudo lfs setdirstripe -c 2 "$DIR"; sudo chown "$(id -un)" "$DIR"
seq 1 "$HOTSET" | sed "s|^|$DIR/f|" | xargs -P8 -n64 touch
echo "  hot inode placement (mdtidx by name hash):"
for i in $(seq 1 "$HOTSET"); do [ "$i" -le 4 ] && echo "    f$i -> MDT$(lfs getstripe -m "$DIR/f$i" 2>/dev/null)"; done

run(){ # label route
	echo
	echo "=== $1  (HOTSET=$HOTSET, route=$2, $PAR threads, ${SECS}s) ==="
	set_cli lustre cxl_meta_lockless_stat 1
	set_cli lmv    cxl_meta_route_pct     100
	set_cli lmv    cxl_meta_route         "$2"
	set_mds cxl_xattr_perf_dump 2 >/dev/null 2>&1
	sudo lctl set_param 'ldlm.namespaces.*mdc*.lru_size=clear' >/dev/null 2>&1
	declare -A B; local h
	for h in $MDS_HOSTS; do B[$h]=$(mdops "$h"); done
	local out rate
	# one statload locally, or one per rank across nodes via MPIRUN; sum rates
	out=$($MPIRUN ./statload "$DIR" "$HOTSET" "$PAR" "$SECS" 2>/dev/null)
	rate=$(printf '%s\n' "$out" | sed -n 's/.*= \([0-9]*\) stat\/s/\1/p' | awk '{s+=$1} END{print s+0}')
	echo "  client (aggregate ${rate} stat/s over $(printf '%s\n' "$out" | grep -c 'stat/s') process(es)):"
	printf '%s\n' "$out" | sed 's/^/    /'
	echo "  per-MDS metadata ops (delta):"
	for h in $MDS_HOSTS; do local a; a=$(mdops "$h"); printf "    %-12s += %d\n" "$h" "$(( a - ${B[$h]} ))"; done
	for h in $MDS_HOSTS; do echo "    $h: $(mds_meta "$h")"; done
	printf '%s %s\n' "$1" "${rate:-0}" >> "$OUT/rates.txt"
}

run balanced 0      # striped dir, routing OFF = the best DNE striping can do
run cxl      1      # routing ON = CXL serves the inode from every MDS

set_cli lustre cxl_meta_lockless_stat 0
set_cli lmv    cxl_meta_route         0

# --- verdict ---
rb=$(awk '/^balanced/{print $2}' "$OUT/rates.txt"); rc=$(awk '/^cxl/{print $2}' "$OUT/rates.txt")
echo
echo "================= BEAT VERDICT (HOTSET=$HOTSET) ================="
printf "  balanced (striped, route off): %s stat/s\n" "${rb:-?}"
printf "  cxl      (route on):           %s stat/s\n" "${rc:-?}"
if [ "${rb:-0}" -gt 0 ] 2>/dev/null && [ "${rc:-0}" -gt 0 ] 2>/dev/null; then
	awk -v b="$rb" -v c="$rc" 'BEGIN{printf "  speedup cxl/balanced: %.2fx\n", c/b}'
fi
cat <<EOT
  Expect for HOTSET=1: balanced is pinned to ONE MDT (striping cannot split a
  single inode), the per-MDS split is ~100/0; CXL is ~50/50 and ~2x the rate.
  This is the case DNE striping structurally cannot fix -- the BEAT.
  Sweep HOTSET=1,2,4,8,... to see the win shrink as the hash finally balances
  the set (that crossover is itself a nice figure).
  cleanup: sudo rm -rf $DIR
=================================================================
EOT
