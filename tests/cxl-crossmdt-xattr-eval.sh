#!/bin/bash
#
# cxl-crossmdt-xattr-eval.sh
#
# Evaluation driver for branch cxl-crossmdt-xattr-publish: does owner-side
# publishing of LMA/LOV/LMV into the shared CXL pool let cross-MDT metadata
# reads HIT the pool (remote_get_hit > 0) instead of issuing OUT_XATTR_GET
# RPCs?  Runs ONE config per invocation via CONFIG=<name> (set on BOTH MDTs).
# All three are the SAME binary -- NO rebuild between them, only a runtime knob:
#   CONFIG=vanilla   : cache_enable=0           -> NON-CXL baseline; all xattr
#                      ops fall back to OSD/RPC (stock Lustre, same binary).
#   CONFIG=cxl-nopub : cache_enable=1 publish=0 -> CXL local cache + read-
#                      through only; cross-MDT create-time publishing OFF.
#   CONFIG=cxl-full  : cache_enable=1 publish=1 -> owner publishes LMA/LOV/LMV.
#   CONFIG=all       : run all three back-to-back (optional).
# Build once; run each config separately.  Rows accumulate in $RESULTS_TSV so
# you can compare across the separate runs.  vanilla is the floor (is CXL worth
# it?); cxl-full vs cxl-nopub isolates the create-time publishing contribution.
#
# ---------------------------------------------------------------------------
# EXECUTION MODEL  (read this — it answers "who does what")
# ---------------------------------------------------------------------------
#   CLIENT (C3, this node):
#     - LAUNCHES the workload against the client mount $LUSTRE.
#     - Creates a STRIPED directory (lfs setdirstripe -c $STRIPE_COUNT) so
#       entries/objects spread across BOTH MDTs -> forces cross-MDT
#       (OUT_XATTR_GET / remote_get) metadata reads.
#     - Runs mdtest under that striped dir (or a plain create+stat+getstripe
#       fallback if mdtest/mpirun are absent).
#     - Sets NOTHING that lives on the servers except via SSH below.
#
#   MDT0 = $CTRL_HOST (S6) and MDT1 = $DIRECT_HOST (S7) — BOTH, symmetric:
#     - Each is an OWNER (publishes its own objects' LMA/LOV/LMV) AND a
#       cross-MDT READER (does remote_get for the other MDT's objects).
#       So the publish knob and the counters matter on BOTH nodes.
#     - The script (over SSH, with sudo) on BOTH MDTs:
#         * sets   /sys/module/obdclass/parameters/cxl_xattr_publish_enable
#         * enables/sys/module/obdclass/parameters/cxl_xattr_perf_debug
#         * resets counters (perf_dump=2) BEFORE each workload, dumps
#           (perf_dump=1) AFTER, and scrapes the [CXL_XATTR_ARRAY_PERF]
#           block from dmesg.  Because perf_dump=2 dumps-then-resets, the
#           after-dump reflects ONLY that workload window — no subtraction.
#     - ALWAYS restored on exit: publish_enable -> 1, perf_debug -> 0.
#
#   The interesting numbers come from the MDTs:
#     remote_get_hit*                  = cross-MDT CXL hits
#     populate_published_by_kind_*     = confirmed CXL publication by kind
#
# Usage from C3:
#   env LUSTRE=/mnt/lustre FSNAME=direct3 \
#       MDS_HOSTS="s6 s7" CTRL_HOST=s6 DIRECT_HOST=s7 \
#       SSH_USER=user REMOTE_SUDO_PASSWORD=user LOCAL_SUDO_PASSWORD=user \
#       STRIPE_COUNT=2 \
#       ./cxl-crossmdt-xattr-eval.sh
#
# Optional (throughput via mdtest): MDTEST_BIN=~/mdtest HOSTFILE=$HOME/hfile NP=48
# ---------------------------------------------------------------------------

LUSTRE=${LUSTRE:-/mnt/lustre}
FSNAME=${FSNAME:-lustre}
MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}
CTRL_HOST=${CTRL_HOST:-s6}          # MDT0
DIRECT_HOST=${DIRECT_HOST:-s7}      # MDT1
SSH_USER=${SSH_USER:-user}
SSH_OPTS=${SSH_OPTS:-"-o BatchMode=yes -o ConnectTimeout=8"}
REMOTE_SUDO_PASSWORD=${REMOTE_SUDO_PASSWORD:-user}
LOCAL_SUDO_PASSWORD=${LOCAL_SUDO_PASSWORD:-$REMOTE_SUDO_PASSWORD}

