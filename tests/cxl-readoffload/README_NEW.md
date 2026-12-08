# CXL read-offload — saturation sweep (how to show a throughput win)

This is the follow-up to the first test round, which showed **flat throughput**
for two reasons we found in the data:

1. **A routing bug** (`lmv_cxl_route_tgt` was biased to MDT0 instead of
   round-robin) — now **fixed**.
2. **The owner MDT was never saturated** — with one client at 16 threads, the
   *client* is the bottleneck, so spreading load across MDTs can't help.

The read-offload only raises throughput once the **owner MDT is saturated**.
`hotfile_saturate.sh` ramps concurrency until that happens, then measures the
route=0 vs route=1 throughput at the saturation point — that ratio is the win
(the single-inode case DNE striping structurally cannot fix).

## 1. Recompile Lustre (client only)

The routing fix is in **`lmv`**, a **client** module. Nothing on the MDS changed,
so only the client (C3) is rebuilt + reloaded — **S6/S7 are untouched.**

**Step 1 — build (in the lustre source tree on the client).** The tree is
already `configure`d from before, so an incremental build is enough; force the
changed file to recompile:
```bash
cd ~/filesys/lustre-local           # the source tree (already configured)
touch lustre/lmv/lmv_obd.c
make -j$(nproc)
sudo make install
sudo depmod -a
```

**Step 2 — reload the new module on the client.** A running `.ko` can't be
swapped in place, so unmount, drop the Lustre modules, and remount (which loads
the freshly-installed ones):
```bash
sudo umount /mnt/lustre
sudo lustre_rmmod                    # unload all Lustre modules
sudo mount -t lustre \
  HOST_IP@tcp,HOST_IP@tcp:/direct3 /mnt/lustre   # remount = loads new lmv
```
Confirm the new module is loaded (the routing fix is in it):
```bash
modinfo lmv | grep -E 'filename|srcversion'   # should point at the rebuilt /lib/modules path
```

(If you also touched MDS-side files — `obdclass/cxl_xattr.c`, `mdd/mdd_object.c`,
`mdt/mdt_handler.c`, `llite/file.c` — repeat build+install on **both MDS** and
reload them too; for this routing-only fix that is **not** needed.)

**Step 3 — build the load generator** (in this test dir):
```bash
cd ~/filesys/lustre-local/tests/cxl-readoffload
make                                 # builds ./statload
```

## 2. Run the saturation sweep

```bash
export MDS_HOSTS="s6 s7" SSH_USER=user REMOTE_SUDO_PASSWORD=user
export LUSTRE=/mnt/lustre
sudo -v                              # cache client sudo

PARS="64 128 256 512 1024" SECS=20 ./hotfile_saturate.sh | tee sweep.log
```

It pins ONE hot inode to MDT0, raises `mdc.*.max_rpcs_in_flight` to 256, enables
lockless stat, and for each `PAR` runs **route=0** then **route=1** on that inode.

Multi-node (the reliable way to saturate — strongly recommended):
```bash
PARS="64 128 256" MPIRUN="mpirun -np 8 --hostfile ~/clients-all" ./hotfile_saturate.sh
```
(`statload` must be at the same path on each client node; one statload per rank,
rates are summed.)

## 3. Read the result

Output is a table + `results-sat-*/sweep.tsv`:

```
PAR    | route=0 (owner only)   | route=1 (CXL spread)               | speedup
       | rate       ownerOps    | rate      ownerOps  idleOps        |
-------+------------------------+------------------------------------+--------
64     | r=...      s6=...      | r=...     s6=...    s7=...          | ...x  (hits=...)
128    | ...
```

- **Find the plateau:** as `PAR` rises, `route=0 ownerOps` (s6) climbs, then
  **stops rising** — that's the single-MDT **saturation** point.
- **At/above the plateau:** `route=1` should show **s6 ≈ s7** and **rate ≈ 2× of
  route=0**. That ratio is the throughput win.
- **`hits` ≈ `idleOps`** confirms the idle MDT really served from CXL (1 inode
  fits, so hits should be high; low hits = a different problem).

## 4. If you can't see a win

- **route=0 rate/ownerOps keep climbing to the largest `PAR` (never flat):** this
  client can't saturate the MDS. **Add client nodes** (`MPIRUN` across a
  hostfile) and rerun. There is no way around needing the owner MDT to be the
  bottleneck — without that, spreading does nothing.
- **route=1 not ~50/50 (s6 >> s7):** the routing fix isn't in the running module
  — confirm you rebuilt+reinstalled `lmv` and **remounted** the client.

## Honest scope

This sweep targets the **single hot inode** — the *only* case the read-offload
**beats** DNE striping (striping can't split one inode). The multi-file mdtest
(`run_readoffload_mdtest.sh`) **ties** striping no matter how hard you saturate,
because both cap at N× the single-MDT rate. So this is the test to run if the
goal is a throughput *win*; the mdtest ablation is the "match without migration"
story. See `docs/cxl-redesign/19` and `20` for the full framing.
