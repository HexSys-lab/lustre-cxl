/* SPDX-License-Identifier: GPL-2.0 */

/*
 * Copyright (c) 2007, 2010, Oracle and/or its affiliates. All rights reserved.
 * Use is subject to license terms.
 *
 * Copyright (c) 2012, 2015, Intel Corporation.
 */

/*
 * This file is part of Lustre, http://www.lustre.org/
 *
 * Subsystem Description:
 * FLD is FID Location Database, which stores where (IE, on which MDT)
 * FIDs are located.
 * The database is basically a record file, each record consists of a FID
 * sequence range, MDT/OST index, and flags. The FLD for the whole FS
 * is only stored on the sequence controller(MDT0) right now, but each target
 * also has its local FLD, which only stores the local sequence.
 *
 * The FLD subsystem usually has two tasks:
 * 1. maintain the database, i.e. when the sequence controller allocates
 * new sequence ranges to some nodes, it will call the FLD API to insert the
 * location information <sequence_range, node_index> in FLDB.
 *
 * 2. Handle requests from other nodes, i.e. if client needs to know where
 * the FID is located, if it can not find the information in the local cache,
 * it will send a FLD lookup RPC to the FLD service, and the FLD service will
 * look up the FLDB entry and return the location information to client.
 *
 * Author: Yury Umanets <umka@clusterfs.com>
 * Author: Tom WangDi <wangdi@clusterfs.com>
 */

#ifndef __FLD_INTERNAL_H
#define __FLD_INTERNAL_H

#include <obd.h>
#include <libcfs/libcfs.h>
#include <lustre_fld.h>

struct fld_stats {
	__u64	fst_count;
	__u64	fst_cache;
};

struct lu_fld_hash {
	const char		*fh_name;
	int			(*fh_hash_func)(struct lu_client_fld *fld,
						__u64 seq);
	struct lu_fld_target *	(*fh_scan_func)(struct lu_client_fld *fld,
						__u64 seq);
};

struct fld_cache_entry {
	/*
	 * CXL-safe doubly linked list (sorted by lsr_start)
	 * Stored as offsets into the CXL region.
	 */
	size_t			fce_next;
	size_t			fce_prev;
	/* LRU list, also stored as offsets */
	size_t			fce_lru_next;
	size_t			fce_lru_prev;
	/* Offset to lu_seq_range stored in CXL */
	size_t			fce_data;
};

void fld_cache_entry_free(struct fld_cache_entry *flde);

struct fld_cache {
	/* Persistent header for CXL-backed cache validation */
	__u64			fci_magic;
	__u32			fci_version;
	/*
	 * Patch 7F — re-purpose of the previously unused fci_pad slot.
	 *
	 * Bit 0 (FLD_CACHE_FLAG_DRAM_PRIVATE): when set, this cache lives
	 * in node-local DRAM (OBD_ALLOC), is not visible to any other node,
	 * and MUST NOT use the CXL shared allocator for entries or for
	 * lu_seq_range payloads.  Used by client-only / OST-only nodes that
	 * either have no real CXL DAX device or that are not participating
	 * in the shared FLD cache (use_global_root == false on a node with
	 * fid_cxl_is_shared_memory() == false).
	 *
	 * The remaining bits are reserved and must be zero on disk-format
	 * compat — no version bump is required: pre-Patch-7F pools wrote
	 * fci_pad = 0, which decodes as "not DRAM_PRIVATE", which preserves
	 * the existing CXL-shared semantics on recovery.
	 */
	__u32			fci_flags;
#define FLD_CACHE_FLAG_DRAM_PRIVATE	0x1U

	/* Offset-based list heads for sorted entries and LRU */
	size_t			fci_entries_head;
	size_t			fci_entries_tail;
	size_t			fci_lru_head;
	size_t			fci_lru_tail;
	/*
	 * Layout-compat slot. This used to be the cache guard rwlock, but a
	 * kernel rwlock_t must NEVER live in CXL shared memory:
	 *   - its bits are not cross-node cache-coherent, so two MDTs on
	 *     different machines cannot use it to serialise access to the
	 *     recovered cache, and
	 *   - rwlock_init() on a recovered cache would clobber lock state
	 *     the creator node may currently be holding.
	 * The real lock is a per-node static rwlock (fld_cxl_cache_lock);
	 * this field is preserved solely to keep struct fld_cache's on-CXL
	 * layout stable for pools created before the fix.  Do NOT access it.
	 */
	rwlock_t		fci_lock_unused_in_cxl;

