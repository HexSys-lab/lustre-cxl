#!/bin/bash
#
# cxl-seq-multiwriter-eval.sh
#
# Evaluation driver for the cxl-direct-multiwriter branch: can a
# secondary MDT (MDT1) allocate FID super-sequences directly from
# shared CXL — with two live writer nodes — correctly, observably, and
# without RPC to the sequence controller (MDT0)?
#
# Execution model (same as tests/cxl-cross-mdt-scout.sh, the proven
# pattern for this testbed):
#
#   C3 (this node)  runs the workloads against the client mount $LUSTRE
#   S6 / S7         provide counters + dmesg via SSH; the script also
#                   toggles seq_cxl_direct_enable on S7 remotely and
#                   ALWAYS restores it (and the width knobs) on exit.
#
# Steps (select with RUN_CASES; default "1 2rpc 3"):
#
#   1  no-regression : feature disabled (default state). Create files on
#      both MDTs; assert every CXL_DIRECT counter stays zero.
#   2rpc      : isolated RPC-only baseline.  After a clean/remount state,
#      keep seq_cxl_direct_enable=0, create on MDT1 until rpc_alloc_total
#      moves, and record rpc_alloc_ns.
#   2direct   : isolated CXL_DIRECT-only phase.  After another clean/remount
#      state, set seq_cxl_direct_enable=1, create on MDT1 until
#      direct_alloc_total moves, and record direct_alloc_ns.
#   2         : instructions only; kept to prevent accidentally running the
#      old back-to-back RPC+CXL_DIRECT measurement that contaminates state.
#   3  two-writer    : both nodes allocate concurrently under create
#      storms; assert counters AND that no two allocated ranges overlap
#      (the on-hardware refutation of the cross-host lost-CAS hazard).
#   4pre / 4post     : persistence. 4pre allocates via CXL_DIRECT and
#      records marker files + ranges; operator then remounts MDT1 (or
#      reboots S7) MANUALLY; 4post verifies the ranges still resolve
#      and the markers are reachable.
#   5  (manual only) : prints the controller-down availability demo
#      instructions; performs no server actions itself.
#
# Usage from C3:
#
#   env \
#     LUSTRE=/mnt/lustre \
#     FSNAME=lustre \
#     MDS_HOSTS="s6 s7" \
#     DIRECT_HOST=s7 \
#     SSH_USER=user \
#     REMOTE_SUDO_PASSWORD=user \
#     LOCAL_SUDO_PASSWORD=user \
#     RUN_CASES="1 2rpc 3" \
#     ./cxl-seq-multiwriter-eval.sh
#
# Requirements (same as the scout):
#   - run as the normal client user on C3 (NOT under sudo: sudo breaks
#     the SSH identity towards S6/S7),
#   - SSH from C3 to S6/S7 as $SSH_USER,
#   - sudo on S6/S7 for: /sys/module/fid/parameters/*,
#     /sys/module/fld/parameters/*, /sys/kernel/debug/lustre/seq/*,
#     dmesg,
#   - local sudo on C3 only for the client seq width knob (debugfs) and
#     for creating the work dir under $LUSTRE if the mount root is not
#     user-writable.

# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------
LUSTRE=${LUSTRE:-/mnt/lustre}
FSNAME=${FSNAME:-lustre}

MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}
# The node whose MDT allocates via CXL_DIRECT (the non-controller MDT).
DIRECT_HOST=${DIRECT_HOST:-s7}
DIRECT_MDT_IDX=${DIRECT_MDT_IDX:-1}          # lfs mkdir -i index for it
CONTROLLER_MDT_IDX=${CONTROLLER_MDT_IDX:-0}

SSH_USER=${SSH_USER:-user}
SSH_OPTS=${SSH_OPTS:-"-o BatchMode=yes -o ConnectTimeout=8"}
REMOTE_SUDO_PASSWORD=${REMOTE_SUDO_PASSWORD:-user}
LOCAL_SUDO_PASSWORD=${LOCAL_SUDO_PASSWORD:-$REMOTE_SUDO_PASSWORD}

RUN_CASES=${RUN_CASES:-"1 2rpc 3"}

# Workload sizes.  Plain file creates — no mdtest/MPI needed: sequence
# allocation is triggered by create volume + the width knobs below.
NFILES_REGRESS=${NFILES_REGRESS:-500}        # step 1, per MDT
NFILES_DIRECT=${NFILES_DIRECT:-4096}         # step 2
NFILES_STORM=${NFILES_STORM:-4096}           # step 3, per MDT

# Width knobs (runtime debugfs, restored on exit).
#  - CLIENT_WIDTH: FIDs per client meta-sequence; small => the client
#    asks the MDT for a new sequence every CLIENT_WIDTH creates.
#  - SERVER_META_WIDTH: how much of the (2^30-wide) super range the MDT
#    grants per request; large => the super range exhausts after
#    2^30/SERVER_META_WIDTH grants and the super-seq allocation
#    (CXL_DIRECT on $DIRECT_HOST) fires.
# Defaults: a new super-seq allocation roughly every
#    (2^30/SERVER_META_WIDTH) * CLIENT_WIDTH = 2 * 64 = 128 creates.
CLIENT_WIDTH=${CLIENT_WIDTH:-64}
SERVER_META_WIDTH=${SERVER_META_WIDTH:-$((1 << 29))}

# Step 4 probe loop.  Do not require a fixed 200k/2M creates; create
# in batches and stop as soon as the CXL_DIRECT counter moves.
DIRECT_PROBE_BATCH=${DIRECT_PROBE_BATCH:-4096}
# Step 2 uses the same adaptive batch knob by default.
# Keep a separate name so Step 2 can be tuned independently, but never
# leave it empty: an empty/zero batch causes an infinite "after 0 creates" loop.
STEP2_PROBE_BATCH=${STEP2_PROBE_BATCH:-$DIRECT_PROBE_BATCH}
DIRECT_PROBE_MAX_FILES=${DIRECT_PROBE_MAX_FILES:-250000}
DIRECT_AUDIT_WATCH_TIMEOUT=${DIRECT_AUDIT_WATCH_TIMEOUT:-600}