STRIPE_COUNT=${STRIPE_COUNT:-2}           # -c for the striped parent dir
NFILES=${NFILES:-20000}                   # plain-fallback file count
# WHICH config to run.  ONE per invocation (no auto-sweep).  All three are the
# SAME binary -- NO rebuild between them; they differ only by runtime knobs:
#   vanilla   = cache_enable=0            (non-CXL baseline; all xattr -> RPC)
#   cxl-nopub = cache_enable=1 publish=0  (CXL local cache only)
#   cxl-full  = cache_enable=1 publish=1  (owner publishes LMA/LOV/LMV)
#   all       = run all three back-to-back (optional convenience)
CONFIG=${CONFIG:-cxl-full}
# Per-(config,host) result rows are appended here, so separate single-config
# runs accumulate into one comparison.  `cat` it after running all three.
RESULTS_TSV=${RESULTS_TSV:-/tmp/cxl_xattr_results.tsv}

# mdtest (optional). If MDTEST_BIN unset or not found -> plain fallback.
MDTEST_BIN=${MDTEST_BIN:-}
HOSTFILE=${HOSTFILE:-$HOME/hfile}
NP=${NP:-48}
MDTEST_N=${MDTEST_N:-1000}

OBD_PARAM=/sys/module/obdclass/parameters
CACHE_PARAM=$OBD_PARAM/cxl_xattr_cache_enable
PUBLISH_PARAM=$OBD_PARAM/cxl_xattr_publish_enable
PERF_DEBUG_PARAM=$OBD_PARAM/cxl_xattr_perf_debug
PERF_DUMP_PARAM=$OBD_PARAM/cxl_xattr_perf_dump

WORK=$LUSTRE/cxl_xattr_eval.$$
LOGDIR=${LOGDIR:-/tmp/cxl_xattr_eval.$$}

# ---------------------------------------------------------------------------
# Helpers (proven SSH/sudo pattern from cxl-seq-multiwriter-eval.sh)
# ---------------------------------------------------------------------------
die()  { echo "ERROR: $*" >&2; exit 1; }
warn() { echo "WARNING: $*" >&2; }
note() { echo "== $*"; }

config_knobs() {  # name -> "cache:pub"
	case "$1" in
		vanilla)   echo "0:0";;
		cxl-nopub) echo "1:0";;
		cxl-full)  echo "1:1";;
		*) die "unknown config '$1' (use vanilla | cxl-nopub | cxl-full)";;
	esac
}

local_sudo_cmd() { printf '%s\n' "$LOCAL_SUDO_PASSWORD" | sudo -S -p '' bash -lc "$*"; }

ssh_target() {
	local h="$1"; [[ "$h" == *@* ]] && printf '%s' "$h" || printf '%s@%s' "$SSH_USER" "$h"
}
remote_bash() {
	local h="$1"; shift
	# shellcheck disable=SC2086
	ssh $SSH_OPTS "$(ssh_target "$h")" "bash -lc $(printf '%q' "$*")"
}
remote_sudo_cmd() {
	local h="$1"; shift
	remote_bash "$h" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' $*"
}
remote_sudo_tee() {  # host value path
	remote_bash "$1" \
	  "printf '%s\n%s\n' '$REMOTE_SUDO_PASSWORD' '$2' | sudo -S -p '' tee '$3' >/dev/null"
}

# ---------------------------------------------------------------------------
# Per-MDT param control + counter scrape
# ---------------------------------------------------------------------------
set_cache()      { remote_sudo_tee "$1" "$2" "$CACHE_PARAM"   || warn "$1: set cache=$2 failed"; }
set_publish()    { remote_sudo_tee "$1" "$2" "$PUBLISH_PARAM" || warn "$1: set publish=$2 failed"; }
set_perf_debug() { remote_sudo_tee "$1" "$2" "$PERF_DEBUG_PARAM" || warn "$1: set perf_debug=$2 failed"; }
reset_counters() { remote_sudo_tee "$1" "2" "$PERF_DUMP_PARAM"  || warn "$1: counter reset failed"; }

