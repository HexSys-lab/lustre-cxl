#!/bin/bash
#
# cxl-cross-mdt-scout.sh
#
# Client-driven scout for cross-MDT CXL xattr activity.
#
# Intended execution model for the S6/S7/C3 testbed:
#
#   C3        runs the workload against the Lustre client mount ($LUSTRE)
#   S6 / S7   provide CXL xattr counters and OSP stats via SSH
#
# This is different from the original "run on an MDS node" model.  That
# original model fails when launched from C3 because /sys/module/obdclass/*
# and dmesg are then read from the client, not from the MDT servers.
#
# Default hosts:
#   s6 = MGS + MDT0
#   s7 = MDT1
#
# Usage from C3:
#
#   env \
#     LUSTRE=/mnt/lustre \
#     N=4000 \
#     NP=48 \
#     MDS_HOSTS="s6 s7" \
#     SSH_USER=user \
#     REMOTE_SUDO_PASSWORD=user \
#     LOCAL_SUDO_PASSWORD=user \
#     MPIRUN=/usr/bin/mpirun \
#     MDTEST=/home/user/ior/src/mdtest \
#     MPI_HOSTFILE=$HOME/hfile \
#     ./cxl-cross-mdt-scout.sh
#
# Do NOT run the whole script with local sudo unless root@C3 has SSH access to
# S6/S7.  The workload should run as the normal client user; only the remote
# counter commands use sudo on the MDS nodes.
#
# If your MPI hostfile accidentally includes server-only nodes, override it
# with a C3-only hostfile for client-only testing:
#
#   MPI_HOSTFILE=$HOME/hfile-c3-only
#
# Requirements:
#   - Passwordless SSH from C3 to S6/S7 as user, or an equivalent SSH setup.
#   - sudo permissions on S6/S7 for:
#       /sys/module/obdclass/parameters/cxl_xattr_perf_debug
#       /sys/module/obdclass/parameters/cxl_xattr_perf_dump
#       dmesg
#       lctl get_param
#

LUSTRE=${LUSTRE:-/mnt/lustre}
N=${N:-4000}
NP=${NP:-48}

# MDS nodes that own the relevant CXL xattr counters and OSP stats.
MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}

# mdtest/MPI defaults for this testbed.
MPIRUN=${MPIRUN:-mpirun}
MDTEST=${MDTEST:-/home/user/ior/src/mdtest}
MPI_HOSTFILE=${MPI_HOSTFILE:-$HOME/hfile}

# Optional extra mdtest args. Example:
#   MDTEST_EXTRA="-F -w 1024"
MDTEST_EXTRA=${MDTEST_EXTRA:-}

# Keep this script as a scout, not a multi-hour benchmark.
#   RUN_MDTEST=0       => skip mdtest entirely and run only A-D.
#   RUN_MDTEST=1       => run mdtest rows.
#   MDTEST_N=10        => override per-rank mdtest -n. If unset, uses N / NP.
#   MDTEST_TIMEOUT=300 => kill each mdtest row after 300 seconds. 0 disables.
RUN_MDTEST=${RUN_MDTEST:-1}
MDTEST_N=${MDTEST_N:-}
MDTEST_TIMEOUT=${MDTEST_TIMEOUT:-0}

# Optional case selector.  Empty means run the normal full sequence.
# Examples:
#   RUN_CASES="A B C D"
#   RUN_CASES="M2 M3"
RUN_CASES=${RUN_CASES:-}

# Some local mdtest builds prompt for:
#   Test number
#   Setup number
#   Trial number
# when stdout is redirected to the log.  Feed defaults so mdtest cannot block
# waiting for hidden interactive input.
MDTEST_TEST_NUM=${MDTEST_TEST_NUM:-1}
MDTEST_SETUP_NUM=${MDTEST_SETUP_NUM:-1}
MDTEST_TRIAL_NUM=${MDTEST_TRIAL_NUM:-1}

PARAM=/sys/module/obdclass/parameters
WORK=$LUSTRE/cxl_scout.$$
LOGDIR=${LOGDIR:-/tmp/cxl_scout.$$}