# Step 4 post-remount checks can race with Lustre recovery.
FS_READY_TIMEOUT=${FS_READY_TIMEOUT:-60}
FID2PATH_RETRIES=${FID2PATH_RETRIES:-5}
FID2PATH_RETRY_SLEEP=${FID2PATH_RETRY_SLEEP:-1}

FID_PARAM=/sys/module/fid/parameters
FLD_PARAM=/sys/module/fld/parameters
SEQ_DEBUGFS=/sys/kernel/debug/lustre/seq

WORK=$LUSTRE/cxl_seq_eval.$$
LOGDIR=${LOGDIR:-/tmp/cxl_seq_eval.$$}

PASS_LIST=(); FAIL_LIST=()

# ---------------------------------------------------------------------------
# Helpers (proven pattern from tests/cxl-cross-mdt-scout.sh)
# ---------------------------------------------------------------------------
die()  { echo "ERROR: $*" >&2; exit 1; }
warn() { echo "WARNING: $*" >&2; }
note() { echo "== $*"; }

local_sudo_cmd()
{
	printf '%s\n' "$LOCAL_SUDO_PASSWORD" | sudo -S -p '' bash -lc "$*"
}

ssh_target()
{
	local host="$1"
	[[ "$host" == *@* ]] && printf '%s' "$host" || \
		printf '%s@%s' "$SSH_USER" "$host"
}

remote_bash()
{
	local host="$1"; shift
	# shellcheck disable=SC2086
	ssh $SSH_OPTS "$(ssh_target "$host")" "bash -lc $(printf '%q' "$*")"
}

remote_sudo_cmd()
{
	local host="$1"; shift
	remote_bash "$host" \
		"printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' $*"
}

remote_sudo_tee_value()
{
	local host="$1" value="$2" path="$3"
	remote_bash "$host" \
		"printf '%s\n%s\n' '$REMOTE_SUDO_PASSWORD' '$value' | sudo -S -p '' tee '$path' >/dev/null"
}

prepare_workdir()
{
	local user group
	user=${SUDO_USER:-$(id -un)}
	group=$(id -gn "$user" 2>/dev/null || id -gn)
	mkdir -p "$WORK" 2>/dev/null && return 0
	warn "Cannot create WORK=$WORK as $(id -un); trying local sudo + chown"
	local_sudo_cmd "mkdir -p '$WORK' && chown '$user:$group' '$WORK'" || return 1
	touch "$WORK/.w.$$" 2>/dev/null && rm -f "$WORK/.w.$$"
}

# ---------------------------------------------------------------------------
# Feature switch + width knobs — ALWAYS restored on exit
# ---------------------------------------------------------------------------
set_direct_enable()      # host value
{
	remote_sudo_tee_value "$1" "$2" "$FID_PARAM/seq_cxl_direct_enable" \
		|| warn "failed to set seq_cxl_direct_enable=$2 on $1"
}

remote_srv_width_file()  # host mdt_idx -> echoes srv dir path or empty
{
	local host="$1" idx="$2" mdt_hex
	printf -v mdt_hex "%04x" "$idx"

	# Search inside sudo bash and use find, not shell glob expansion.
	# This avoids false "no srv seq dir" when /sys/kernel/debug is not
	# traversable by the non-root shell before sudo is applied.
	remote_sudo_cmd "$host" 		"find '$SEQ_DEBUGFS' -maxdepth 1 -mindepth 1 -type d -name 'srv-*MDT${mdt_hex}*' -print -quit 2>/dev/null" 		2>/dev/null | tr -d '\r'
}

remote_seq_debugfs_dump() # host -> prints seq debugfs dirs for diagnostics
{
	remote_sudo_cmd "$1" 		"echo 'debugfs seq dirs:'; find '$SEQ_DEBUGFS' -maxdepth 1 -mindepth 1 -type d -printf '%f\n' 2>/dev/null | sort" 		2>/dev/null | tr -d '\r'
}

local_cli_width_files()  # mdt_idx -> echoes width paths (client side, may be several)
{
	local idx="$1" mdt_hex
	printf -v mdt_hex "%04x" "$idx"

	# Use the same pattern that works manually on C3.  The quoted
	# debugfs prefix plus unquoted glob expands inside sudo bash, so
	# /sys/kernel/debug traversal happens as root, not as user.
	local_sudo_cmd "for d in '$SEQ_DEBUGFS'/cli-*MDT${mdt_hex}*; do [ -f \"\$d/width\" ] && printf '%s
' \"\$d/width\"; done" \
		2>/dev/null | tr -d '
'
}

declare -A SAVED_SRV_WIDTH SAVED_SRV_DIR
SAVED_CLI=()

