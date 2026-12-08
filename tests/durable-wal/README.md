# durable-wal test harness

Microbenchmark + procedure for the CXL durable write-ahead log in osd-zfs
(`osd_cxl_wal.c`, design in `docs/cxl-redesign/11-durable-wal.md`).

The WAL replaces the `txg_wait_synced` blocking wait in `osd_object_sync()`
(the fsync / `MDS_SYNC` path) with a CXL append + flush. **Phase 0 is a
perf-only probe: it measures the append cost and is NOT crash-safe (no
recovery). Do not treat Phase 0 numbers as a durability result.**

```
cxl_durable_bench.c   create+sync metadata microbench (client side)
Makefile              builds cxl_durable_bench
run_distdir.sh        16-way distributed-dir runner (per-rank dirs across MDTs)
```

The same bench produced the durability-ceiling numbers (knob A/B); those
runbooks live in `~/filesys/cxl-durable-bench/` (`ceiling-test.md`,
`dist-dir-test.md`).

---

## What is under test (kernel side)

On both MDS, the `osd_zfs` module exposes (after building this branch):

| param | r/w | meaning |
|---|---|---|
| `osd_object_sync_wal_enable` | rw | 1 = append fsync to CXL WAL instead of `txg_wait_synced` (default 0) |
| `osd_object_sync_delay_us` | rw | the ceiling knob: <0 real wait, 0 = skip the wait (cheat) |
| `osd_wal_status` | ro | `ready / nslots / cursor / appends / fallback / avg_append_ns / wrapped` |
| `osd_wal_appends` | ro | records appended |
| `osd_wal_fallback_full` | ro | times the WAL was enabled but the op still took the real wait |
| `osd_wal_append_ns_total` | ro | summed append time; ÷ appends = per-append cost |

All under `/sys/module/osd_zfs/parameters/`.

---

## Step 0 — build the bench (client) and the module (both MDS)

Client (where you run the workload):
```bash
cd lustre-local/tests/durable-wal
make            # -> ./cxl_durable_bench
```

Both MDS (S6, S7), in the lustre-local checkout:
```bash
touch lustre/osd-zfs/osd_object.c lustre/osd-zfs/osd_cxl_wal.c
make -j$(nproc) && sudo make install && sudo depmod -a
sudo MDSCOUNT=2 OSTCOUNT=1 FSTYPE=zfs /usr/lib64/lustre/tests/llmount.sh
ls /sys/module/osd_zfs/parameters/osd_object_sync_wal_enable   # must exist
```

---

## Step 1 — no-regression gate (WAL off). Must pass before any number.

With the default (`osd_object_sync_wal_enable=0`) the change must be inert:
```bash
./lustre/tests/auster -v sanity --only 1     # must match the baseline result
```
If this regresses, stop — the hook is not inert; do not trust perf numbers.

---

## Step 2 — smoke: does the WAL path actually fire?

```bash
# on EACH MDS:
sudo sh -c 'echo 1 > /sys/module/osd_zfs/parameters/osd_object_sync_wal_enable'
# client:
./cxl_durable_bench --create --sync --path /mnt/lustre/dur --threads 1 --iters 10000
# read on an MDS:
cat /sys/module/osd_zfs/parameters/osd_wal_status
```
Want: `ready=1 ... appends≈10000 fallback=0 ... wrapped=0`.
- `ready=0` → the CXL pool isn't up on that MDS (every op falls back); fix that
  before continuing.
- `wrapped=1` → the ring overwrote records (region too small for this run);
  harmless for the perf number, but note it.

---

## Step 3 — the Phase-0 result: 3 arms

Same bench, same workload; only MDS knobs change. Set the knobs on **both** MDS.

| arm | `osd_object_sync_delay_us` | `osd_object_sync_wal_enable` | what it is |
|---|:---:|:---:|---|
| **A baseline** | -1 | 0 | real `txg_wait_synced` (~32 ms @1 thread) |
| **B ceiling** | 0 | 0 | cheat: skip the wait (~8.5 ms @1 thread) |
| **C WAL** | -1 | 1 | real CXL append, no wait |

Run each arm at 1, 8, and 16 threads. Single-dir form:
```bash
./cxl_durable_bench --create --sync --path /mnt/lustre/dur --threads 1  --iters 10000
./cxl_durable_bench --create --sync --path /mnt/lustre/dur --threads 8  --iters 80000
./cxl_durable_bench --create --sync --path /mnt/lustre/dur --threads 16 --iters 80000
```
For the realistic 16-way (per-rank dirs spread across both MDTs), use the
runner once per arm instead of the `--threads 16` line:
```bash
sudo ./run_distdir.sh C-wal          # label is free-form; see the script
```

**Reset after (the WAL is not crash-safe):** on both MDS set
`osd_object_sync_wal_enable=0` and `osd_object_sync_delay_us=-1`.

---

## What results to collect

Per arm × thread-count, record from the **client**:
- **p50 latency** and **throughput (ops/s)** the bench prints.

Per arm, record from an **MDS** (`osd_wal_status` after the run):
- `appends`, `fallback`, `wrapped`, and **`avg_append_ns`** (= the real
  per-append cost).

The two comparisons that decide whether Phase 1 is worth building:

1. **C vs B** — does the real append **eat the win**? If C ≈ B, the ~50 µs
   append is negligible against the removed wait → mechanism validated. If C is
   well above B, the append cost is the problem (learned cheaply, before any
   recovery work).
2. **`avg_append_ns`** — is the kernel-path CXL append ≈ 50 µs (as the probe
   predicted) or surprisingly slow?

Suggested table to fill in:

| threads | A p50 | B p50 | C p50 | A tput | B tput | C tput | avg_append_ns | C≈B? |
|---|---|---|---|---|---|---|---|---|
| 1 |  |  |  |  |  |  |  |  |
| 8 |  |  |  |  |  |  |  |  |
| 16 (distrib) |  |  |  |  |  |  |  |  |

---

## Scope / caveats

- **Phase 0 only.** No recovery, no crash safety. The honest claim from this
  test is "the CXL append replaces the wait at cost X," not "durable."
- **No crash test here** — that is Phase 1 (see `docs/cxl-redesign/11-durable-wal.md`).
- Use the **same `cxl_durable_bench` binary** across all arms so C is directly
  comparable to A/B.
- Metadata create path only; a checkpoint dominated by OST data fsync sees only
  the metadata fraction of any win.
