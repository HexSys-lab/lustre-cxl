# durable-wal redo (2a/2b/2c) verification

Verifies the real durable-write WAL after changes **2a** (private per-MDT
region), **2b** (honest record size), **2c** (bounded ring + trim). Design:
`docs/cxl-redesign/14-redo-log-worklist.md`. This is **perf + correctness of the
mechanism**; it is **not** crash-safe (replay = 2d, deferred to PM hardware).

This folder is self-contained:
```
cxl_durable_bench.c   create+sync metadata microbench (build with make)
Makefile              builds cxl_durable_bench
run_distdir.sh        16-way runner: per-rank dirs across both MDTs
check_status.sh       reads osd_wal_status on both MDS, auto-validates 2a + 2c
README.md             this step-by-step
```

**Where to run each command** — blocks are tagged:
- `# [client]` → run on C3 (where you are).
- `# [each MDS]` → run on **both** S6 and S7 (ssh in, or via `ssh user@<mds>`).

---

## Step 0 — prerequisites

- Run from the **client (C3)**; passwordless SSH + sudo to both MDS.
- Branch `cxl-durable-wal` built on **both MDS** (the build itself is part of the
  test — `BUILD_BUG_ON` checks the record layout at compile).
- Build the bench here once:
  ```bash
  cd ~/filesys/lustre-local/tests/durable-wal-redo
  make                              # -> ./cxl_durable_bench
  ```

## Step 1 — build the module on each MDS (compile = a test)

```bash
# [each MDS] in the lustre-local checkout:
touch lustre/osd-zfs/osd_object.c lustre/osd-zfs/osd_cxl_wal.c
make -j$(nproc) && sudo make install && sudo depmod -a
sudo MDSCOUNT=2 OSTCOUNT=1 FSTYPE=zfs /usr/lib64/lustre/tests/llmount.sh
# new params must exist:
ls /sys/module/osd_zfs/parameters/osd_object_sync_wal_enable \
   /sys/module/osd_zfs/parameters/osd_wal_status \
   /sys/module/osd_zfs/parameters/osd_wal_rec_log_bytes
```
A clean build means the struct layout asserts passed.

## Step 2 — no-regression (WAL off, the default)

```bash
./lustre/tests/auster -v sanity --only 1     # must match the baseline
```
With `osd_object_sync_wal_enable=0` the change is inert; this proves it.

## Step 3 — verify 2a + 2c (the key correctness check)

Enable the WAL, run a distributed workload that hits **both** MDTs, then
auto-validate:
```bash
# [each MDS]
sudo sh -c 'echo 1 > /sys/module/osd_zfs/parameters/osd_object_sync_wal_enable'

# [client] 16-way across both MDTs ("verify" is just an output label)
sudo ./run_distdir.sh verify

# [client] auto-check (same folder). Run AFTER the workload finishes, so the
# last txgs have committed and trim has fired.
env MDS_HOSTS="s6 s7" SSH_USER=user ./check_status.sh
```
**Expect `RESULT: PASS`**, i.e.:
- **2a:** `region_off` **differs** between S6 and S7; `head == appends` on each
  (no shared cursor — the previous 75% lost-cursor corruption is gone).
- **2c:** `ring_full=0`; `used_max < nslots`; `trimmed > 0` (trim firing,
  log bounded).

If it prints `[FAIL] region_off ... == ...` the regions still alias (2a broken);
if `head != appends`, the shared cursor is back; if `trimmed=0`, the
commit_cb→trim path isn't firing.

## Step 4 — the 3 arms (now an honest number)

Each arm = a knob setting on **both MDS** + the same client workload.

| arm | `osd_object_sync_delay_us` | `osd_object_sync_wal_enable` |
|---|---|---|
| A baseline | -1 | 0 |
| B ceiling  |  0 | 0 |
| C WAL      | -1 | 1 |