save_and_set_widths()    # host mdt_idx
{
	local host="$1" idx="$2" d w f

	d=$(remote_srv_width_file "$host" "$idx")
	[ -n "$d" ] || { warn "no srv seq dir for MDT$idx on $host"; remote_seq_debugfs_dump "$host" | sed 's/^/    /' >&2; return 1; }
	w=$(remote_sudo_cmd "$host" "cat '$d/width'" 2>/dev/null | tr -d '\r')
	SAVED_SRV_DIR[$host]=$d; SAVED_SRV_WIDTH[$host]=$w
	note "$host: srv width $w -> $SERVER_META_WIDTH ($d)"
	remote_sudo_tee_value "$host" "$SERVER_META_WIDTH" "$d/width" || return 1
	# Read back: a silent failure to set the width is the difference
	# between "CXL_DIRECT never triggered" and "knob didn't take".
	w=$(remote_sudo_cmd "$host" "cat '$d/width'" 2>/dev/null | tr -d '\r')
	[ "$w" = "$SERVER_META_WIDTH" ] \
		|| warn "$host srv width read-back = $w (wanted $SERVER_META_WIDTH)"

	local cli_files
	cli_files=$(local_cli_width_files "$idx")
	if [ -z "$cli_files" ]; then
		warn "no C3 client seq width file for MDT$idx"
		local_sudo_cmd "find '$SEQ_DEBUGFS' -maxdepth 1 -mindepth 1 -type d -name '*MDT$(printf '%04x' "$idx")*' -print" \
			2>/dev/null | sed 's/^/    /' >&2
		return 1
	fi

	for f in $cli_files; do
		w=$(local_sudo_cmd "cat '$f'" 2>/dev/null)
		SAVED_CLI+=("$f=$w")
		note "C3: cli width $w -> $CLIENT_WIDTH ($f)"
		local_sudo_cmd "echo $CLIENT_WIDTH > '$f'" || return 1
	done
	return 0
}

restore_all()
{
	local host e f v

	for host in $MDS_HOSTS; do
		set_direct_enable "$host" 0
		if [ -n "${SAVED_SRV_DIR[$host]:-}" ]; then
			remote_sudo_tee_value "$host" \
				"${SAVED_SRV_WIDTH[$host]}" \
				"${SAVED_SRV_DIR[$host]}/width"
		fi
	done
	for e in "${SAVED_CLI[@]}"; do
		f=${e%%=*}; v=${e##*=}
		[ -n "$v" ] && local_sudo_cmd "echo $v > '$f'"
	done
}
trap restore_all EXIT

# ---------------------------------------------------------------------------
# Counter snapshots / deltas / assertions
# ---------------------------------------------------------------------------
snap()                   # tag — snapshot all stats files from all hosts
{
	local tag="$1" host
	for host in $MDS_HOSTS; do
		{
			remote_sudo_cmd "$host" "cat $FID_PARAM/seq_cxl_stats" 2>/dev/null
			remote_sudo_cmd "$host" "cat $FLD_PARAM/fld_insert_stats" 2>/dev/null
			remote_sudo_cmd "$host" "cat $FLD_PARAM/fld_grant_stats" 2>/dev/null
		} > "$LOGDIR/$tag.$host"
		remote_sudo_cmd "$host" "dmesg | grep -c 'CXL_SEQ_AUDIT'" \
			2>/dev/null | tr -d '\r' > "$LOGDIR/$tag.$host.auditcount"
	done
}

ctr()                    # tag host name -> value (0 if absent)
{
	awk -F= -v n="$3" '$1==n{print $2}' "$LOGDIR/$1.$2" 2>/dev/null | head -1
}

delta()                  # tag_before tag_after host name
{
	local b a
	b=$(ctr "$1" "$3" "$4"); a=$(ctr "$2" "$3" "$4")
	echo $(( ${a:-0} - ${b:-0} ))
}

audit_lines_since()      # tag_before host -> new [CXL_SEQ_AUDIT] lines
{
	local n
	n=$(cat "$LOGDIR/$1.$2.auditcount" 2>/dev/null); n=${n:-0}
	remote_sudo_cmd "$2" "dmesg | grep 'CXL_SEQ_AUDIT'" 2>/dev/null | \
		tail -n +"$((n + 1))"
}

ASSERT_FAILED=0
assert_eq()              # label actual expected
{
	if [ "$2" -eq "$3" ] 2>/dev/null; then
		echo "  OK   $1 = $2"
	else
		echo "  FAIL $1 = $2 (expected $3)"
		ASSERT_FAILED=1
	fi
}
assert_gt()              # label actual minimum-exclusive
{
	if [ "$2" -gt "$3" ] 2>/dev/null; then
		echo "  OK   $1 = $2 (> $3)"
	else
		echo "  FAIL $1 = $2 (expected > $3)"
		ASSERT_FAILED=1
	fi
}

# The invariants that must hold after EVERY step, on every host.
assert_safety_counters() # tag_before tag_after
{
	local host
	for host in $MDS_HOSTS; do
		assert_eq "$host cursor_fail"        "$(delta "$1" "$2" "$host" cursor_fail)" 0
		assert_eq "$host fixup_sanity_trips" "$(delta "$1" "$2" "$host" fixup_sanity_trips)" 0
		assert_eq "$host shrink_aborts"      "$(delta "$1" "$2" "$host" shrink_aborts)" 0
	done
}

step_result()            # name
{
	if [ "$ASSERT_FAILED" -eq 0 ]; then
		PASS_LIST+=("$1"); note "STEP $1: PASS"
	else
		FAIL_LIST+=("$1"); note "STEP $1: FAIL"
	fi
	ASSERT_FAILED=0
}

# The head-to-head paper number, computed from one run (RPC baseline +
# CXL_DIRECT phases of step 2): average ns per super-sequence allocation
# on each path and the speedup.  Guards divide-by-zero so a missing
# baseline prints NA instead of crashing.
latency_summary()        # rpc_total rpc_ns direct_total direct_ns
{
	awk -v rt="${1:-0}" -v rns="${2:-0}" -v dt="${3:-0}" -v dns="${4:-0}" 'BEGIN {
		ravg = (rt > 0) ? rns / rt : -1
		davg = (dt > 0) ? dns / dt : -1
		printf "== LATENCY ns/super-alloc: RPC=%s (n=%d)  CXL_DIRECT=%s (n=%d)\n",
			(ravg < 0 ? "NA" : sprintf("%.0f", ravg)), rt,
			(davg < 0 ? "NA" : sprintf("%.0f", davg)), dt
		if (ravg > 0 && davg > 0)
			printf "==   speedup RPC/CXL_DIRECT = %.1fx   (controller RPCs eliminated this run = %d)\n",
				ravg / davg, dt
	}'
}