# host -> writes the post-workload [CXL_XATTR_ARRAY_PERF] block to stdout.
# Marks the dmesg position, triggers a dump (perf_dump=1), returns only the
# lines this dump emitted.
dump_block() {  # host
	local host="$1" before
	before=$(remote_sudo_cmd "$host" "dmesg | wc -l" 2>/dev/null | tr -d '\r')
	remote_sudo_tee "$host" "1" "$PERF_DUMP_PARAM"
	remote_sudo_cmd "$host" "dmesg | tail -n +$(( ${before:-0} + 1 )) | grep 'CXL_XATTR_ARRAY_PERF'" \
		2>/dev/null | tr -d '\r'
}

# block_text counter_name -> value (0 if absent).  Exact key match via the '='.
ctr() {  # name  (block on stdin)
	grep -oE "$1=[0-9]+" | head -1 | cut -d= -f2
}

# ---------------------------------------------------------------------------
# Workload (CLIENT side) — striped dir forces cross-MDT reads
# ---------------------------------------------------------------------------
make_striped_dir() {  # path
	local d="$1"
	local u g
	u="$(id -un)"
	g="$(id -gn)"

	# Always use sudo for Lustre top-level test dirs.  Some mounts do not
	# allow user to create directly under /mnt/lustre.
	local_sudo_cmd "rm -rf '$d'; lfs setdirstripe -c '$STRIPE_COUNT' '$d' && chown '$u':'$g' '$d' && chmod 0777 '$d'" \
		|| die "cannot create writable striped dir $d (-c $STRIPE_COUNT)"

	[ -d "$d" ] || die "striped dir was not created: $d"
	[ -w "$d" ] || die "striped dir is not writable by $(id -un): $d"

	lfs getdirstripe "$d" > "$LOGDIR/striped.layout" 2>&1 || true
}

run_workload() {  # dir tag -> echoes throughput summary line(s)
	local dir="$1" tag="$2" rc
	local test_no="${MDTEST_TEST:-1}"
	local setup_no="${MDTEST_SETUP:-1}"
	local trial_no="${MDTEST_TRIAL:-1}"
	local timeout_s="${MDTEST_TIMEOUT:-1800}"

	if [ -n "$MDTEST_BIN" ] && command -v mpirun >/dev/null 2>&1 && [ -x "$MDTEST_BIN" ]; then
		note "client: mdtest np=$NP -n $MDTEST_N under striped dir"

		# Run from LOGDIR so mdtest's test/setup/trial log files do not collide
		# with old files in ~/lustre-local/tests.  Pipe defaults in case this
		# mdtest build asks for test/setup/trial numbers.
		(
			cd "$LOGDIR" || exit 1
			printf '%s\n%s\n%s\n' "$test_no" "$setup_no" "$trial_no" | \
				timeout "$timeout_s" mpirun --hostfile "$HOSTFILE" -np "$NP" "$MDTEST_BIN" \
					-n "$MDTEST_N" -i 1 -u -F -d "$dir/" -w 1024
		) > "$LOGDIR/mdtest.$tag.log" 2>&1
		rc=$?

		if [ "$rc" -ne 0 ]; then
			warn "mdtest returned nonzero rc=$rc; see $LOGDIR/mdtest.$tag.log"
			tail -n 80 "$LOGDIR/mdtest.$tag.log" | sed 's/^/    /'
		fi

		grep -E 'File (creation|stat|read|removal)' \
			"$LOGDIR/mdtest.$tag.log" | sed 's/^/    /'
	else
		note "client: plain create+stat+getstripe ($NFILES files) under striped dir"
		local i
		for ((i = 0; i < NFILES; i++)); do : > "$dir/f$i"; done
		ls -l "$dir" > /dev/null 2>&1
		lfs getstripe "$dir"/f* > /dev/null 2>&1 || true
		stat "$dir"/f* > /dev/null 2>&1 || true
		echo "    plain: created+statted $NFILES files"
	fi
}

# ---------------------------------------------------------------------------
# Restore + preflight
# ---------------------------------------------------------------------------
restore_all() {
	local h
	for h in $MDS_HOSTS; do
		set_cache "$h" 1; set_publish "$h" 1; set_perf_debug "$h" 0
	done
	rm -rf "$WORK" 2>/dev/null || local_sudo_cmd "rm -rf '$WORK'" 2>/dev/null || true
}
trap restore_all EXIT

