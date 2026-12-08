# CXL metadata read-offload tests (branch `cxl-meta-readoffload`)

These validate the shared-CXL **read-offload**: under a metadata-read (`stat`)
hotspot pinned to one MDT, an idle MDS serves the hot MDS's getattrs out of
shared CXL, raising aggregate throughput **without migrating/striping the data**.

See `docs/cxl-redesign/19-readoffload-dev-plan.md` for the design and the full
param/counter inventory.

```
run_readoffload_mdtest.sh   PERF: mdtest stat-phase ablation (baseline vs hotoffload)
hotfile_beat.sh             BEAT: single hot inode -- CXL strictly beats striping
verify_correctness.sh       CORRECTNESS: a served stat == the owner's stat
statload.c + Makefile       single-/few-inode stat load generator (built by hotfile_beat.sh)
```

### Match vs beat (read this first)

DNE striping (a "balanced" dir) is the **ceiling** for a *uniform, stripeable*
hotspot -- we do not beat it there; we **match** it without migrating existing
data (`run_readoffload_mdtest.sh`, the `balanced` run is the target). The case
where CXL strictly **beats** striping is a **single hot inode**: striping
distributes by name hash and cannot split one inode across MDTs, so a single hot
file is pinned to one MDT no matter what -- only request routing spreads it
(`hotfile_beat.sh`).

## What the feature needs (set by the scripts; here for reference)

| side | param | module | role |
|---|---|---|---|
| MDS | `cxl_meta_publish` | obdclass | owner publishes the getattr record on write |
| MDS | `cxl_meta_serve` | obdclass | non-owner serves a foreign getattr from CXL |
| client | `cxl_meta_route` (+ `cxl_meta_route_pct`) | lmv | round-robin getattr to a non-owner |
| client | `cxl_meta_lockless_stat` | lustre | stat refreshes via lockless getattr-by-FID |

All default **0** = stock Lustre. The durable-WAL feature
(`osd_object_sync_wal_enable`, osd_zfs) is independent — toggle it separately for
the durable-vs-shared ablation.

## Build

Standard build (`./configure` + `make -j`). The only
non-obvious part: the feature changes `lustre/include/cxl_xattr.h`, which several
modules include, so if an incremental `make` does not pick everything up, force
the changed sources to recompile:

```bash
touch lustre/obdclass/cxl_xattr.c lustre/mdd/mdd_object.c \
      lustre/mdt/mdt_handler.c lustre/lmv/lmv_obd.c lustre/llite/file.c
make -j$(nproc) && sudo make install && sudo depmod -a
```
Then remount on **both MDS and the client** so the new modules load.

## Prerequisites

- Run from a **Lustre client**; the `cxl-meta-readoffload` branch built+installed
  on **both MDS and the client(s)** (see Build above), then remounted.
- **>= 2 MDTs** (`lfs df -m $LUSTRE` shows MDT:0 and MDT:1).
- Passwordless **ssh to both MDS**; the MDS sudo password = `REMOTE_SUDO_PASSWORD`.
  Local `sudo` on the client (run `sudo -v` once, or set `CLIENT_SUDO_PASSWORD`).
- For the perf test: **mdtest** + **mpirun** (the IOR/mdtest package). Set
  `MDTEST=/path/to/mdtest` and `MPIRUN="mpirun -np N -hostfile hosts"` if needed.

```bash
cd lustre/tests/cxl-readoffload      # (in the installed tree, or the source tree)
export MDS_HOSTS="s6 s7" SSH_USER=user REMOTE_SUDO_PASSWORD=user
export LUSTRE=/mnt/lustre
sudo -v                              # cache local sudo on the client
```

## Test 1 -- perf ablation (the headline)

**On the client:**
```bash
NFILES=50000 RANKS=16 ./run_readoffload_mdtest.sh
```
It configures the MDS (publish+serve+counters on), pins a hot dir to MDT0,
mdtest-creates the file set (which publishes the records), then runs the mdtest
**stat phase** under four configs and reports each:

| run | client params | meaning |
|---|---|---|
| `stock` | lockless=0 route=0 | real stat (intent path) -- real-world baseline |
| `offload-off` | lockless=1 route=0 | lockless getattr, all to owner -- the A/B baseline |
| `offload-on` | lockless=1 route=1 | lockless + routed -> **served from CXL** |
| `balanced` | stock stat on a *striped* dir | the "if you could stripe" ceiling |

**Read it:** the headline is mdtest's **File stat ops/s** per run (full logs in
`results-*/mdtest-<run>.txt`). The clean isolated effect is **offload-off vs
offload-on** (same binary, one knob):
- `offload-off`: per-MDS delta heavily on MDT0, MDT1 ~0 (the hotspot).
- `offload-on`: per-MDS delta ~50/50, MDT1 `serve_hits>0`, client `route_stats
  served>0`, **stat rate up** -- recovering toward the `balanced` ceiling on a
  *pinned* dir, no migration.

If MDT0 isn't saturated (few ranks) the per-MDS **split** is still the robust
signal; raise `RANKS` / add client nodes (`MPIRUN`) for a clean ~2x.