# ---------------------------------------------------------------------------
# Workload: plain creates (no mdtest/MPI — creates alone drive seq alloc)
# ---------------------------------------------------------------------------
create_files()           # dir count [start_index]
{
	local dir="$1" count="$2" start="${3:-0}" i end
	if command -v createmany >/dev/null 2>&1 && [ "$start" -eq 0 ]; then
		createmany -o "$dir/f" "$count" > /dev/null
	elif [ -x /usr/lib64/lustre/tests/createmany ] && [ "$start" -eq 0 ]; then
		/usr/lib64/lustre/tests/createmany -o "$dir/f" "$count" > /dev/null
	else
		end=$((start + count))
		for ((i = start; i < end; i++)); do : > "$dir/f$i"; done
	fi
}

make_mdt_dir()           # mdt_idx name -> echoes dir
{
	local dir="$WORK/$2"
	lfs mkdir -i "$1" "$dir" 2>/dev/null || mkdir -p "$dir"
	echo "$dir"
}


make_mdt_dir_strict()           # mdt_idx name -> echoes dir
{
	local idx="$1" name="$2" dir err user group
	dir="$WORK/$name"
	err="$LOGDIR/lfs-mkdir.$name.err"

	user=${SUDO_USER:-$(id -un)}
	group=$(id -gn "$user" 2>/dev/null || id -gn)
	rm -rf "$dir"

	# lfs setdirstripe can require elevated privilege on this testbed.
	if ! lfs mkdir -i "$idx" "$dir" 2>"$err"; then
		if ! local_sudo_cmd "rm -rf '$dir'; lfs mkdir -i '$idx' '$dir' && chown '$user:$group' '$dir'" 2>"$err"; then
			echo "  FAIL lfs mkdir -i $idx $dir" >&2
			sed 's/^/    /' "$err" >&2
			return 1
		fi
	else
		chown "$user:$group" "$dir" 2>/dev/null || true
	fi

	echo "$dir"
}


wait_for_marker_files()  # dir -> wait until client can stat pre-remount markers
{
	local dir="$1" i
	for ((i = 0; i <= FS_READY_TIMEOUT; i++)); do
		if stat "$dir"/f0 >/dev/null 2>&1; then
			lfs df -h "$LUSTRE" > "$LOGDIR/s4post.lfsdf" 2>&1 || true
			return 0
		fi
		sleep 1
	done
	return 1
}

fid2path_retry()         # fid -> retry fid2path while recovery settles
{
	local fid="$1" i out
	out="$LOGDIR/s4post.fid2path.$(echo "$fid" | tr -cd '[:alnum:]_')"

	for ((i = 0; i <= FID2PATH_RETRIES; i++)); do
		if local_sudo_cmd "lfs fid2path '$LUSTRE' '$fid'" > "$out" 2>&1; then
			return 0
		fi
		sleep "$FID2PATH_RETRY_SLEEP"
	done
	return 1
}


# ---------------------------------------------------------------------------
# Preflight
# ---------------------------------------------------------------------------
preflight()
{
	local host
	command -v lfs >/dev/null || die "lfs not found — run on the Lustre client (C3)"
	[ -d "$LUSTRE" ] || die "$LUSTRE does not exist"
	mkdir -p "$LOGDIR" || die "cannot create LOGDIR=$LOGDIR"
	prepare_workdir || die "cannot create WORK=$WORK"

	for host in $MDS_HOSTS; do
		remote_bash "$host" "hostname >/dev/null" >/dev/null 2>&1 \
			|| die "cannot SSH to $host (keys? SSH_USER=$SSH_USER?)"
		remote_sudo_cmd "$host" \
			"test -e $FID_PARAM/seq_cxl_direct_enable && test -e $FID_PARAM/seq_cxl_stats && test -e $FLD_PARAM/fld_insert_stats" \
			>/dev/null 2>&1 \
			|| die "$host missing the cxl-direct-multiwriter params (branch installed? sudo password ok?)"
	done
	note "preflight OK: hosts=[$MDS_HOSTS] direct=$DIRECT_HOST logdir=$LOGDIR work=$WORK"
}

# ---------------------------------------------------------------------------
# Step 1 — no-regression (feature off)
# ---------------------------------------------------------------------------
step1_noregress()
{
	local host dir0 dir1

	note "STEP 1: no-regression with seq_cxl_direct_enable=0 everywhere"
	for host in $MDS_HOSTS; do set_direct_enable "$host" 0; done
	snap s1.before

	dir0=$(make_mdt_dir "$CONTROLLER_MDT_IDX" s1-mdt0)
	dir1=$(make_mdt_dir "$DIRECT_MDT_IDX"     s1-mdt1)
	create_files "$dir0" "$NFILES_REGRESS"
	create_files "$dir1" "$NFILES_REGRESS"

	snap s1.after
	for host in $MDS_HOSTS; do
		assert_eq "$host direct_alloc_total" \
			"$(delta s1.before s1.after "$host" direct_alloc_total)" 0
		assert_eq "$host client_cursor_advance" \
			"$(delta s1.before s1.after "$host" client_cursor_advance)" 0
	done
	assert_safety_counters s1.before s1.after
	step_result 1
}