	/* Cache shrink threshold */
	int			fci_threshold;

	/* Prefered number of cached entries */
	int			fci_cache_size;

	/* Current number of cached entries. Protected by fld_cxl_cache_lock. */
	int			fci_cache_count;

	/* Cache statistics. */
	struct fld_stats	fci_stat;

	/* Cache name used for debug and messages. */
	char			fci_name[LUSTRE_MDT_MAXNAMELEN];
};

/*
 * Patch 7F-A / 7F-B — cache-level DRAM_PRIVATE predicate.
 *
 * Prefer this over the module-global g_fld_dram_private_mode in any code
 * path that has a struct fld_cache *.  The flag is set at fld_cache_init()
 * time on client-only / OST-only nodes without a real shared CXL device
 * (use_global_root == false && !fid_cxl_is_shared_memory()) and also on
 * the Level-3 fallback cache.  When set, the cache:
 *
 *   - is allocated via OBD_ALLOC (node-local kernel DRAM)
 *   - MUST NOT have entries created via fld_cache_entry_create()
 *   - MUST NOT route through fid_cxl_alloc / fid_cxl_free /
 *     fld_entry_pool_alloc / fld_entry_pool_free
 *   - lookups always miss; inserts are skipped (server FLD path remains
 *     authoritative).
 *
 * NOTE: this helper is defined OUTSIDE the struct body — C does not
 * allow function definitions inside a struct member-declaration-list.
 */
static inline bool fld_cache_is_dram_private(const struct fld_cache *cache)
{
	return cache && (cache->fci_flags & FLD_CACHE_FLAG_DRAM_PRIVATE);
}

enum {
	/* Magic/version for persistent CXL cache validation */
	FLD_CACHE_MAGIC          = 0x464c4443414348ULL, /* "FLDCACH" */
	FLD_CACHE_VERSION        = 2,

	/* 4M of FLD cache will not hurt client a lot. */
	FLD_SERVER_CACHE_SIZE      = (4 * 0x100000),

	/* 1M of FLD cache will not hurt client a lot. */
	FLD_CLIENT_CACHE_SIZE      = (1 * 0x100000)
};

enum {
	/* Cache threshold is 10 percent of size. */
	FLD_SERVER_CACHE_THRESHOLD = 10,

	/* Cache threshold is 10 percent of size. */
	FLD_CLIENT_CACHE_THRESHOLD = 10
};

extern struct lu_fld_hash fld_hash[];

/*
 * Per-node DRAM rwlock that guards the FLD cache.  The cache itself lives
 * in CXL shared memory, but the lock MUST NOT — qrwlock/rwlock bits are
 * not cross-node coherent and every node needs its own fresh lock state.
 * Cross-node consistency of cache *contents* is provided elsewhere
 * (cxl_seq_lock / CAS / invalidate+flush around reads and writes).
 */
extern rwlock_t fld_cxl_cache_lock;
static inline rwlock_t *fld_cache_lockptr(struct fld_cache *cache)
{
	(void)cache;
	return &fld_cxl_cache_lock;
}

/*
 * Node-local DRAM gate for the FLD shared-metadata domain.
 *
 * This implements the FIRST TIER of TraCT's lock (Section 4.2):
 * before any local thread is allowed to spin on the shared CXL state
 * (request/grant ownership and the inner cxl_seq_lock TAS byte, both
 * taken via cxl_global_lock()), it must first win this per-node
 * spinlock.  As a result, at most one thread per node ever contends
 * for the cluster-wide CXL coordination layer for FLD cache mutations
 * or lookups.  This bounds the global contender count to N (number of
 * nodes) rather than (threads-per-node * N), which is the antipattern
 * Section 4.2.1 of the paper warns about.
 *
 * Scope: this gate covers ONLY the FLD shared-metadata domain — i.e. the
 * paths in fld_cache.c that wrap their CXL access in
 * cxl_global_lock(header) ... cxl_global_unlock(header).  Other CXL
 * domains (xattr, seq controller) keep their existing locking.
 *
 * Location: DRAM only.  Like fld_cxl_cache_lock above, kernel spinlock
 * bits are not cross-node coherent and must not live in CXL shared memory.
 * Cross-node mutual exclusion is still provided by cxl_global_lock();
 * this gate only narrows local contention into that global lock.
 *
 * Nesting order (must be respected to avoid deadlock):
 *   fld_cxl_cache_lock   (outer, DRAM rwlock)
 *     fld_cxl_global_gate (DRAM spinlock — TraCT tier 1)
 *       fld_grant_acquire (CXL request/grant — TraCT tier 2, Patch 2)
 *         cxl_seq_lock    (innermost CXL TAS — defense-in-depth)
 */
