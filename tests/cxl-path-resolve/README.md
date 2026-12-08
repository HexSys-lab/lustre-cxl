# cxl-path-resolve — cross-MDT path resolution

Measures the **cross-MDT path-resolution benefit only**. A deep `a/b/c/file`
path whose levels sit on alternating MDTs normally costs **N serial lookup RPCs**
(~5 ms/hop, cold). With shared CXL, the MDS resolves the whole path from memory:
**1 RPC + N µs-scale reads**. The win grows with depth (≈ N/2…N×).

The durable-WAL feature is a *separate* experiment (folder `cxl-wal/`,
`cxl-wal-resolve/`). **This test disables it** so the numbers are pure cross-MDT
resolution — see setup below.

Run from a **Lustre client**; the feature is MDS-side, no client rebuild.

---

## 0. Build (on each MDS: S6 and S7)

```bash
cd ~/filesys/lustre-local
git checkout cxl-meta-readoffload-debug-2   # the branch carrying this work
# obdclass (cxl_xattr.c) + mdt (mdt_handler.c) both change; the cxl_xattr.h
# edit pulls both, so rebuild and reload both modules.
touch lustre/obdclass/cxl_xattr.c lustre/mdt/mdt_handler.c
make -j$(nproc) && sudo make install && sudo depmod -a
# reload modules, then confirm ALL the knobs this test needs exist:
ls /sys/module/obdclass/parameters/cxl_dir_publish \
   /sys/module/obdclass/parameters/cxl_xattr_cache_enable \
   /sys/module/obdclass/parameters/cxl_xattr_array_reset \
   /sys/module/mdt/parameters/cxl_resolve_enable
```

`cxl_xattr_array_reset` is the per-run array wipe: the CXL array persists across
reloads and is direct-mapped (a hash collision *evicts* the older entry), so
entries from prior runs accumulate and can evict the entries the current run
publishes. Each script wipes the array at setup and **confirms** the wipe took
via a generation counter (read-back, not dmesg), aborting if it didn't — so a
stale array can never silently corrupt a measurement. (Scripts no-op the wipe
gracefully on an older MDS that lacks the knob, with a warning.)

On the **client**, force a rebuild of the resolve tool whenever its source
changed (the phase-2 script only rebuilds it if the binary is missing):
```bash
cd ~/filesys/lustre-local/tests/cxl-path-resolve   # or wherever you run from
rm -f cxl_resolve_tool
```

All scripts read the cluster details from env vars (defaults shown):
```bash
MDS_HOSTS="s6 s7"  SSH_USER=user  REMOTE_SUDO_PASSWORD=user  LUSTRE=/mnt/lustre
```

## 1. Disable the durable WAL (isolate the cross-MDT benefit)

```bash
for h in s6 s7; do
  ssh user@$h "sudo sh -c '
    echo 0  > /sys/module/osd_zfs/parameters/osd_object_sync_wal_enable
    echo 0  > /sys/module/osd_zfs/parameters/osd_object_sync_delay_us'"
done
```
(The WAL is on the *create/durability* path and does not affect lookup latency,
but we turn it off so nothing else is in play.)

---

## 2. What each phase evaluates

| script | layout | what we EVALUATE | what we MEASURE | PASS when |
|---|---|---|---|---|
| `resolve_phase0.sh` | **placed** (DNE1) | does CXL resolve a placed cross-MDT path *correctly + cheaply*? | cold `stat` (N serial RPCs, ms) **vs** MDS walk (N CXL reads, µs) | walk prints `resolved N component(s)`, **no `MISS`** |
| `resolve_phase1.sh` | **striped** (DNE2/LMV) | does the walk route through a striped dir's **LMV** to the right stripe? | same, with `lfs setdirstripe -c 2` per level | striped path resolves, **no `MISS`** |
| `resolve_phase2.sh` | placed | the **real end-to-end**: ONE client→MDS RPC vs N serial lookups | cold `stat` **vs** `cxl_resolve_tool` (1 RPC), across a **depth sweep** | resolve latency ~flat while baseline grows → **speedup rises with depth** |