# ---------------------------------------------------------------------------
# Step 2 — isolated single-writer latency probes
#
# IMPORTANT: The RPC and CXL_DIRECT latency phases must be run as separate
# operator-controlled cases with a clean/remount sequence state between them.
# Running RPC first and CXL_DIRECT second in one process warms MDT1 with a
# fresh RPC-allocated super-sequence, so the direct phase may never reach
# seq_client_alloc_super().
#
#   RUN_CASES=2rpc     : RPC-only baseline
#     - clean/remount state first
#     - seq_cxl_direct_enable=0
#     - create until rpc_alloc_total moves
#     - record rpc_alloc_ns
#
#   RUN_CASES=2direct  : CXL_DIRECT-only probe
#     - clean/remount state again
#     - seq_cxl_direct_enable=1
#     - create until direct_alloc_total moves
#     - record direct_alloc_ns
#
# RUN_CASES=2 is kept only as a guard/instructions case so the old
# back-to-back measurement is not accidentally repeated.
# ---------------------------------------------------------------------------
step2_stat_representative_files()  # dir created_count label
{
	local dir="$1" created="$2" label="$3"
	local mid last

	if [ "${created:-0}" -le 0 ] 2>/dev/null; then
		echo "  FAIL $label created no files to stat"
		ASSERT_FAILED=1
		return 1
	fi

	mid=$((created / 2))
	last=$((created - 1))
	if stat "$dir"/f0 "$dir"/f"$mid" "$dir"/f"$last" >/dev/null 2>&1; then
		echo "  OK   $label representative files stat: f0 f$mid f$last"
		return 0
	fi

	echo "  FAIL $label representative file stat failed: f0 f$mid f$last"
	ASSERT_FAILED=1
	return 1
}

step2_clean_state_notice() # phase-label
{
	cat <<-EOF
	== STEP 2 $1 precondition:
	   Run this phase after a clean sequence-state reset/remount.
	   Recommended operator sequence before this phase:
	     1. C3: sudo umount $LUSTRE
	     2. S7: sudo umount /mnt/mdt1; sleep 10; sudo mount -t lustre mdt1_pool/mdt1 /mnt/mdt1
	     3. C3: sudo mount -t lustre <MGS_NIDs>:/<FSNAME> $LUSTRE
	   This script does not perform the remount automatically.
	EOF
}

STEP2_CREATED=0
step2_probe_loop() # dir before_tag probe_tag host counter_name human_label
{
	local dir="$1" before="$2" probe="$3" host="$4" counter="$5" label="$6"
	local created=0 batch start_idx observed=0

	STEP2_CREATED=0
	# Defensive guard: STEP2_PROBE_BATCH must be a positive integer.
	# If it is empty, bash arithmetic treats it as 0 and the loop never
	# progresses, repeatedly printing "after 0 creates".
	case "${STEP2_PROBE_BATCH:-}" in
		''|*[!0-9]*)
			warn "invalid STEP2_PROBE_BATCH='${STEP2_PROBE_BATCH:-}' — using DIRECT_PROBE_BATCH=${DIRECT_PROBE_BATCH:-4096}"
			STEP2_PROBE_BATCH=${DIRECT_PROBE_BATCH:-4096}
			;;
	esac
	if [ "$STEP2_PROBE_BATCH" -le 0 ] 2>/dev/null; then
		warn "STEP2_PROBE_BATCH=$STEP2_PROBE_BATCH is not positive — using 4096"
		STEP2_PROBE_BATCH=4096
	fi

	while [ "$created" -lt "$NFILES_DIRECT" ]; do
		batch=$STEP2_PROBE_BATCH
		if [ $((created + batch)) -gt "$NFILES_DIRECT" ]; then
			batch=$((NFILES_DIRECT - created))
		fi

		start_idx=$created
		create_files "$dir" "$batch" "$start_idx"
		created=$((created + batch))
		STEP2_CREATED=$created
		sync

		snap "$probe"
		observed=$(delta "$before" "$probe" "$host" "$counter")
		if [ "${observed:-0}" -gt 0 ] 2>/dev/null; then
			note "$label captured after $created creates"
			return 0
		fi
		note "$label not observed yet after $created creates; continuing"
	done

	return 1
}

step2_prepare_single_phase() # phase-label
{
	local label="$1"

	note "STEP 2 $label: isolated latency probe on $DIRECT_HOST (widths: cli=$CLIENT_WIDTH srv=$SERVER_META_WIDTH max_files=$NFILES_DIRECT batch=$STEP2_PROBE_BATCH)"
	save_and_set_widths "$DIRECT_HOST" "$DIRECT_MDT_IDX" \
		|| { warn "width knobs unavailable — STEP 2 $label may not trigger an allocation"; return 1; }
	return 0
}

step2_rpc()
{
	local dir created r_alloc r_ns d_alloc

	note "STEP 2rpc: RPC-only baseline"
	step2_clean_state_notice "RPC-only"
	step2_prepare_single_phase "RPC-only baseline" || true

	note "STEP 2rpc: seq_cxl_direct_enable=0 — create until RPC super-alloc is observed or max files reached"
	set_direct_enable "$DIRECT_HOST" 0
	snap s2rpc.before

	dir=$(make_mdt_dir_strict "$DIRECT_MDT_IDX" s2-rpc-baseline) || {
		ASSERT_FAILED=1
		step_result 2rpc
		return
	}

	step2_probe_loop "$dir" s2rpc.before s2rpc.probe "$DIRECT_HOST" rpc_alloc_total "RPC super-alloc" || true
	created=$STEP2_CREATED
	snap s2rpc.after

	r_alloc=$(delta s2rpc.before s2rpc.after "$DIRECT_HOST" rpc_alloc_total)
	r_ns=$(delta s2rpc.before s2rpc.after "$DIRECT_HOST" rpc_alloc_ns)
	d_alloc=$(delta s2rpc.before s2rpc.after "$DIRECT_HOST" direct_alloc_total)

	echo "$created" > "$LOGDIR/s2rpc.created_count"
	echo "$r_alloc" > "$LOGDIR/s2rpc.rpc_alloc_total"
	echo "$r_ns" > "$LOGDIR/s2rpc.rpc_alloc_ns"

	note "STEP 2rpc: created=$created rpc_alloc_total=$r_alloc rpc_alloc_ns=$r_ns"
	assert_gt "$DIRECT_HOST rpc_alloc_total" "$r_alloc" 0
	assert_eq "$DIRECT_HOST direct_alloc_total while disabled" "$d_alloc" 0
	assert_safety_counters s2rpc.before s2rpc.after
	step2_stat_representative_files "$dir" "$created" "STEP 2rpc baseline"

	latency_summary "$r_alloc" "$r_ns" 0 0
	step_result 2rpc
}