extern spinlock_t fld_cxl_global_gate;

/* ---------------------------------------------------------------------- *
 * TraCT Section 4.2 — Tier-2 request/grant ownership protocol
 * (FLD shared-metadata domain only).
 *
 * The DRAM gate above bounds the *local* contender count to 1.  This
 * second tier replaces the inter-node "everyone CASes the same TAS byte"
 * step with an explicit request/grant handoff:
 *
 *   - Each node has its own request byte on its own cacheline
 *     (fld_grant_request, 64-byte aligned).  A node sets it to 1 before
 *     trying to acquire and clears it after acquiring.
 *
 *   - A single owner field (fgc_owner, on its own cacheline together
 *     with the version + rotation hint) names which node currently
 *     owns the FLD domain, or FLD_GRANT_OWNER_FREE if no one does.
 *
 *   - acquire(): publish my request, then either CAS owner from FREE to
 *     self, or wait until the previous owner directly hands off to me.
 *
 *   - release(): scan request bytes starting at (self+1) mod N.  The
 *     first node observed requesting receives ownership directly (no
 *     intervening CAS storm); if none, owner is set to FREE.  Starting
 *     at self+1 gives a rotating-fairness guarantee: every other
 *     requesting node is served before this node can re-enter.
 *
 * The state lives in CXL shared memory and is bump-allocated on first
 * use; its offset is published once into header->v2_reserved[0] via CAS
 * so that all nodes pick up the same table.  This is intentionally a
 * per-domain table — TraCT's full universal lock manager is not built
 * yet; only the FLD domain is converted in this patch.
 *
 * fld_node_id (module param) names the local node and must be unique
 * per node (operator-set; the kernel cannot infer it).  Range
 * 0..FLD_GRANT_MAX_NODES-1.  Out-of-range values disable the protocol
 * (acquire/release become no-ops); correctness is preserved because the
 * inner cxl_seq_lock is still taken.
 * ---------------------------------------------------------------------- */
#define FLD_GRANT_MAX_NODES   8
#define FLD_GRANT_OWNER_FREE  0xFFu
#define FLD_GRANT_TABLE_MAGIC 0x464C4447524E544CULL /* "FLDGRNTL" */
/*
 * Bound on the spin loop in fld_grant_acquire — defensive only.
 * Hitting this bumps the fld_grant_timeouts counter and proceeds; the
 * inner cxl_seq_lock still provides correctness in that case.
 */
#define FLD_GRANT_SPIN_BOUND  (1U << 22)

/* Per-node request slot, isolated on its own cacheline.            */
struct fld_grant_request {
	__u8	fgr_request;	/* 0 = idle, 1 = wants the grant */
	__u8	fgr_pad[63];
} __aligned(64);

/* Owner / version / hint, isolated on its own cacheline.           */
struct fld_grant_ctrl {
	__u64	fgc_magic;	/* FLD_GRANT_TABLE_MAGIC */
	__u32	fgc_n_nodes;	/* configured FLD_GRANT_MAX_NODES */
	__u32	fgc_owner;	/* current owner (node id) or FLD_GRANT_OWNER_FREE */
	__u64	fgc_version;	/* monotonic — bumped on every grant transfer */
	__u32	fgc_hint;	/* rotating-fairness hint: next-after-last-owner */
	__u32	fgc_pad;
	__u64	fgc_pad2[4];
} __aligned(64);

struct fld_grant_table {
	struct fld_grant_ctrl    fgt_ctrl;
	struct fld_grant_request fgt_req[FLD_GRANT_MAX_NODES];
} __aligned(64);