**The headline is phase2's depth sweep** — the slope (flat resolve vs the linear
~5 ms/hop baseline) is the result, not one ratio.

> **End-to-end eval path = Phase 0 → Phase 2 → sweep**, all on **placed** dirs
> (Section 3). **Phase 1 (striped) is a separate, in-progress track** — it
> currently `MISS`es and is *not* required for the end-to-end numbers.

### Knobs (the scripts set these automatically)

| phase | knobs enabled |
|---|---|
| phase0 | `cxl_xattr_cache_enable`, `cxl_dir_publish` |
| phase1 | + `cxl_xattr_publish_enable` (puts the striped LMV in CXL) |
| phase2 | + `cxl_resolve_enable` (MDS resolves a whole multi-component path in one RPC) |

> **Note (phase2 path encoding):** a `getattr`-by-name cannot carry `/`
> (`lu_name_is_valid` rejects it), so `cxl_resolve_tool` encodes the path with
> SOH (`0x01`) between components; the MDS hook and `cxl_resolve_path` split on
> it. This is internal — you still pass a normal `a/b/file` to the tool, and it
> prints the human-readable path. Each script also **verifies its knobs read
> back `1` on every MDS** at setup and aborts if any didn't take, so a dropped
> knob can never masquerade as a "no difference" result.

> For the **cleanest ≈N×** in phase2, also enable the read-offload serve so the
> *final* getattr comes from CXL (else it adds one RPC → ≈N/2): on each MDS,
> set `cxl_meta_serve_enable=1` and `cxl_meta_publish_enable=1`
> (`ls /sys/module/*/parameters | grep cxl_meta` for exact names).

---

## 3. Run — step by step

Each script is self-contained: it enables its knobs, **verifies they read back `1`
on every MDS**, **wipes the CXL array and confirms the wipe took** (generation
read-back), then builds the path and measures — aborting with an `ERROR:` line if
any check fails. Run from a **Lustre client**, one step at a time, in this order.

> The scripts print a `MISS`/`FAILED` line on a bad resolve but still exit 0 — so
> read the result lines, don't rely on the exit code alone.

```bash
cd ~/filesys/lustre-local/tests/cxl-path-resolve   # or your copy of this dir
```

### Pre-check — confirm the array allocated (no test, just dmesg)
On **each MDS** after the build/reload, make sure the 8 GiB array came up:
```bash
sudo dmesg | grep -iE 'CXL_XATTR_ARRAY.*(created|allocation failed)'
```
Expect `created … total_mb≈8211` and **no** `allocation failed`. If it failed, the
array didn't fit the pool — stop and resize before measuring (a test run would
just measure a disabled cache).

### Step 1 — Phase 0 (placed): the foundational sanity
Validates the dirent path, the per-run reset, and the bigger array together.
```bash
DEPTH=4 ./resolve_phase0.sh
```
**PASS** = `reset gen N -> N+1` on each MDS, and `resolved 5 component(s)` with
**no `MISS`**. Get this green first — it isolates the dirent + array machinery
from striping and the end-to-end RPC.

### Step 2 — Phase 2 (end-to-end): the real one-RPC resolve
The actual client→MDS number, and where the SOH-encoding fix is exercised.
```bash
rm -f cxl_resolve_tool          # IMPORTANT: force-rebuild the SOH-encoding tool
DEPTH=4 ./resolve_phase2.sh
```
**PASS** = `RESOLVE best … ms` (not `FAILED … rc=-22`). One depth proves it works.
> Skipping the `rm -f` re-runs a stale tool (old raw-`/` build) and you'll get
> `-EINVAL` again — always force the rebuild after a tool source change.

### Step 3 — Full evaluation: the Phase 2 depth sweep
The headline end-to-end result — resolve latency **vs path depth** (the signature
figure). Run it once Steps 1–2 are green; it reuses the same **placed** cross-MDT
path as Step 2, just swept over depths:
```bash
make cxl_resolve_tool
for d in 2 3 4 5; do DEPTH=$d ./resolve_phase2.sh; done
```
Each depth is one data point: the baseline rises ~linearly (~5 ms/hop) while the
CXL resolve stays ~flat, so the speedup grows with depth. Repeat the sweep a few
times if you want tighter numbers.

