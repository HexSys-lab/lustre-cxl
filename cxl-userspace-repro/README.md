# cxl-userspace-repro

Userspace TSAN models of the Lustre-CXL shared-memory protocols.
No kernel, no CXL hardware needed.

## fld_two_writer_model (F4, branch `cxl-direct-multiwriter`)

Models the FLD two-writer protocol from
`docs/cxl-redesign/08-write-coordination-target.md`: the seq_ctrl_root
cursor advance, the shared FLD offset-linked chain insert + range-merge
fixup, the gate → grant → TAS writer stack (TraCT §4.2), and the
seqcount reader protocol (§4.3). Two "node" writer threads + lock-free
readers.

```
make            # builds with -fsanitize=thread
make check      # runs both modes
./fld_two_writer_model --fixed 20000    # post-fix (F1+F3) shape
./fld_two_writer_model --buggy 20000    # pre-fix shape
```

Expected results (first validated 2026-06-05; re-run locally — results
are timing-dependent for `--buggy`):

| Mode | TSAN | Invariants |
|------|------|-----------|
| `--fixed` | clean | all OK |
| `--buggy` | data race in `cursor_advance` (the modeled non-atomic cross-host CAS, kernel fix **F1**) — reliable | overlapping reservations (duplicate-FID class) and/or chain out of order (stale-prev splice, the Apr-23 LASSERT-panic class, kernel fix **F3**) — **probabilistic**: a single run may trip only one class; re-run if neither appears |

**What the model proves — and what it cannot.** It validates the
*interleaving correctness of the protocol shape* (lock ordering, the
single-hold insert+fixup atomicity, the seqcount bracket).  It does
**not** validate: (a) flush/invalidate completeness — the model's C11
atomics provide happens-before that non-coherent CXL hardware does NOT;
a kernel mutation missing its `flush_region_and_sfence` would still
pass here; (b) the kernel's rwlock↔gate two-lock nesting (the model has
no rwlock layer); (c) the fixup's in-place payload-rewrite case
(`fce_data_atomic_update`) — the model's fixup only does merge +
duplicate-delete.  Cluster testing on S6/S7 remains the authority for
those.

If you change the kernel-side locking (`fld_cache.c` insert path,
`fid_handler.c`/`fid_request.c` cursor advance), update this model to
match and re-run BOTH modes before spending a cluster test cycle.

Iterations are capped at 2^20 per node (static reservation-log/pool
bounds; the entry pool is a bump allocator with no reuse, modeling the
kernel's Patch-7F quarantine).

## Prebuilt binaries

`fld_repro_{buggy,fixed}`, `xattr_repro_{buggy,fixed}` are earlier
prebuilt reproducers (sources not retained in-tree); see
`docs/cxl-redesign/01-tsan-failing.txt` / `02-tsan-passing.txt` for
their canonical output.