preflight() {
	local h
	command -v lfs >/dev/null || die "lfs not found — run on the Lustre client (C3)"
	[ -d "$LUSTRE" ] || die "$LUSTRE missing"
	mkdir -p "$LOGDIR" || die "cannot mkdir LOGDIR=$LOGDIR"
	mkdir -p "$WORK" 2>/dev/null || local_sudo_cmd "mkdir -p '$WORK' && \
		chown '$(id -un)':'$(id -gn)' '$WORK'" || die "cannot create WORK=$WORK"
	for h in $MDS_HOSTS; do
		remote_bash "$h" "hostname >/dev/null" >/dev/null 2>&1 \
			|| die "cannot SSH $h (keys? SSH_USER=$SSH_USER?)"
		remote_sudo_cmd "$h" "test -e $CACHE_PARAM && test -e $PUBLISH_PARAM && test -e $PERF_DUMP_PARAM" \
			>/dev/null 2>&1 \
			|| die "$h missing cxl_xattr params — is cxl-crossmdt-xattr-publish built+loaded?"
	done
	note "preflight OK: hosts=[$MDS_HOSTS] logdir=$LOGDIR work=$WORK stripe=-c$STRIPE_COUNT"
}

# ---------------------------------------------------------------------------
# A/B phase
# ---------------------------------------------------------------------------
declare -A RES    # "host,label,metric" -> counter value
declare -A WTIME  # "label" -> workload wall-clock seconds (the perf number)
METRICS="\
remote_get_calls remote_get_hit \
remote_get_hit_lma remote_get_hit_lov remote_get_hit_lmv \
populate_by_kind_lma populate_by_kind_lov populate_by_kind_lmv \
populate_published_by_kind_lma populate_published_by_kind_lov populate_published_by_kind_lmv \
populate_bad_payload_by_kind_lma populate_bad_payload_by_kind_lov populate_bad_payload_by_kind_lmv \
populate_cache_disabled_by_kind_lma populate_cache_disabled_by_kind_lov populate_cache_disabled_by_kind_lmv \
populate_lock_fail_by_kind_lma populate_lock_fail_by_kind_lov populate_lock_fail_by_kind_lmv"

phase() {  # "label:cache:pub"
	local cfg="$1" host dir block m t0
	local label="${cfg%%:*}" rest="${cfg#*:}"
	local cache="${rest%%:*}" pub="${rest##*:}"

	note "PHASE $label  (cache_enable=$cache publish_enable=$pub on ALL MDTs)"
	for host in $MDS_HOSTS; do
		set_perf_debug "$host" 1
		set_cache      "$host" "$cache"
		set_publish    "$host" "$pub"
		reset_counters "$host"          # dump+reset: zero the window
	done

	dir="$WORK/$label"
	make_striped_dir "$dir"
	# PERFORMANCE: wall-clock of the workload (lower = better).  This is the
	# end-to-end perf number; per-op mdtest rates are in mdtest.<label>.log.
	t0=$SECONDS
	run_workload "$dir" "$label"
	sync
	WTIME["$label"]=$(( SECONDS - t0 ))
	note "PHASE $label wall-clock = ${WTIME[$label]}s"

	for host in $MDS_HOSTS; do
		block=$(dump_block "$host")
		echo "$block" > "$LOGDIR/perf.$host.$label"
		for m in $METRICS; do
			RES["$host,$label,$m"]=$(printf '%s\n' "$block" | ctr "$m")
		done
		# Accumulate one row per (config,host) so separate single-config
		# invocations combine into one comparison file.
		[ -f "$RESULTS_TSV" ] || printf 'time\tconfig\thost\tcalls\thit\thit_lma\thit_lov\thit_lmv\tattempt_lma\tattempt_lov\tattempt_lmv\tpub_ok_lma\tpub_ok_lov\tpub_ok_lmv\tbad_payload_lma\tbad_payload_lov\tbad_payload_lmv\tcache_disabled_lma\tcache_disabled_lov\tcache_disabled_lmv\tlock_fail_lma\tlock_fail_lov\tlock_fail_lmv\twall_s\n' > "$RESULTS_TSV"
		printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
			"$(date +%F-%T)" "$label" "$host" \
			"${RES[$host,$label,remote_get_calls]:-NA}" \
			"${RES[$host,$label,remote_get_hit]:-NA}" \
			"${RES[$host,$label,remote_get_hit_lma]:-NA}" \
			"${RES[$host,$label,remote_get_hit_lov]:-NA}" \
			"${RES[$host,$label,remote_get_hit_lmv]:-NA}" \
			"${RES[$host,$label,populate_by_kind_lma]:-NA}" \
			"${RES[$host,$label,populate_by_kind_lov]:-NA}" \
			"${RES[$host,$label,populate_by_kind_lmv]:-NA}" \
			"${RES[$host,$label,populate_published_by_kind_lma]:-NA}" \
			"${RES[$host,$label,populate_published_by_kind_lov]:-NA}" \
			"${RES[$host,$label,populate_published_by_kind_lmv]:-NA}" \
			"${RES[$host,$label,populate_bad_payload_by_kind_lma]:-NA}" \
			"${RES[$host,$label,populate_bad_payload_by_kind_lov]:-NA}" \
			"${RES[$host,$label,populate_bad_payload_by_kind_lmv]:-NA}" \
			"${RES[$host,$label,populate_cache_disabled_by_kind_lma]:-NA}" \
			"${RES[$host,$label,populate_cache_disabled_by_kind_lov]:-NA}" \
			"${RES[$host,$label,populate_cache_disabled_by_kind_lmv]:-NA}" \
			"${RES[$host,$label,populate_lock_fail_by_kind_lma]:-NA}" \
			"${RES[$host,$label,populate_lock_fail_by_kind_lov]:-NA}" \
			"${RES[$host,$label,populate_lock_fail_by_kind_lmv]:-NA}" \
			"${WTIME[$label]:-NA}" >> "$RESULTS_TSV"
	done
}