step2_direct_only()
{
	local dir created d_alloc d_ins d_ns r_alloc

	note "STEP 2direct: CXL_DIRECT-only probe"
	step2_clean_state_notice "CXL_DIRECT-only"
	step2_prepare_single_phase "CXL_DIRECT-only" || true

	note "STEP 2direct: seq_cxl_direct_enable=1 — create until CXL_DIRECT super-alloc is observed or max files reached"
	set_direct_enable "$DIRECT_HOST" 1
	snap s2direct.before

	dir=$(make_mdt_dir_strict "$DIRECT_MDT_IDX" s2-cxl-direct) || {
		ASSERT_FAILED=1
		step_result 2direct
		return
	}

	step2_probe_loop "$dir" s2direct.before s2direct.probe "$DIRECT_HOST" direct_alloc_total "CXL_DIRECT super-alloc" || true
	created=$STEP2_CREATED
	snap s2direct.after

	d_alloc=$(delta s2direct.before s2direct.after "$DIRECT_HOST" direct_alloc_total)
	d_ins=$(delta s2direct.before s2direct.after "$DIRECT_HOST" direct_fld_insert_ok)
	d_ns=$(delta s2direct.before s2direct.after "$DIRECT_HOST" direct_alloc_ns)
	r_alloc=$(delta s2direct.before s2direct.after "$DIRECT_HOST" rpc_alloc_total)

	echo "$created" > "$LOGDIR/s2direct.created_count"
	echo "$d_alloc" > "$LOGDIR/s2direct.direct_alloc_total"
	echo "$d_ns" > "$LOGDIR/s2direct.direct_alloc_ns"

	note "STEP 2direct: created=$created direct_alloc_total=$d_alloc direct_alloc_ns=$d_ns rpc_alloc_total=$r_alloc"
	assert_gt "$DIRECT_HOST direct_alloc_total" "$d_alloc" 0
	assert_eq "$DIRECT_HOST fld self-registrations == allocations" "$d_ins" "$d_alloc"
	assert_eq "$DIRECT_HOST direct_fld_insert_fail" \
		"$(delta s2direct.before s2direct.after "$DIRECT_HOST" direct_fld_insert_fail)" 0
	assert_eq "$DIRECT_HOST rpc_alloc_total while direct enabled" "$r_alloc" 0
	assert_safety_counters s2direct.before s2direct.after

	note "new audit lines on $DIRECT_HOST:"
	audit_lines_since s2direct.before "$DIRECT_HOST" | tee "$LOGDIR/s2direct.audit.$DIRECT_HOST" | sed 's/^/    /'
	grep -q "path=CXL_DIRECT" "$LOGDIR/s2direct.audit.$DIRECT_HOST" \
		|| { echo "  FAIL no path=CXL_DIRECT audit line"; ASSERT_FAILED=1; }

	step2_stat_representative_files "$dir" "$created" "STEP 2direct CXL_DIRECT"
	latency_summary 0 0 "$d_alloc" "$d_ns"
	step_result 2direct
}

step2_split_instructions()
{
	cat <<-EOF

	STEP 2 is now split into independent phases to avoid state contamination.

	Do NOT run RPC and CXL_DIRECT back-to-back in one invocation for latency,
	because the RPC phase can allocate a fresh super-sequence and prevent the
	subsequent CXL_DIRECT phase from reaching seq_client_alloc_super().

	Run A — RPC-only baseline:
	  1. Clean/remount C3 client and MDT1/S7.
	  2. Run:
	     env LUSTRE=$LUSTRE FSNAME=$FSNAME MDS_HOSTS="$MDS_HOSTS" \\
	         DIRECT_HOST=$DIRECT_HOST SSH_USER=$SSH_USER \\
	         REMOTE_SUDO_PASSWORD=... LOCAL_SUDO_PASSWORD=... \\
	         NFILES_DIRECT=$NFILES_DIRECT RUN_CASES="2rpc" \\
	         ./cxl-seq-multiwriter-eval.sh

	Run B — CXL_DIRECT-only:
	  1. Clean/remount C3 client and MDT1/S7 again.
	  2. Run:
	     env LUSTRE=$LUSTRE FSNAME=$FSNAME MDS_HOSTS="$MDS_HOSTS" \\
	         DIRECT_HOST=$DIRECT_HOST SSH_USER=$SSH_USER \\
	         REMOTE_SUDO_PASSWORD=... LOCAL_SUDO_PASSWORD=... \\
	         NFILES_DIRECT=$NFILES_DIRECT RUN_CASES="2direct" \\
	         ./cxl-seq-multiwriter-eval.sh
	EOF
	PASS_LIST+=("2-instructions")
}
# ---------------------------------------------------------------------------
# Step 3 — two writers + the range-overlap proof
# ---------------------------------------------------------------------------
step3_storm()
{
	local dir0 dir1 host

	note "STEP 3: concurrent allocation storm on both MDTs + overlap check"
	set_direct_enable "$DIRECT_HOST" 1
	# Shrink the controller side too so BOTH nodes allocate frequently.
	save_and_set_widths "${MDS_HOSTS%% *}" "$CONTROLLER_MDT_IDX" \
		|| warn "controller width knobs unavailable"
	snap s3.before

	dir0=$(make_mdt_dir "$CONTROLLER_MDT_IDX" s3-mdt0)
	dir1=$(make_mdt_dir "$DIRECT_MDT_IDX"     s3-mdt1)
	create_files "$dir0" "$NFILES_STORM" &
	local pid0=$!
	create_files "$dir1" "$NFILES_STORM" &
	local pid1=$!
	wait $pid0 $pid1
	sync

	snap s3.after
	assert_safety_counters s3.before s3.after
	for host in $MDS_HOSTS; do
		note "$host grant stats delta: handoff=$(delta s3.before s3.after "$host" acquire_handoff_recv 2>/dev/null) timeouts=$(delta s3.before s3.after "$host" timeouts 2>/dev/null)"
	done

	# THE overlap check: collect every super-alloc audit line from both
	# hosts (full dmesg, both paths), extract [old_start, new_start),
	# sort, and assert no two ranges intersect.  Any overlap means two
	# nodes reserved the same FID space — the lost-CAS corruption F1
	# exists to prevent.
	for host in $MDS_HOSTS; do
		remote_sudo_cmd "$host" "dmesg | grep 'CXL_SEQ_AUDIT] super-alloc'" 2>/dev/null
	done | grep -o 'old_start=[0-9]* new_start=[0-9]*' | \
		awk '{ gsub(/[a-z_=]+/," "); print $1, $2 }' | sort -n | \
		awk 'NR>1 && $1 < prev_end {
			printf "  FAIL OVERLAP: [%s,...) intersects previous [..,%s)\n", $1, prev_end; bad=1 }
		     { prev_end = $2 }
		     END { if (!bad) print "  OK   no overlapping super-sequence reservations"; exit bad }' \
		|| ASSERT_FAILED=1
	step_result 3
}