```bash
# [client] one-time: the single-dir bench needs this path
sudo mkdir -p /mnt/lustre/dur

# --- set the arm. [each MDS], pick one pair: ---
#   Arm A:  delay=-1 wal=0      Arm B:  delay=0 wal=0      Arm C:  delay=-1 wal=1
sudo sh -c 'echo -1 > /sys/module/osd_zfs/parameters/osd_object_sync_delay_us
            echo  1 > /sys/module/osd_zfs/parameters/osd_object_sync_wal_enable'   # (this is Arm C)

# --- [client] run the workload (same for every arm; relabel run_distdir per arm) ---
sudo ./cxl_durable_bench --create --sync --path /mnt/lustre/dur --threads 1 --iters 10000
sudo ./cxl_durable_bench --create --sync --path /mnt/lustre/dur --threads 8 --iters 80000
sudo ./run_distdir.sh C-wal      # 16-way distributed; use A-baseline / B-ceiling for the other arms
```
Repeat the set+run block for A and B (change the two `echo`s and the
`run_distdir.sh` label).

**How to read it (honestly):**
- **C vs A** is the win: durable creates via the CXL WAL vs the disk `txg_wait`.
  Expect C far above A (as before).
- **C vs B** is the honesty check, but don't over-read it: C may sit *slightly
  below* B (the real 512 B record costs a bit more than cheat-mode), **or
  C ≈ B is also fine** — it just means the 512 B append is still negligible
  next to the create. Either is a valid result.
- The real evidence the record is now honest is **`avg_append_ns` in
  `osd_wal_status`** (it should clearly exceed the old ~124 ns), and the Step-5
  sweep — *not* the C-vs-B gap.

## Step 5 — cost-vs-size sweep (2b, the cleanest way to show the record cost)

```bash
for sz in 256 384 512; do
  for h in s6 s7; do
    ssh user@$h "sudo sh -c 'echo $sz > /sys/module/osd_zfs/parameters/osd_wal_rec_log_bytes'"
  done
  sudo ./cxl_durable_bench --create --sync --path /mnt/lustre/dur --threads 1 --iters 10000
  ssh user@s7 'cat /sys/module/osd_zfs/parameters/osd_wal_status'   # avg_append_ns
done
```
Record `avg_append_ns` at each size → the cost-vs-record-size curve.

## Step 6 — reset (NOT crash-safe; do not leave enabled)

```bash
for h in s6 s7; do
  ssh user@$h "sudo sh -c '
    echo 0  > /sys/module/osd_zfs/parameters/osd_object_sync_wal_enable
    echo -1 > /sys/module/osd_zfs/parameters/osd_object_sync_delay_us'"
done
```

---

## What to collect

| from | metric | meaning |
|---|---|---|
| `check_status.sh` | `RESULT: PASS` | 2a+2c correct (disjoint regions, no shared cursor, bounded+trimmed ring) |
| client (Step 4) | A/B/C p50 + tput @ 1/8/16 | C vs A = durable win; C just below B = honest |
| MDS `osd_wal_status` | `avg_append_ns` | the real per-append cost of a 512 B record |
| Step 5 | avg_append_ns vs size | cost-vs-record-size |

## Params reference (`/sys/module/osd_zfs/parameters/`)

| param | r/w | meaning |
|---|---|---|
| `osd_object_sync_wal_enable` | rw | 1 = WAL on (default 0) |
| `osd_object_sync_delay_us` | rw | ceiling knob: -1 real wait, 0 skip |
| `osd_wal_rec_log_bytes` | rw | bytes logged per append (default 512) |
| `osd_wal_status` | ro | `ready mdt region_off nslots head tail used used_max trimmed ring_full appends fallback avg_append_ns` |
| `osd_wal_appends` / `osd_wal_trimmed` / `osd_wal_ring_full` / `osd_wal_trims` | ro | scalar counters |

## Scope

- Perf + correctness of the durable-write **mechanism**. **Not crash-safe**
  (replay deferred). The durability *guarantee* is verified later on PM; this
  measures the mechanism's cost and the ring/region correctness.