# SSH options. BatchMode makes missing SSH setup fail quickly instead of hanging.
SSH_OPTS=${SSH_OPTS:-"-o BatchMode=yes -o ConnectTimeout=8"}

# SSH user for remote MDS counter collection.  This avoids the common problem
# where running this script with local sudo makes SSH try root@s6.
SSH_USER=${SSH_USER:-user}

# Remote sudo password.  This testbed currently uses password "user".
# WARNING: this is convenient for lab testing, but it means the password is
# stored in this script / shell environment.  Remove it or override it when no
# longer needed.
REMOTE_SUDO_PASSWORD=${REMOTE_SUDO_PASSWORD:-user}

# Local sudo password on C3.  Used only to create/chown the top-level WORK
# directory under /mnt/lustre when the Lustre mount root is not writable by
# user.  Actual workloads still run as the normal user after WORK is chowned.
LOCAL_SUDO_PASSWORD=${LOCAL_SUDO_PASSWORD:-$REMOTE_SUDO_PASSWORD}

# ---------------------------------------------------------------------------
# Utility helpers
# ---------------------------------------------------------------------------

die()
{
	echo "ERROR: $*" >&2
	exit 1
}

warn()
{
	echo "WARNING: $*" >&2
}

local_sudo_cmd()
{
	local cmd="$*"

	printf '%s\n' "$LOCAL_SUDO_PASSWORD" | sudo -S -p '' bash -lc "$cmd"
}

prepare_workdir()
{
	local user group

	user=${SUDO_USER:-$(id -un)}
	group=$(id -gn "$user" 2>/dev/null || id -gn)

	if mkdir -p "$WORK" 2>/dev/null; then
		return 0
	fi

	warn "Cannot create WORK=$WORK as $(id -un); trying local sudo and chown to $user:$group"

	local_sudo_cmd "mkdir -p '$WORK' && chown '$user:$group' '$WORK'" || return 1

	# Verify the non-root user can now write under WORK.
	touch "$WORK/.write_test.$$" 2>/dev/null && rm -f "$WORK/.write_test.$$"
}

is_int()
{
	[[ "${1:-}" =~ ^[0-9]+$ ]]
}

ssh_target()
{
	local host="$1"

	# Allow either MDS_HOSTS="s6 s7" plus SSH_USER=user,
	# or MDS_HOSTS="user@s6 user@s7".
	if [[ "$host" == *@* ]]; then
		printf '%s' "$host"
	else
		printf '%s@%s' "$SSH_USER" "$host"
	fi
}

host_key()
{
	# Safe suffix for dynamically named shell variables.
	printf '%s' "$1" | sed 's/[^A-Za-z0-9_]/_/g'
}

remote_bash()
{
	local host="$1"
	shift
	local cmd="$*"
	local target

	target=$(ssh_target "$host")

	# shellcheck disable=SC2086
	ssh $SSH_OPTS "$target" "bash -lc $(printf '%q' "$cmd")"
}

remote_sudo_cmd()
{
	local host="$1"
	shift
	local cmd="$*"

	# Feed password to sudo -S.  Keep -p '' to avoid prompt text in output.
	remote_bash "$host" "printf '%s\n' '$REMOTE_SUDO_PASSWORD' | sudo -S -p '' $cmd"
}

remote_sudo_tee_value()
{
	local host="$1"
	local value="$2"
	local path="$3"

	# sudo consumes the first line as password; tee consumes the second line
	# as the value to write.
	remote_bash "$host" "printf '%s\n%s\n' '$REMOTE_SUDO_PASSWORD' '$value' | sudo -S -p '' tee '$path' >/dev/null"
}

remote_check()
{
	local host="$1"

	remote_bash "$host" "hostname >/dev/null" >/dev/null 2>&1 || {
		warn "Cannot SSH to $host. Check SSH keys / hostnames."
		return 1
	}

	remote_sudo_cmd "$host" "test -e $PARAM/cxl_xattr_perf_debug && test -e $PARAM/cxl_xattr_perf_dump" >/dev/null 2>&1 || {
		warn "$host does not expose expected CXL xattr perf parameters under $PARAM, or sudo password failed."
		return 1
	}

	return 0
}