/* ---------------------------------------------------------------------- *
 * TraCT Section 4.3 — Patch 4: explicit publish ordering + versioning.
 *
 * Cache-line Isolation Layout (CICL):
 *   The single u64 epoch lives on its own 64-byte cacheline together
 *   with its magic; nothing else shares the line so false sharing and
 *   torn cross-cacheline writes are impossible.
 *
 * Flush-and-Publish (FP):
 *   Writers toggle the epoch to ODD before mutation, perform their
 *   data writes + flush_region_and_sfence(), then toggle to EVEN and
 *   flush again.  The "stable / new generation" state is therefore
 *   the LAST persistent write of every writer transaction.
 *
 * Exclusive-Writer (XW):
 *   Single-writer-per-shared-context is already provided by Patches 1
 *   and 2 (DRAM gate + cross-node request/grant ownership).  This
 *   patch only adds the publish-ordering visible to lock-free readers.
 *
 * Reader protocol:
 *   1. Snapshot epoch v1 (after invalidate_region).
 *   2. If v1 is odd, retry / fall back — a writer is mid-mutation.
 *   3. Walk the FLD chain into a thread-local snapshot.
 *   4. Snapshot epoch v2 (after invalidate_region).
 *   5. If v1 == v2 and (v1 & 1) == 0, the snapshot is consistent.
 *   6. Otherwise retry up to FLD_SEQCOUNT_RETRY_MAX, then fall back
 *      to the locked path (which always succeeds — same semantics as
 *      before this patch).
 *
 * The seqcount lives in CXL shared memory and is bootstrapped once per
 * pool lifetime via CAS, just like the grant table.  Its offset is
 * published in header->v2_reserved[1] (grant table uses [0]).  If
 * bootstrap fails or the slot is mis-published, writers and readers
 * skip the protocol — the locked path always provides correctness.
 * ---------------------------------------------------------------------- */
#define FLD_SEQCOUNT_MAGIC      0x464C44455043484CULL /* "FLDEPCHL" */
#define FLD_SEQCOUNT_RETRY_MAX  8U

/*
 * Cacheline-isolated seqcount object (CICL).  The single epoch word
 * lives on its own 64-byte cacheline; nothing else shares it.
 */
struct fld_seqcount {
	__u64	fsc_magic;	/* FLD_SEQCOUNT_MAGIC */
	__u64	fsc_epoch;	/* even = stable, odd = writer in progress */
	__u64	fsc_pad[6];	/* pad to a full 64-byte cacheline */
} __aligned(64);

/*
 * Per-node diagnostic counters for the seqcount reader protocol.
 * Exposed read-only via the fld_seqcount_stats module param.
 */
extern atomic_long_t fld_seqcount_fast_hits;
extern atomic_long_t fld_seqcount_fast_misses;	/* miss with hit-could-have-happened */
extern atomic_long_t fld_seqcount_retries;
extern atomic_long_t fld_seqcount_odd_observed;
extern atomic_long_t fld_seqcount_fallbacks;
extern atomic_long_t fld_seqcount_disabled_calls;

/*
 * Patch 5 — low-noise counters for the local DRAM gate and recovery
 * stale-state path.  Exposed via the read-only `fld_local_lock_stats`
 * module param.  Naming mirrors the TraCT paper's contention metrics.
 *
 *   fld_gate_acquire_total — every successful spin_lock(fld_cxl_global_gate)
 *                            (single-counter sum of fast-path + slow-path).
 *   fld_gate_contended     — every spin_trylock(fld_cxl_global_gate) that
 *                            failed (i.e. another local thread held the
 *                            gate when we tried to enter).  Strictly a
 *                            lower bound on contention (a contender can
 *                            also lose by sleeping inside spin_lock), but
 *                            cheap and lock-free to measure.
 *   fld_recovery_drained   — recovered FLD cache structure failed
 *                            validation and the recovery path fell back
 *                            to allocate_new (bad/stale state rejected).
 */
extern atomic_long_t fld_gate_acquire_total;
extern atomic_long_t fld_gate_contended;
extern atomic_long_t fld_recovery_drained;