# ---------------------------------------------------------------------------
# Live CXL_DIRECT audit capture for Step 4pre
# ---------------------------------------------------------------------------
start_direct_audit_watch()  # host outfile
{
	local host="$1" outfile="$2"
	: > "$outfile"

	remote_sudo_cmd "$host" \
		"timeout ${DIRECT_AUDIT_WATCH_TIMEOUT}s dmesg -w | grep --line-buffered -E '\\[CXL_SEQ_AUDIT\\].*path=CXL_DIRECT|seq_client_alloc_super path=CXL_DIRECT rc=0'" \
		> "$outfile" 2>/dev/null &
	echo $!
}

stop_direct_audit_watch() # pid
{
	local pid="$1"
	[ -n "$pid" ] || return 0
	kill "$pid" >/dev/null 2>&1 || true
	wait "$pid" >/dev/null 2>&1 || true
}

# ---------------------------------------------------------------------------
# Step 4 — persistence (verification halves; the remount itself is MANUAL)
# ---------------------------------------------------------------------------
step4_pre()
{
	local dir d_alloc d_ins marker_count audit_pid audit_file
	local total_created=0 batch start_idx last_idx marker_mid

	note "STEP 4pre: force CXL_DIRECT, prove it fired, then record markers"
	set_direct_enable "$DIRECT_HOST" 1
	if ! save_and_set_widths "$DIRECT_HOST" "$DIRECT_MDT_IDX"; then
		echo "  FAIL width knobs unavailable for MDT$DIRECT_MDT_IDX on $DIRECT_HOST"
		echo "       This is a setup/discovery failure, not a CXL_DIRECT result."
		echo "       Check on $DIRECT_HOST: sudo find $SEQ_DEBUGFS -maxdepth 1 -type d -name 'srv-*MDT$(printf '%04x' "$DIRECT_MDT_IDX")*' -print"
		ASSERT_FAILED=1
		step_result 4pre
		return
	fi

	snap s4.before
	dir=$(make_mdt_dir_strict "$DIRECT_MDT_IDX" s4-persist) || {
		ASSERT_FAILED=1
		step_result 4pre
		return
	}

	audit_file="$LOGDIR/s4.audit.live.$DIRECT_HOST"
	audit_pid=$(start_direct_audit_watch "$DIRECT_HOST" "$audit_file")

	while [ "$total_created" -lt "$DIRECT_PROBE_MAX_FILES" ]; do
		batch=$DIRECT_PROBE_BATCH
		if [ $((total_created + batch)) -gt "$DIRECT_PROBE_MAX_FILES" ]; then
			batch=$((DIRECT_PROBE_MAX_FILES - total_created))
		fi

		start_idx=$total_created
		create_files "$dir" "$batch" "$start_idx"
		total_created=$((total_created + batch))
		sync

		snap s4.probe
		d_alloc=$(delta s4.before s4.probe "$DIRECT_HOST" direct_alloc_total)
		if [ "${d_alloc:-0}" -gt 0 ]; then
			note "CXL_DIRECT fired after $total_created creates"
			break
		fi
		note "CXL_DIRECT not observed yet after $total_created creates; continuing"
	done

	stop_direct_audit_watch "$audit_pid"
	snap s4.after

	d_alloc=$(delta s4.before s4.after "$DIRECT_HOST" direct_alloc_total)
	d_ins=$(delta s4.before s4.after "$DIRECT_HOST" direct_fld_insert_ok)
	assert_gt "$DIRECT_HOST direct_alloc_total" "$d_alloc" 0
	assert_eq "$DIRECT_HOST fld self-registrations == allocations" "$d_ins" "$d_alloc"
	assert_eq "$DIRECT_HOST direct_fld_insert_fail" \
		"$(delta s4.before s4.after "$DIRECT_HOST" direct_fld_insert_fail)" 0
	assert_safety_counters s4.before s4.after

	note "captured CXL_DIRECT audit lines on $DIRECT_HOST:"
	cat "$audit_file" 2>/dev/null > "$LOGDIR/s4.audit.$DIRECT_HOST" || true
	if ! grep -q "path=CXL_DIRECT" "$LOGDIR/s4.audit.$DIRECT_HOST" 2>/dev/null; then
		audit_lines_since s4.before "$DIRECT_HOST" \
			| grep -E 'path=CXL_DIRECT|seq_client_alloc_super path=CXL_DIRECT rc=0' \
			>> "$LOGDIR/s4.audit.$DIRECT_HOST" || true
	fi
	if [ -s "$LOGDIR/s4.audit.$DIRECT_HOST" ]; then
		sed 's/^/    /' "$LOGDIR/s4.audit.$DIRECT_HOST"
	else
		echo "  WARN no path=CXL_DIRECT audit line captured; counters are the primary proof"
	fi

	# If CXL_DIRECT never fired, these markers are not valid persistence markers.
	if [ "${d_alloc:-0}" -le 0 ]; then
		rm -f "$LOGDIR/s4.dir" "$LOGDIR/s4.fids"
		step_result 4pre
		return
	fi

	last_idx=$((total_created - 1))
	marker_mid=$((total_created / 2))
	stat "$dir"/f0 "$dir"/f"$marker_mid" "$dir"/f"$last_idx" >/dev/null 2>&1 \
		|| { echo "  FAIL stat of Step 4 marker files before remount"; ASSERT_FAILED=1; }
	if ! lfs path2fid "$dir"/f0 "$dir"/f"$marker_mid" "$dir"/f"$last_idx" \
		> "$LOGDIR/s4.fids" 2>"$LOGDIR/s4.path2fid.err"; then
		echo "  FAIL path2fid for Step 4 marker files"
		sed 's/^/    /' "$LOGDIR/s4.path2fid.err"
		ASSERT_FAILED=1
	fi
	marker_count=$(grep -o '\[[^]]*\]' "$LOGDIR/s4.fids" 2>/dev/null | wc -l)
	assert_gt "Step 4 marker FID count" "$marker_count" 2

	echo "$dir" > "$LOGDIR/s4.dir"
	echo "$total_created" > "$LOGDIR/s4.created_count"
	note "markers recorded in $LOGDIR/s4.fids + $LOGDIR/s4.dir"
	step_result 4pre
	[[ "${FAIL_LIST[*]}" != *4pre* ]] || return
	cat <<-EOF

	NOW (manually, as operator):
	  1. on $DIRECT_HOST: unmount and remount the MDT1 target
	     (or reboot $DIRECT_HOST entirely for the stronger test);
	  2. wait until C3 sees MDT0, MDT1, and the OST in: lfs df -h $LUSTRE
	  3. re-run this script with RUN_CASES=4post LOGDIR=$LOGDIR
	EOF
}