require_local_tools()
{
	command -v lfs >/dev/null || die "lfs not found; run from a Lustre client node with Lustre tools installed."
	[ -d "$LUSTRE" ] || die "$LUSTRE does not exist."
	mount | grep -q " $LUSTRE " || warn "$LUSTRE does not appear in mount output. Make sure this is the Lustre client mount."

	mkdir -p "$LOGDIR" || die "cannot create LOGDIR=$LOGDIR"
	prepare_workdir || die "cannot create/chown WORK=$WORK"

	command -v "$MPIRUN" >/dev/null 2>&1 || [ -x "$MPIRUN" ] || warn "MPIRUN=$MPIRUN not found/executable; mdtest section may be skipped."
	[ -x "$MDTEST" ] || command -v "$MDTEST" >/dev/null 2>&1 || warn "MDTEST=$MDTEST not found/executable; mdtest section may be skipped."

	if [ -n "$MPI_HOSTFILE" ] && [ ! -f "$MPI_HOSTFILE" ]; then
		warn "MPI_HOSTFILE=$MPI_HOSTFILE not found. mpirun will run without --hostfile."
	fi
}

require_remote_hosts()
{
	local host
	local ok=0

	for host in $MDS_HOSTS; do
		if remote_check "$host"; then
			ok=$((ok + 1))
		fi
	done

	[ "$ok" -gt 0 ] || die "No usable MDS host found in MDS_HOSTS='$MDS_HOSTS'."
}

# ---------------------------------------------------------------------------
# Remote CXL xattr counter helpers
# ---------------------------------------------------------------------------

perf_on_all()
{
	local host
	for host in $MDS_HOSTS; do
		remote_sudo_tee_value "$host" "1" "$PARAM/cxl_xattr_perf_debug" >/dev/null 2>&1 \
			|| warn "failed to enable cxl_xattr_perf_debug on $host"
	done
}

perf_reset_all()
{
	local host
	for host in $MDS_HOSTS; do
		remote_sudo_tee_value "$host" "2" "$PARAM/cxl_xattr_perf_dump" >/dev/null 2>&1 \
			|| warn "failed to reset cxl_xattr_perf_dump on $host"
		sleep 0.3
	done
}

perf_dump_all()
{
	local host
	for host in $MDS_HOSTS; do
		remote_sudo_tee_value "$host" "1" "$PARAM/cxl_xattr_perf_dump" >/dev/null 2>&1 \
			|| warn "failed to dump cxl_xattr_perf_dump on $host"
		sleep 0.3
	done
}

remote_last_calls()
{
	local host="$1"

	# Support both counter formats:
	#   old OSP-hook format:      remote_get_calls=<N>
	#   current array perf format: [CXL_XATTR_ARRAY_PERF] get_calls=<N> ...
	#
	# Parse get_calls only as a standalone field so remote_get_calls=...
	# cannot be confused with the local/direct CXL get_calls=... counter.
	remote_sudo_cmd "$host" "dmesg" 2>/dev/null | awk '
		/\[CXL_XATTR_ARRAY_PERF\]/ && /(^|[[:space:]])get_calls=/ {
			if (match($0, /(^|[[:space:]])get_calls=[0-9]+/)) {
				array_v = substr($0, RSTART, RLENGTH)
				sub(/^.*get_calls=/, "", array_v)
			}
		}
		/remote_get_calls=/ {
			if (match($0, /(^|[[:space:]])remote_get_calls=[0-9]+/)) {
				remote_v = substr($0, RSTART, RLENGTH)
				sub(/^.*remote_get_calls=/, "", remote_v)
			}
		}
		END {
			if (array_v != "")
				print array_v
			else if (remote_v != "")
				print remote_v
		}
	' || true
}