## Test 2 -- the BEAT (single hot inode)

**On the client:**
```bash
HOTSET=1 PAR=16 SECS=20 ./hotfile_beat.sh
```
Creates `HOTSET` file(s) in a **striped** dir (so DNE balancing is genuinely
applied), then `stat`s them from `PAR` threads under **route=0** (the best
striping can do) vs **route=1** (CXL), reporting aggregate stat/s + per-MDS split.

**Read it:** for `HOTSET=1` the striped baseline is pinned to **one** MDT
(per-MDS ~100/0) because striping cannot split a single inode; CXL is ~50/50 and
**~2x** the rate -- the case striping structurally cannot fix. Sweep
`HOTSET=1,2,4,8,...` to watch the win shrink as the hash finally balances the set
(the crossover is a clean figure for the paper).

Multi-node (harder saturation -> bigger gap): set `MPIRUN` to launch one
`statload` per rank across client nodes (it sums their rates):
```bash
HOTSET=1 PAR=16 MPIRUN="mpirun -np 4 -hostfile ~/clients" ./hotfile_beat.sh
```
`statload` must be at the same path on every node (shared FS, or copy it).

## Test 3 -- correctness

**On the client:**
```bash
./verify_correctness.sh
```
Stats a pinned **non-empty** file with the offload OFF (reference) then ON 200x,
and **fails** if any served stat disagrees with the owner; also confirms (via
`cxl_meta_route_stats served`) that reads were actually served by a non-owner.
PASS = every served stat matched **and** the serve path ran.

## Configuration (env vars)

| var | default | used by | meaning |
|---|---|---|---|
| `MDS_HOSTS` | `s6 s7` | all | MDS hostnames (ssh) |
| `SSH_USER` | `user` | all | ssh user for the MDS |
| `REMOTE_SUDO_PASSWORD` | `user` | all | MDS sudo password |
| `CLIENT_SUDO_PASSWORD` | =REMOTE | all | client sudo password |
| `LUSTRE` | `/mnt/lustre` | all | the mount point |
| `NFILES` | 50000 | mdtest | files per rank |
| `RANKS` | 16 | mdtest | mpirun ranks |
| `MPIRUN` | `mpirun -np $RANKS` (mdtest) / empty (beat) | mdtest, beat | launcher; set for multi-node |
| `MDTEST` | `mdtest` | mdtest | path to the mdtest binary |
| `ITER` | 1 | mdtest | mdtest iterations |
| `ROUTE_PCT` | 100 | mdtest, beat | % of getattrs routed |
| `HOTSET` | 1 | beat | number of hot inodes (1 = cleanest beat) |
| `PAR` | 16 | beat | stat threads per statload process |
| `SECS` | 20 | beat | load duration |
| `LOOPS` | 200 | correctness | stat iterations |
| `OUT` | `results-*` | all | output directory |

## Data collected (what to report)

| test | headline metric | distribution / mechanism | where |
|---|---|---|---|
| `mdtest` | **File stat ops/s** per run (stock / offload-off / offload-on / balanced) | per-MDS `md_stats` delta; MDS `serve_hits`; client `route_stats` | stdout + `results-*/mdtest-<run>.txt` |
| `beat` | **balanced vs cxl stat/s + speedup** (per `HOTSET`) | per-MDS delta (~100/0 -> ~50/50); `serve_hits` | stdout + `results-beat-*/rates.txt` |
| `correctness` | **PASS/FAIL** | mismatches=0 and served>0 | stdout |

The key results: (1) mdtest `offload-on` vs `offload-off` (the clean A/B) and
`offload-on` vs `balanced` (recovers the ceiling, no migration); (2) beat
`speedup = cxl/balanced` vs `HOTSET` (the crossover curve). **Tee the scripts'
stdout** to capture the per-MDS split + counters alongside the rates:
```bash
NFILES=50000 RANKS=16 ./run_readoffload_mdtest.sh | tee run1.log
HOTSET=1 ./hotfile_beat.sh | tee beat-h1.log
```

## Observability (read any time)

- MDS: `sudo lctl set_param ... cxl_xattr_perf_dump=1` then `dmesg | grep 'META getattr'`
  -> `publish_calls / published / serve_calls / serve_hits`
- client routing: `cat /sys/module/lmv/parameters/cxl_meta_route_stats`
- client lockless: `cat /sys/module/lustre/parameters/cxl_meta_lockless_stats`

## Cleanup
```bash
sudo rm -rf $LUSTRE/cxl-ro-hot $LUSTRE/cxl-ro-bal $LUSTRE/cxl-ro-beat
# reset MDS params (optional): cxl_meta_publish=0 cxl_meta_serve=0
# reset client params (optional): cxl_meta_route=0 cxl_meta_lockless_stat=0
make clean    # remove the statload binary
```

## Caveats
- The lockless stat is **relaxed consistency** (no DLM read lock cached) -- for
  read-mostly hot filesets. Don't use it where strict stat coherence matters.
- Files only; the offload covers regular-file getattr (directories keep the
  intent path).
