#!/bin/bash
#
# check_status.sh -- read osd_wal_status on both MDS and validate the
# 2a (private region) + 2c (bounded ring + trim) invariants automatically.
# Run AFTER a WAL-enabled workload (e.g. run_distdir.sh) from the client.
#
#   env MDS_HOSTS="s6 s7" SSH_USER=user ./check_status.sh
#
# PASS conditions:
#   2a: region_off differs between the two MDS  (regions are disjoint)
#       head == appends on each MDS             (no shared cursor: the 75% fix)
#   2c: ring_full == 0                          (ring never overflowed)
#       used_max < nslots                       (log stayed bounded)
#       trimmed  > 0  (when appends > 0)         (trim is firing)
set -u

MDS_HOSTS=${MDS_HOSTS:-"s6 s7"}
SSH_USER=${SSH_USER:-user}
SSH_OPTS=${SSH_OPTS:-"-o BatchMode=yes -o ConnectTimeout=8"}
PARAM=/sys/module/osd_zfs/parameters/osd_wal_status

# field <line> <key> -> value (key=value tokens)
field() { echo "$1" | tr ' ' '\n' | sed -n "s/^$2=//p" | head -1; }

declare -A OFF
rc=0
i=0
for h in $MDS_HOSTS; do
	line=$(ssh $SSH_OPTS "$SSH_USER@$h" "cat $PARAM" 2>/dev/null | tr -d '\r')
	[ -n "$line" ] || { echo "ERROR: no status from $h"; rc=1; continue; }
	echo "=== $h ==="
	echo "  $line"

	ready=$(field "$line" ready)
	mdt=$(field "$line" mdt)
	off=$(field "$line" region_off)
	nslots=$(field "$line" nslots)
	head=$(field "$line" head)
	usedmax=$(field "$line" used_max)
	trimmed=$(field "$line" trimmed)
	full=$(field "$line" ring_full)
	appends=$(field "$line" appends)

	OFF[$i]="$off"; i=$((i+1))

	# per-node checks
	if [ "$ready" != "1" ]; then
		echo "  [WARN] ready=0 -> WAL not up on this MDS (pool not ready?)"
	fi
	if [ "$head" = "$appends" ]; then
		echo "  [PASS] head==appends ($head)  -> no shared cursor"
	else
		echo "  [FAIL] head=$head != appends=$appends -> shared/duplicated cursor!"
		rc=1
	fi
	if [ "${full:-0}" = "0" ]; then
		echo "  [PASS] ring_full=0           -> ring never overflowed"
	else
		echo "  [FAIL] ring_full=$full        -> ring overflowed, fell back"
		rc=1
	fi
	if [ -n "$usedmax" ] && [ -n "$nslots" ] && [ "$usedmax" -lt "$nslots" ]; then
		pct=$(awk -v u="$usedmax" -v n="$nslots" 'BEGIN{printf "%.1f", 100*u/n}')
		echo "  [PASS] used_max=$usedmax (<nslots=$nslots, ${pct}%) -> log bounded"
	else
		echo "  [FAIL] used_max=$usedmax not < nslots=$nslots -> trim not bounding"
		rc=1
	fi
	if [ "${appends:-0}" -gt 0 ]; then
		if [ "${trimmed:-0}" -gt 0 ]; then
			echo "  [PASS] trimmed=$trimmed (>0)    -> trim is firing"
		else
			echo "  [FAIL] trimmed=0 with appends=$appends -> commit_cb->trim dead"
			rc=1
		fi
	fi
done

echo "=== cross-MDS ==="
if [ "$i" -ge 2 ] && [ -n "${OFF[0]:-}" ] && [ -n "${OFF[1]:-}" ]; then
	if [ "${OFF[0]}" != "${OFF[1]}" ]; then
		echo "  [PASS] region_off ${OFF[0]} != ${OFF[1]} -> private disjoint regions"
	else
		echo "  [FAIL] region_off ${OFF[0]} == ${OFF[1]} -> SAME region (2a broken)"
		rc=1
	fi
else
	echo "  [SKIP] need 2 MDS with region_off to compare"
fi

echo
[ "$rc" = 0 ] && echo "RESULT: PASS (2a+2c invariants hold)" \
              || echo "RESULT: FAIL (see [FAIL] lines above)"
exit $rc