remote_last_hits()
{
	local host="$1"

	# Support both counter formats:
	#   old OSP-hook format:      remote_get_hit=<N>
	#   current array perf format: [CXL_XATTR_ARRAY_PERF] get_hit=<N> ...
	#
	# IMPORTANT:
	# The CXL_ARRAY line also prints:
	#   remote_get_calls=0 remote_get_hit=0
	# A loose /get_hit=/ regex incorrectly matches the "get_hit=0" suffix
	# inside "remote_get_hit=0" and overwrites the real get_hit=<N> value.
	# Therefore, parse get_hit only as a standalone whitespace-delimited field.
	remote_sudo_cmd "$host" "dmesg" 2>/dev/null | awk '
		/\[CXL_XATTR_ARRAY_PERF\]/ && /(^|[[:space:]])get_hit=/ {
			if (match($0, /(^|[[:space:]])get_hit=[0-9]+/)) {
				array_v = substr($0, RSTART, RLENGTH)
				sub(/^.*get_hit=/, "", array_v)
			}
		}
		/remote_get_hit=/ {
			if (match($0, /(^|[[:space:]])remote_get_hit=[0-9]+/)) {
				remote_v = substr($0, RSTART, RLENGTH)
				sub(/^.*remote_get_hit=/, "", remote_v)
			}
		}
		END {
			if (array_v != "")
				print array_v
			else if (remote_v != "")
				print remote_v
		}
	' || true
}

collect_remote_metric()
{
	# $1 = calls|hits
	local which="$1"
	local host val
	local total=0
	local found=0
	local details=""

	for host in $MDS_HOSTS; do
		if [ "$which" = "calls" ]; then
			val=$(remote_last_calls "$host" | tr -dc '0-9\n' | tail -1)
		else
			val=$(remote_last_hits "$host" | tr -dc '0-9\n' | tail -1)
		fi

		if is_int "$val"; then
			total=$((total + val))
			found=$((found + 1))
			details="${details}${host}=${val} "
		else
			details="${details}${host}=? "
		fi
	done

	if [ "$found" -gt 0 ]; then
		printf '%s|%s' "$total" "$details"
	else
		printf '?|%s' "$details"
	fi
}

# ---------------------------------------------------------------------------
# Remote OSP stats helpers
# ---------------------------------------------------------------------------

remote_osp_rpcs()
{
	local host="$1"

	# Original script used req_waittime as a rough OSP RPC-count proxy.
	# Keep the same proxy, but read it from the MDS nodes instead of C3.
	remote_sudo_cmd "$host" "lctl get_param -n 'osp.*.stats'" 2>/dev/null | awk '/^req_waittime/{s+=$2} END{print s+0}'
}

osp_rpcs_all()
{
	local host val
	local total=0

	for host in $MDS_HOSTS; do
		val=$(remote_osp_rpcs "$host" | tr -dc '0-9\n' | tail -1)
		if is_int "$val"; then
			total=$((total + val))
		fi
	done

	printf '%s' "$total"
}

collect_osp_delta_details()
{
	local before_var="$1"
	local after_var="$2"
	local host b a delta
	local details=""

	for host in $MDS_HOSTS; do
		# The caller stores variables named osp_before_<host_sanitized>
		# and osp_after_<host_sanitized>.
		local key
		key=$(host_key "$host")
		eval "b=\${${before_var}_${key}:-0}"
		eval "a=\${${after_var}_${key}:-0}"
		if is_int "$b" && is_int "$a"; then
			delta=$((a - b))
			details="${details}${host}=${delta} "
		else
			details="${details}${host}=? "
		fi
	done

	printf '%s' "$details"
}

snapshot_osp_stats()
{
	# $1 = prefix variable name: e.g., osp_before or osp_after
	local prefix="$1"
	local host key val

	for host in $MDS_HOSTS; do
		key=$(host_key "$host")
		val=$(remote_osp_rpcs "$host" | tr -dc '0-9\n' | tail -1)
		is_int "$val" || val=0
		eval "${prefix}_${key}=${val}"
	done
}

sum_osp_snapshot_delta()
{
	local before_prefix="$1"
	local after_prefix="$2"
	local host key b a
	local total=0

	for host in $MDS_HOSTS; do
		key=$(host_key "$host")
		eval "b=\${${before_prefix}_${key}:-0}"
		eval "a=\${${after_prefix}_${key}:-0}"
		if is_int "$b" && is_int "$a"; then
			total=$((total + a - b))
		fi
	done

	printf '%s' "$total"
}

# ---------------------------------------------------------------------------
# Workload runner
# ---------------------------------------------------------------------------