# ---------------------------------------------------------------------------
# Main — ONE config per invocation (CONFIG=...); 'all' runs the sweep.
# ---------------------------------------------------------------------------
preflight
case "$CONFIG" in
	all) TO_RUN="vanilla cxl-nopub cxl-full";;
	vanilla|cxl-nopub|cxl-full) TO_RUN="$CONFIG";;
	*) die "unknown CONFIG=$CONFIG (use vanilla | cxl-nopub | cxl-full | all)";;
esac
note "running config(s): $TO_RUN"
LABELS=""
for c in $TO_RUN; do phase "$c:$(config_knobs "$c")"; LABELS="$LABELS $c"; done

echo
note "==================== PERFORMANCE ===================="
# Wall-clock per config + speedup vs the vanilla (non-CXL) floor.  If mdtest
# was used, the per-op rates (esp. File stat / File creation) are the finer
# signal -- pull them from the logs noted below.
base_label=$(set -- $LABELS; echo "$1")     # first config = baseline floor
base_t=${WTIME[$base_label]:-0}
printf "  %-12s %10s %10s\n" "config" "wall_s" "vs_$base_label"
for l in $LABELS; do
	awk -v l="$l" -v t="${WTIME[$l]:-0}" -v b="$base_t" \
	  'BEGIN{ s=(t>0 && b>0)? sprintf("%.2fx", b/t) : "-";
	          printf "  %-12s %10s %10s\n", l, t, s }'
done
[ -n "$MDTEST_BIN" ] && note "per-op rates: $LOGDIR/mdtest.<config>.log (compare 'File stat' across configs)"

echo
note "==================== COUNTERS (why) ===================="
for host in $MDS_HOSTS; do
	echo "--- $host ---"
	printf "  %-22s" "metric"; for l in $LABELS; do printf " %12s" "$l"; done; echo
	for m in $METRICS; do
		printf "  %-22s" "$m"
		for l in $LABELS; do printf " %12s" "${RES[$host,$l,$m]:-NA}"; done
		echo
	done
	for l in $LABELS; do
		c=${RES[$host,$l,remote_get_calls]:-0}; h=${RES[$host,$l,remote_get_hit]:-0}
		awk -v l="$l" -v c="$c" -v h="$h" 'BEGIN{ if (c>0) printf "  cross-MDT hit rate [%s] = %.1f%% (%d/%d)\n", l, 100*h/c, h, c }'
	done
done
echo
note "ran config(s): $LABELS   (single-config runs accumulate in $RESULTS_TSV)"
note "SUCCESS (cxl-full): populate_published_by_kind_lma/lov/lmv > 0 AND remote_get_hit_lma/lov/lmv > 0"
note "> 0 -- both ~0 for vanilla and cxl-nopub.  Compare across the 3 separate"
note "runs:   column -t $RESULTS_TSV"
[ -n "$MDTEST_BIN" ] && note "throughput: 'File stat' in $LOGDIR/mdtest.<config>.log per config."
note "logs: $LOGDIR"