/*
 * Patch 7C — defensive bounded traversal of the CXL FLD entry chain in
 * fld_cache_lookup().  These counters are bumped from a single shared
 * helper used by BOTH the seqcount fast path and the locked slow path,
 * so a single increment covers either path.  All increments are
 * lock-free atomic_long_inc on the hot path; no printk is emitted on
 * the hot path (pr_warn_ratelimited is reserved for severe events).
 *
 *   fld_lookup_chain_too_long  — the per-call iteration count exceeded
 *                                max_iters = fci_cache_count*2 + 1024
 *                                (clamped at FLD_LOOKUP_CHAIN_MAX).
 *                                Walk is aborted; -ENOENT returned.
 *   fld_lookup_bad_next_offset — curr_off is zero or fails
 *                                fid_cxl_offset_is_valid(); the chain
 *                                pointer (head or fce_next) is bogus.
 *   fld_lookup_bad_data_offset — flde->fce_data is zero or fails
 *                                fid_cxl_offset_is_valid(), or the
 *                                lu_seq_range pointer derived from it
 *                                could not be obtained.
 *   fld_lookup_self_loop       — flde->fce_next == curr_off after a
 *                                refresh of the entry cacheline.
 *                                Forward progress is impossible.
 *   fld_lookup_bad_range       — the snapshotted lu_seq_range failed
 *                                fld_lookup_range_valid() (either
 *                                !lu_seq_range_is_sane(), an empty
 *                                range, or lsr_flags is neither
 *                                LU_SEQ_RANGE_MDT nor LU_SEQ_RANGE_OST).
 *                                Applied to both the direct hit path
 *                                and the previous/sentinel range path.
 */
extern atomic_long_t fld_lookup_chain_too_long;
extern atomic_long_t fld_lookup_bad_next_offset;
extern atomic_long_t fld_lookup_bad_data_offset;
extern atomic_long_t fld_lookup_self_loop;
extern atomic_long_t fld_lookup_bad_range;

/*
 * Absolute cap on a single fld_cache_lookup() chain walk.  Used as an
 * upper clamp on the dynamic max_iters = fci_cache_count*2 + 1024 so
 * that a corrupted CXL fci_cache_count cannot inflate the bound to
 * the point where the walk effectively never terminates.
 */
#define FLD_LOOKUP_CHAIN_MAX	(8192U)

/*
 * Patch 7F — FLD entry lifetime / DRAM_PRIVATE / quarantine counters.
 *
 * These counters diagnose the np=32 regression observed after Patch 7D
 * where freelist[1] (the 64-B size class that backs struct
 * fld_cache_entry) reports "bad guard" errors and the lookup path
 * reports fld_lookup_bad_data_offset.  The working hypothesis is that
 * a deleted FLD entry is returned to the CXL free list while a
 * lock-free seqcount reader on another node still holds a stale
 * curr_off pointing at it; the next allocator pop then sees the
 * still-in-use bytes as an invalid free-block header.
 *
 * Exposed read-only via the `fld_lifetime_stats` module-param entry
 * (mirrors fld_grant_stats / fld_seqcount_stats / fld_local_lock_stats
 * / fld_lookup_stats).
 *
 *   fld_entry_free_linked       — fld_entry_validate_for_free() observed
 *                                 a non-zero link offset (fce_next,
 *                                 fce_prev, fce_lru_next, fce_lru_prev)
 *                                 on an entry about to be freed.  The
 *                                 free is suppressed and the entry is
 *                                 quarantined (intentional leak).
 *   fld_entry_free_bad_data     — same path but the failure was a
 *                                 non-zero fce_data that did not pass
 *                                 fid_cxl_offset_is_valid().  Suggests
 *                                 a missed fce_data_free() before free.
 *   fld_entry_free_wrong_domain — entry pointer did not satisfy
 *                                 fid_cxl_ptr_is_cxl() on a node that
 *                                 expected to free a CXL entry, or did
 *                                 satisfy it on a DRAM_PRIVATE cache.
 *                                 The free is suppressed.
 *   fld_entry_quarantined       — every entry routed to the quarantine
 *                                 / intentional-leak path (the safe
 *                                 reclaim suppression for in-flight
 *                                 lock-free readers).  Includes both
 *                                 the unconditional quarantine while
 *                                 fld_cxl_quarantine_reuse=1 and the
 *                                 validation-failure cases above.
 *   fld_entry_reuse_suppressed  — pool returns suppressed by
 *                                 fld_cxl_quarantine_reuse=1 (i.e. an
 *                                 entry that would otherwise have been
 *                                 returned to the CXL entry pool /
 *                                 freelist[1]).
 *   fld_data_quarantined        — lu_seq_range payloads (32-B class)
 *                                 routed to the quarantine path
 *                                 instead of being returned to the CXL
 *                                 free list.
 *   fld_c3_private_cxl_attempt  — a DRAM_PRIVATE (client-only) cache
 *                                 path nevertheless reached a code site
 *                                 that would have called fid_cxl_alloc
 *                                 / fid_cxl_free for a per-entry
 *                                 allocation.  Must stay 0 on a clean
 *                                 client-only node (e.g. C3); a non-zero
 *                                 reading indicates the DRAM_PRIVATE
 *                                 plumbing leaked back into a CXL path.
 */