step4_post()
{
	note "STEP 4post: verify marker files and FID reverse lookup after remount"
	local dir line fid ok_count=0 fail_count=0
	[ -s "$LOGDIR/s4.fids" ] && [ -s "$LOGDIR/s4.dir" ] \
		|| die "no s4 markers — run RUN_CASES=4pre first and re-use its LOGDIR"
	dir=$(cat "$LOGDIR/s4.dir")

	if ! wait_for_marker_files "$dir"; then
		echo "  FAIL pre-restart marker files did not become stat-able within ${FS_READY_TIMEOUT}s"
		ASSERT_FAILED=1
		step_result 4
		return
	fi
	echo "  OK   pre-restart marker files stat after remount"

	while IFS= read -r line; do
		fid=$(printf '%s\n' "$line" | grep -o '\[[^]]*\]' | tail -1)
		[ -n "$fid" ] || continue
		if fid2path_retry "$fid"; then
			ok_count=$((ok_count + 1))
		else
			echo "  FAIL fid2path $fid"
			fail_count=$((fail_count + 1))
			ASSERT_FAILED=1
		fi
	done < "$LOGDIR/s4.fids"
	assert_gt "Step 4 fid2path successes" "$ok_count" 0
	assert_eq "Step 4 fid2path failures" "$fail_count" 0
	[ "$ASSERT_FAILED" -eq 0 ] && echo "  OK   pre-restart FIDs resolve after remount"
	step_result 4
}

# ---------------------------------------------------------------------------
# Step 5 — manual instructions only
# ---------------------------------------------------------------------------
step5_instructions()
{
	cat <<-EOF

	STEP 5 (MANUAL) — controller-down availability demo
	---------------------------------------------------
	Goal: show MDT1 keeps allocating sequences (and serving creates)
	with the sequence controller (MDT0 on ${MDS_HOSTS%% *}) DOWN.

	  1. Run step 2 first so widths are shrunk and CXL_DIRECT is
	     enabled on $DIRECT_HOST (this script leaves them restored on
	     exit — re-apply: RUN_CASES=2, then do the steps below before
	     it exits, or set the knobs by hand).
	  2. On ${MDS_HOSTS%% *}: stop the MDT0 target (umount) — NOT the MGS
	     if it is colocated and you want the client to stay mounted.
	  3. On C3: create files in an MDT1 directory until well past one
	     super-sequence boundary (> 2*CLIENT_WIDTH files):
	         lfs mkdir -i $DIRECT_MDT_IDX $LUSTRE/avail-demo
	         for i in \$(seq 1 1000); do touch $LUSTRE/avail-demo/f\$i; done
	  4. EXPECTED on this branch: creates keep succeeding;
	     $DIRECT_HOST dmesg shows new 'path=CXL_DIRECT' audit lines.
	     EXPECTED on baseline: creates hang once the current range is
	     exhausted (SEQ_ALLOC RPC has no controller to reach).
	  5. Restart MDT0, verify the fs heals, record both timelines.
	EOF
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
preflight
note "cases: $RUN_CASES"

for c in $RUN_CASES; do
	case "$c" in
	1)       step1_noregress ;;
	2)       step2_split_instructions ;;
	2rpc)    step2_rpc ;;
	2direct) step2_direct_only ;;
	3)       step3_storm ;;
	4pre)    step4_pre ;;
	4post)   step4_post ;;
	5)       step5_instructions ;;
	*)       warn "unknown case '$c' (valid: 1 2 2rpc 2direct 3 4pre 4post 5)" ;;
	esac
done

echo
note "SUMMARY: PASS=[${PASS_LIST[*]:-none}] FAIL=[${FAIL_LIST[*]:-none}]  logs: $LOGDIR"
[ ${#FAIL_LIST[@]} -eq 0 ]