safe_name()
{
	printf '%s' "$1" | tr ' /()' '____' | tr -cd 'A-Za-z0-9_.-'
}

should_run_case()
{
	local wanted="$1"

	[ -z "$RUN_CASES" ] && return 0

	case " $RUN_CASES " in
		*" $wanted "*) return 0 ;;
		*) return 1 ;;
	esac
}

run_case()
{
	local case_id="$1"
	local label="$2"
	local fn="$3"

	if should_run_case "$case_id"; then
		scout "$label" "$fn"
	else
		echo "# skipping: $case_id $label"
	fi
}

scout()
{
	local name="$1"
	local fn="$2"
	local sname log calls_data hits_data calls_total hits_total calls_detail hits_detail
	local t0 t1 rc elapsed osp_delta osp_detail

	echo "# starting: $name" >&2
	sname=$(safe_name "$name")
	log="$LOGDIR/${sname}.log"

	perf_reset_all
	snapshot_osp_stats osp_before

	t0=$(date +%s.%N)
	"$fn" >"$log" 2>&1
	rc=$?
	t1=$(date +%s.%N)

	snapshot_osp_stats osp_after
	osp_delta=$(sum_osp_snapshot_delta osp_before osp_after)
	osp_detail=$(collect_osp_delta_details osp_before osp_after)

	perf_dump_all

	calls_data=$(collect_remote_metric calls)
	hits_data=$(collect_remote_metric hits)
	calls_total=${calls_data%%|*}
	calls_detail=${calls_data#*|}
	hits_total=${hits_data%%|*}
	hits_detail=${hits_data#*|}

	{
		echo "parsed after perf dump:"
		echo "  calls_total=$calls_total calls_detail=$calls_detail"
		echo "  hits_total=$hits_total hits_detail=$hits_detail"
	} >>"$log"

	elapsed=$(awk "BEGIN{printf \"%.2f\", $t1 - $t0}")

	printf '%-24s  rc=%-3s xattr_calls=%-8s hit=%-8s osp_rpc_d=%-8s time=%ss log=%s\n' \
		"$name" "$rc" "${calls_total:-?}" "${hits_total:-?}" "${osp_delta:-0}" "$elapsed" "$log"
	printf '  %-22s calls[%s] hit[%s] osp_delta[%s]\n' "per-MDS" "$calls_detail" "$hits_detail" "$osp_detail"

	if [ "$rc" -ne 0 ]; then
		warn "workload '$name' failed with rc=$rc. See $log"
	fi
}

# ---------------------------------------------------------------------------
# Candidate workloads
# ---------------------------------------------------------------------------

make_striped_or_plain_dir()
{
	local d="$1"
	local user group
	local parent

	user=${SUDO_USER:-$(id -un)}
	group=$(id -gn "$user" 2>/dev/null || id -gn)
	parent=$(dirname "$d")

	# On this testbed, creating directories/layouts under /mnt/lustre may
	# require sudo. Use sudo directly for DNE/striped directory creation to
	# avoid a noisy expected "Operation not permitted" failure in the logs.
	local_sudo_cmd "mkdir -p '$parent'"

	if [ -d "$d" ]; then
		local_sudo_cmd "chown '$user:$group' '$d'"
		return 0
	fi

	if local_sudo_cmd "lfs setdirstripe -c 2 '$d' && chown '$user:$group' '$d'"; then
		return 0
	fi

	warn "sudo lfs setdirstripe failed for $d; falling back to plain mkdir -p $d"
	local_sudo_cmd "mkdir -p '$d' && chown '$user:$group' '$d'"
}

# A: striped (DNE2) directory — populate, then stat/readdir storm.
wl_striped_stat()
{
	local d=$WORK/A

	make_striped_or_plain_dir "$d"
	createmany -o "$d/f" "$N" 2>/dev/null || seq 1 "$N" | xargs -P8 -I{} touch "$d/f{}"
	ls -lR "$d"
	stat "$d"/f* 2>/dev/null
}

# B: remote directories on alternating MDTs — traverse the tree.
wl_remote_tree()
{
	local d=$WORK/B
	local i per_dir

	mkdir -p "$d"
	per_dir=$((N / 20))
	[ "$per_dir" -gt 0 ] || per_dir=1

	for i in $(seq 0 19); do
		lfs mkdir -i $((i % 2)) "$d/d$i" 2>/dev/null || mkdir -p "$d/d$i"
		createmany -o "$d/d$i/f" "$per_dir" 2>/dev/null || seq 1 "$per_dir" | xargs -P4 -I{} touch "$d/d$i/f{}"
	done

	find "$d" -type f -exec stat {} +
}

# C: cross-MDT rename — files born on MDT0, renamed into an MDT1 dir.
wl_cross_rename()
{
	local s=$WORK/C_src
	local t=$WORK/C_dst
	local f

	lfs mkdir -i 0 "$s" 2>/dev/null || mkdir -p "$s"
	lfs mkdir -i 1 "$t" 2>/dev/null || mkdir -p "$t"
	createmany -o "$s/f" "$N" 2>/dev/null || seq 1 "$N" | xargs -P8 -I{} touch "$s/f{}"

	for f in "$s"/f*; do
		[ -e "$f" ] || continue
		mv "$f" "$t/$(basename "$f")"
	done
}

# D: layout-read storm across MDTs — lfs getstripe over the remote tree.
wl_getstripe()
{
	lfs getstripe -R "$WORK/B" 2>/dev/null
}

# Per-rank item count keeps total work roughly N regardless of NP.
mdt_n()
{
	local each

	if [ -n "$MDTEST_N" ]; then
		echo "$MDTEST_N"
		return 0
	fi

	each=$((N / NP))
	[ "$each" -gt 0 ] || each=1
	echo "$each"
}

warn_if_hostfile_not_client_only()
{
	local bad

	[ -n "$MPI_HOSTFILE" ] && [ -f "$MPI_HOSTFILE" ] || return 0

	bad=$(grep -E 's6|s7|c5' "$MPI_HOSTFILE" 2>/dev/null || true)
	if [ -n "$bad" ]; then
		warn "MPI_HOSTFILE=$MPI_HOSTFILE contains server nodes:"
		printf '%s\n' "$bad" >&2
		warn "For this C3-driven scout, mdtest ranks should normally run only on C3."
		warn "Use a C3-only hostfile, e.g.: echo 'c3 slots=96' > \$HOME/hfile-c3-only"
	fi
}

have_mdtest_stack()
{
	(command -v "$MPIRUN" >/dev/null 2>&1 || [ -x "$MPIRUN" ]) || return 1
	(command -v "$MDTEST" >/dev/null 2>&1 || [ -x "$MDTEST" ]) || return 1
	return 0
}

run_mdtest()
{
	local args=()
	local cmd=()

	if [ -n "$MPI_HOSTFILE" ] && [ -f "$MPI_HOSTFILE" ]; then
		args+=(--hostfile "$MPI_HOSTFILE")
	fi

	# shellcheck disable=SC2206
	cmd=("$MPIRUN" "${args[@]}" -np "$NP" "$MDTEST" "$@" $MDTEST_EXTRA)

	echo "mdtest stdin defaults: test=$MDTEST_TEST_NUM setup=$MDTEST_SETUP_NUM trial=$MDTEST_TRIAL_NUM"
	echo "mdtest command: ${cmd[*]}"

	if [ "$MDTEST_TIMEOUT" -gt 0 ] 2>/dev/null && command -v timeout >/dev/null 2>&1; then
		printf '%s\n%s\n%s\n' "$MDTEST_TEST_NUM" "$MDTEST_SETUP_NUM" "$MDTEST_TRIAL_NUM" | timeout "$MDTEST_TIMEOUT" "${cmd[@]}"
	else
		printf '%s\n%s\n%s\n' "$MDTEST_TEST_NUM" "$MDTEST_SETUP_NUM" "$MDTEST_TRIAL_NUM" | "${cmd[@]}"
	fi
}

# M1: local / partitioned control — unique dir per rank, mostly local ops.
wl_mdtest_local()
{
	local d=$WORK/M_local

	mkdir -p "$d"
	run_mdtest -n "$(mdt_n)" -i 1 -u -d "$d"
}

# M2: striped shared directory (DNE2) — one dir striped across 2 MDTs.
wl_mdtest_striped()
{
	local d=$WORK/M_striped

	make_striped_or_plain_dir "$d"
	lfs getdirstripe "$d" || true
	run_mdtest -n "$(mdt_n)" -i 1 -d "$d"
}

# M3: distributed tree traversal — striped parent so hierarchy spreads across MDTs.
wl_mdtest_tree()
{
	local d=$WORK/M_tree

	make_striped_or_plain_dir "$d"
	lfs getdirstripe "$d" || true
	run_mdtest -b 4 -z 3 -n "$(mdt_n)" -i 1 -d "$d"
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

require_local_tools
require_remote_hosts
perf_on_all

echo "scout: LUSTRE=$LUSTRE N=$N NP=$NP host=$(hostname) MDS_HOSTS=[$MDS_HOSTS] SSH_USER=$SSH_USER remote_sudo=password local_sudo=password"
echo "logs:  LOGDIR=$LOGDIR"
echo "hint:  in another terminal, use this exact path; LOGDIR is not exported automatically"
echo "work:  WORK=$WORK"
echo "mdtest: MDTEST=$MDTEST MPIRUN=$MPIRUN MPI_HOSTFILE=${MPI_HOSTFILE:-<none>} RUN_MDTEST=$RUN_MDTEST RUN_CASES='${RUN_CASES:-all}' MDTEST_N=${MDTEST_N:-auto} MDTEST_TIMEOUT=$MDTEST_TIMEOUT MDTEST_EXTRA='${MDTEST_EXTRA}'"
echo "mdtest stdin: test=$MDTEST_TEST_NUM setup=$MDTEST_SETUP_NUM trial=$MDTEST_TRIAL_NUM"
echo "--------------------------------------------------------------------"
echo "# micro-benchmarks (mechanism probes)"

run_case "A" "A striped-dir stat"   wl_striped_stat
run_case "B" "B remote-tree find"   wl_remote_tree
run_case "C" "C cross-MDT rename"   wl_cross_rename
run_case "D" "D getstripe -R"       wl_getstripe

echo "# mdtest (recognized benchmark)"
if [ "$RUN_MDTEST" = "0" ]; then
	echo "  (skipped: RUN_MDTEST=0)"
else
	warn_if_hostfile_not_client_only
	if have_mdtest_stack; then
		echo "  mdtest effective per-rank -n=$(mdt_n), NP=$NP, timeout=${MDTEST_TIMEOUT}s, extra='${MDTEST_EXTRA}'"
		run_case "M1" "M1 mdtest local(ctrl)" wl_mdtest_local
		run_case "M2" "M2 mdtest striped"     wl_mdtest_striped
		run_case "M3" "M3 mdtest tree"        wl_mdtest_tree
	else
		echo "  (skipped: MDTEST or MPIRUN not found/executable)"
		echo "   MDTEST=$MDTEST"
		echo "   MPIRUN=$MPIRUN"
		echo "   Set, for example:"
		echo "   MDTEST=/home/user/ior/src/mdtest MPIRUN=/usr/bin/mpirun"
	fi
fi

echo "--------------------------------------------------------------------"
echo "Read the columns:"
echo "  rc           = workload return code. Non-zero means inspect the log file."
echo "  xattr_calls  = sum of remote_get_calls, or current CXL_XATTR_ARRAY_PERF get_calls, from MDS_HOSTS."
echo "  hit          = sum of remote_get_hit, or current CXL_XATTR_ARRAY_PERF get_hit, from MDS_HOSTS."
echo "  parsed values are also appended to each workload log after perf_dump."
echo "  osp_rpc_d    = sum of OSP RPC-stat deltas from MDS_HOSTS."
echo "  per-MDS line = individual S6/S7 values, useful to see which MDT is active."
echo ""
echo "Interpretation:"
echo "  -> xattr_calls ~ 0 but osp_rpc_d large  => traffic is likely attr_get or another OSP path not caught by the xattr hook."
echo "  -> xattr_calls large                    => this workload exercises the CXL xattr cross-MDT read path."
echo ""
echo "Cleanup:"
echo "  rm -rf $WORK"
echo "  rm -rf $LOGDIR"