That's the complete end-to-end evaluation: **Phase 0 → Phase 2 → sweep**, all on
placed cross-MDT dirs.

---

### Phase 1 (striped/LMV) — separate track, NOT on the eval path
The end-to-end eval (Steps 1–3) uses **placed** cross-MDT dirs and does **not**
need striped support, so Phase 1 is **off the critical path**. It exercises the
striped (DNE2/LMV) routing, which is **still in progress** — it currently `MISS`es;
we have the `[CXL_LMV_VALIDATE]` diagnostic but not the fix. Run it **only** when
working on striped support (it captures the rejection reasons for debugging); it
does **not** gate the performance numbers.
```bash
DEPTH=4 STRIPES=2 ./resolve_phase1.sh
```

## 4. How to read it

**Setup lines (every phase):** you should see the per-MDS knob read-backs and a
reset confirmation before any measurement, e.g.
```
[setup] verify cxl_xattr_cache_enable=1 on every MDS ...
  s6 cxl_xattr_cache_enable=1
[setup] reset CXL array on the MDS (clean slate for this run) ...
  s6 reset gen 3 -> 4
```
A `reset gen N -> N` (no increment) or any `ERROR:` means the wipe/knob didn't
take on that node — the script aborts; fix it and re-run rather than trusting
the number.

- **phase0/1** print `BASELINE cold stat … ms` and `CXL WALK resolved N
  component(s) in NNN ns`. A `MISS at component K` means a record needed at level
  K wasn't readable from CXL — confirm `cxl_dir_publish=1` (and, for striped,
  `cxl_xattr_publish_enable=1`) was set **before** the path was created (the
  scripts do) and re-run.
- **phase1 also prints an `LMV validation rejections` section** at the end: if a
  striped level missed, the `[CXL_LMV_VALIDATE] reject (<reason>) magic=… …`
  lines say *why* the dir's LMV couldn't be read (wrong magic / truncated /
  zero stripe FID). Empty here on a clean pass.
- **phase2** prints, per depth, `BASELINE cold stat … ms` vs `RESOLVE best … ms`.
  Tabulate `speedup = baseline / resolve` against depth; it should **climb**
  (≈ 2–4× at depth 2, ≈ 4–7× at depth 5). A tool `FAILED … rc=-22` means the
  encoded path was rejected before the MDS hook — see the phase-2 encoding note
  above.
- On the MDS, confirm records are landing: `populate_by_kind[DIRENT]` rising,
  `populate_bad_payload_by_kind[DIRENT] == 0` (dump via
  `echo 1 > /sys/module/obdclass/parameters/cxl_xattr_perf_dump`, read `dmesg`).

## 5. Caveats (read before quoting numbers)

- Measures **latency** of **cold, first-access** deep cross-MDT paths. Warm
  (cached) paths see no win.
- **Throughput** is not measured here (`mdtest` can't drive the opt-in resolve —
  the VFS owns the per-component walk); that needs a separate multi-rank bench.
- Measurement-grade (knob off by default): does **not** enforce per-directory
  traversal permissions, fall back to the backend on a CXL miss, or guarantee
  freshness under concurrent rename. Not a production result.

## Reset

```bash
for h in s6 s7; do
  ssh user@$h "sudo sh -c '
    echo 0 > /sys/module/obdclass/parameters/cxl_dir_publish
    echo 0 > /sys/module/obdclass/parameters/cxl_xattr_publish_enable
    echo 0 > /sys/module/mdt/parameters/cxl_resolve_enable
    echo 1 > /sys/module/obdclass/parameters/cxl_xattr_array_reset'"   # empty the array
done
sudo rm -rf /mnt/lustre/cxl-pr /mnt/lustre/cxl-pr1 /mnt/lustre/cxl-pr2
```

The CXL array **persists across module reloads** (it lives in CXL, not DRAM), so
turning the knobs off does not clear it — write `1` to `cxl_xattr_array_reset` to
empty it. The scripts already do this per run, so a manual wipe is only needed if
you stop mid-test or want a clean slate before something else.
