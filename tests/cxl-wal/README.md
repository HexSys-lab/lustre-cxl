# cxl-wal — durable WAL test

Tests the **durable WAL**: replace the synchronous disk-commit wait (`txg_wait`)
on the metadata create path with a CXL log append. Goal: **create throughput**.

**Result so far: 3.73× aggregate throughput, ~80% lower median p50, ring
invariants PASS** (disjoint regions, head==appends, bounded, trim firing,
replay_pending=0).

> The cross-MDT path-resolution test moved to `../cxl-path-resolve/`.

Run from a **Lustre client** against the two MDS hosts (S6, S7). MDS-side feature;
no client rebuild.

---

## 0. Build (on each MDS: S6 and S7)

```bash
cd ~/filesys/lustre-local
git checkout cxl-meta-readoffload
touch lustre/osd-zfs/osd_cxl_wal.c lustre/osd-zfs/osd_object.c lustre/osd-zfs/osd_lproc.c
make -j$(nproc) && sudo make install && sudo depmod -a
# reload modules, then confirm the WAL knob exists:
ls /sys/module/osd_zfs/parameters/osd_object_sync_wal_enable
```

Cluster details come from env vars (defaults shown):
```bash
MDS_HOSTS="s6 s7"  SSH_USER=user  REMOTE_SUDO_PASSWORD=user
```

---

## 1. The test (throughput + ring invariants)

**Evaluate:** does a CXL log append beat the disk `txg_wait` on the synchronous
create path? **Measure:** aggregate create ops/s, and the WAL ring invariants.

The win is **WAL vs the real disk wait**, so `osd_object_sync_delay_us` must be
**-1 on both arms** (else the baseline silently skips the wait and the comparison
is meaningless):

| arm | `osd_object_sync_delay_us` | `osd_object_sync_wal_enable` |
|---|---|---|
| **A — stock** (disk `txg_wait`) | -1 | 0 |
| **C — WAL** (CXL append) | -1 | 1 |

```bash
make cxl_durable_bench

# Arm A: set knobs on EACH MDS, then run one quick arm (ITERS=1000 = 16k ops):
ITERS=1000 sudo ./run_distdir.sh A-stock
# Arm C: flip osd_object_sync_wal_enable to 1 on EACH MDS, then:
ITERS=1000 sudo ./run_distdir.sh C-wal

# validate the ring AFTER a WAL arm:
MDS_HOSTS="s6 s7" SSH_USER=user ./check_status.sh
```

**Collect (only this):**
- the two `AGGREGATE throughput = … ops/s` lines (A vs C → the win),
- `check_status.sh → RESULT: PASS`.

`ITERS=1000` keeps each arm to seconds; bump to 5000 only if a number looks noisy.

---

## 2. Reset (do NOT leave the WAL on — it is not crash-safe)

```bash
for h in s6 s7; do
  ssh user@$h "sudo sh -c '
    echo 0  > /sys/module/osd_zfs/parameters/osd_object_sync_wal_enable
    echo -1 > /sys/module/osd_zfs/parameters/osd_object_sync_delay_us'"
done
```