extern atomic_long_t fld_entry_free_linked;
extern atomic_long_t fld_entry_free_bad_data;
extern atomic_long_t fld_entry_free_wrong_domain;
extern atomic_long_t fld_entry_quarantined;
extern atomic_long_t fld_entry_reuse_suppressed;
extern atomic_long_t fld_data_quarantined;
extern atomic_long_t fld_c3_private_cxl_attempt;

/*
 * Diagnostic counters (atomic_long_t — kernel-DRAM, per-node only).
 * Exposed read-only via the fld_grant_stats module param.  Naming
 * mirrors the TraCT paper's transition events.
 */
extern atomic_long_t fld_grant_acquire_total;
extern atomic_long_t fld_grant_acquire_claim_free;
extern atomic_long_t fld_grant_acquire_handoff_recv;
extern atomic_long_t fld_grant_release_handoff;
extern atomic_long_t fld_grant_release_free;
extern atomic_long_t fld_grant_spin_iters;
extern atomic_long_t fld_grant_timeouts;
extern atomic_long_t fld_grant_disabled_calls;

# ifdef HAVE_SERVER_SUPPORT
struct fld_thread_info {
	struct lu_seq_range fti_rec;
	struct lu_seq_range fti_lrange;
	struct lu_seq_range fti_irange;
};

extern struct lu_context_key fld_thread_key;

struct dt_device;
int fld_index_init(const struct lu_env *env, struct lu_server_fld *fld,
		   struct dt_device *dt, int type);

void fld_index_fini(const struct lu_env *env, struct lu_server_fld *fld);

int fld_declare_index_create(const struct lu_env *env,
			     struct lu_server_fld *fld,
			     const struct lu_seq_range *new_range,
			     struct thandle *th);

int fld_index_create(const struct lu_env *env, struct lu_server_fld *fld,
		     const struct lu_seq_range *new_range, struct thandle *th);

int fld_index_lookup(const struct lu_env *env, struct lu_server_fld *fld,
		     u64 seq, struct lu_seq_range *range);

int fld_name_to_index(const char *name, __u32 *index);

int fld_server_mod_init(void);
void fld_server_mod_exit(void);

int fld_server_read(const struct lu_env *env, struct lu_server_fld *fld,
		    struct lu_seq_range *range, void *data, int data_len);

extern const struct file_operations fld_debugfs_seq_fops;
extern struct dentry *fld_debugfs_dir;

# endif /* HAVE_SERVER_SUPPORT */

int fld_client_rpc(struct obd_export *exp, struct lu_seq_range *range,
		   __u32 fld_op, struct ptlrpc_request **reqp);

extern struct ldebugfs_vars fld_client_debugfs_list[];

struct fld_cache *fld_cache_init(const char *name, int cache_size,
				 int cache_threshold, bool use_global_root);

void fld_cache_fini(struct fld_cache *cache);

void fld_cache_flush(struct fld_cache *cache);

int fld_cache_insert(struct fld_cache *cache,
		     const struct lu_seq_range *range);

struct fld_cache_entry
*fld_cache_entry_create(const struct lu_seq_range *range);

int fld_cache_insert_nolock(struct fld_cache *cache,
			    struct fld_cache_entry *f_new);

/*
 * [cxl-direct D1] Fused delete+insert under ONE FLD-domain hold + ONE
 * seqcount writer bracket, so a peer node can never observe the
 * intermediate "old range deleted, new range not yet inserted" state.
 * drop_range == NULL degrades to a plain insert.
 */
int fld_cache_replace_nolock(struct fld_cache *cache,
			     const struct lu_seq_range *drop_range,
			     struct fld_cache_entry *f_new);

void fld_cache_delete_nolock(struct fld_cache *cache,
			     const struct lu_seq_range *range);
int fld_cache_lookup(struct fld_cache *cache,
		     const u64 seq, struct lu_seq_range *range);

static inline const char *
fld_target_name(const struct lu_fld_target *tar)
{
#ifdef HAVE_SERVER_SUPPORT
	if (tar->ft_srv != NULL)
		return tar->ft_srv->lsf_name;
#endif

	return tar->ft_exp->exp_obd->obd_name;
}

#endif /* __FLD_INTERNAL_H */
