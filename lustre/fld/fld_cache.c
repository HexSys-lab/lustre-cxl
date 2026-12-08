// SPDX-License-Identifier: GPL-2.0

/*
 * Copyright (c) 2007, 2010, Oracle and/or its affiliates. All rights reserved.
 * Use is subject to license terms.
 *
 * Copyright (c) 2012, 2014, Intel Corporation.
 */

/*
 * This file is part of Lustre, http://www.lustre.org/
 *
 * FLD (Fids Location Database)
 *
 * Author: Pravin Shelar <pravin.shelar@sun.com>
 * Author: Yury Umanets <umka@clusterfs.com>
 */

#include <linux/string.h>
#define DEBUG_SUBSYSTEM S_FLD

#include <libcfs/libcfs.h>
#include <linux/atomic.h>
#include <linux/module.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <obd_support.h>
#include <lustre_fld.h>
#include "fld_internal.h"
#include <fid_cxl_alloc.h> /* Include CXL allocator */

/*
 * Per-node FLD cache rwlock in DRAM.  See comment on the extern in
 * fld_internal.h; this lock must not live in CXL shared memory.
 */
DEFINE_RWLOCK(fld_cxl_cache_lock);
EXPORT_SYMBOL(fld_cxl_cache_lock);

/*
 * TraCT Section 4.2 — Tier-1 (node-local DRAM) lock for the FLD
 * shared-metadata domain.  See the extern declaration in fld_internal.h
 * for the full rationale.  Acquired immediately before, and released
 * immediately after, cxl_global_lock()/cxl_global_unlock() in every
 * FLD cache path that touches shared CXL state.
 */
DEFINE_SPINLOCK(fld_cxl_global_gate);
EXPORT_SYMBOL(fld_cxl_global_gate);

/* ====================================================================== *
 * TraCT Section 4.2 — Tier-2 request/grant ownership protocol.
 *
 * Implementation is intentionally scoped to the FLD shared-metadata
 * domain only (see commentary on struct fld_grant_table in
 * fld_internal.h).  The full universal lock manager from the paper is
 * NOT built here; only the FLD path is converted.
 * ====================================================================== */

/*
 * fld_node_id — operator-set per-node identity (0..FLD_GRANT_MAX_NODES-1).
 * Each MDT node MUST be configured with a unique value (e.g. via
 * /etc/modprobe.d).  An out-of-range value disables the request/grant
 * protocol on this node; correctness still holds because the inner
 * cxl_seq_lock is taken regardless.
 */
static unsigned int fld_node_id;
module_param(fld_node_id, uint, 0644);
MODULE_PARM_DESC(fld_node_id,
	"Local node id used by the FLD request/grant protocol (TraCT §4.2). "
	"Must be unique per node, in range 0..7. Out-of-range disables the "
	"protocol; the underlying cxl_seq_lock still ensures correctness.");

/* Diagnostic counters — see extern declarations in fld_internal.h. */
atomic_long_t fld_grant_acquire_total       = ATOMIC_LONG_INIT(0);
atomic_long_t fld_grant_acquire_claim_free  = ATOMIC_LONG_INIT(0);
atomic_long_t fld_grant_acquire_handoff_recv = ATOMIC_LONG_INIT(0);
atomic_long_t fld_grant_release_handoff     = ATOMIC_LONG_INIT(0);
atomic_long_t fld_grant_release_free        = ATOMIC_LONG_INIT(0);
atomic_long_t fld_grant_spin_iters          = ATOMIC_LONG_INIT(0);
atomic_long_t fld_grant_timeouts            = ATOMIC_LONG_INIT(0);
atomic_long_t fld_grant_disabled_calls      = ATOMIC_LONG_INIT(0);
EXPORT_SYMBOL(fld_grant_acquire_total);
EXPORT_SYMBOL(fld_grant_acquire_claim_free);
EXPORT_SYMBOL(fld_grant_acquire_handoff_recv);
EXPORT_SYMBOL(fld_grant_release_handoff);
EXPORT_SYMBOL(fld_grant_release_free);
EXPORT_SYMBOL(fld_grant_spin_iters);
EXPORT_SYMBOL(fld_grant_timeouts);
EXPORT_SYMBOL(fld_grant_disabled_calls);

/*
 * Read-only sysfs-style stats dump:
 *   cat /sys/module/fld/parameters/fld_grant_stats
 */
static int fld_grant_stats_show(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE,
		"node_id=%u\n"
		"acquire_total=%lu\n"
		"acquire_claim_free=%lu\n"
		"acquire_handoff_recv=%lu\n"
		"release_handoff=%lu\n"
		"release_free=%lu\n"
		"spin_iters=%lu\n"
		"timeouts=%lu\n"
		"disabled_calls=%lu\n",
		fld_node_id,
		atomic_long_read(&fld_grant_acquire_total),
		atomic_long_read(&fld_grant_acquire_claim_free),
		atomic_long_read(&fld_grant_acquire_handoff_recv),
		atomic_long_read(&fld_grant_release_handoff),
		atomic_long_read(&fld_grant_release_free),
		atomic_long_read(&fld_grant_spin_iters),
		atomic_long_read(&fld_grant_timeouts),
		atomic_long_read(&fld_grant_disabled_calls));
}

static const struct kernel_param_ops fld_grant_stats_ops = {
	.get = fld_grant_stats_show,
};
module_param_cb(fld_grant_stats, &fld_grant_stats_ops, NULL, 0444);
MODULE_PARM_DESC(fld_grant_stats,
	"Read-only diagnostics for the TraCT §4.2 request/grant protocol.");

/*
 * fld_grant_get — return the published grant table, or NULL if it
 * has not been bootstrapped yet (or the magic does not validate, e.g.
 * a torn write across reboots).  Always invalidates before reading so
 * cross-node updates are observed.
 */
static struct fld_grant_table *fld_grant_get(struct cxl_alloc_header *header)
{
	size_t off;
	struct fld_grant_table *table;

	if (!header)
		return NULL;
	invalidate_region(&header->v2_reserved[0], sizeof(header->v2_reserved[0]));
	off = READ_ONCE(header->v2_reserved[0]);
	if (!off || !fid_cxl_offset_is_valid(off))
		return NULL;
	table = (struct fld_grant_table *)fid_cxl_offset_to_ptr(off);
	if (!table)
		return NULL;
	invalidate_region(&table->fgt_ctrl, sizeof(table->fgt_ctrl));
	if (READ_ONCE(table->fgt_ctrl.fgc_magic) != FLD_GRANT_TABLE_MAGIC)
		return NULL;
	return table;
}

/*
 * fld_grant_table_bootstrap — one-shot bump-allocate + CAS-publish.
 *
 * Called from fld_cache_init() under cold-path conditions.  Safe to
 * call concurrently from multiple nodes: only the CAS winner persists
 * its table; all other allocations are freed back to the pool.
 */
static void fld_grant_table_bootstrap(struct cxl_alloc_header *header)
{
	struct fld_grant_table *table;
	size_t my_off;
	size_t cur_off;

	if (!header)
		return;

	invalidate_region(&header->v2_reserved[0], sizeof(header->v2_reserved[0]));
	cur_off = READ_ONCE(header->v2_reserved[0]);
	if (cur_off && fid_cxl_offset_is_valid(cur_off))
		return; /* already published by us or another node */

	table = (struct fld_grant_table *)fid_cxl_alloc(sizeof(*table));
	if (!table) {
		pr_warn("[CXL_FLD]: grant-table alloc failed; falling back to seq_lock-only\n");
		return;
	}
	memset(table, 0, sizeof(*table));
	table->fgt_ctrl.fgc_magic   = FLD_GRANT_TABLE_MAGIC;
	table->fgt_ctrl.fgc_n_nodes = FLD_GRANT_MAX_NODES;
	table->fgt_ctrl.fgc_owner   = FLD_GRANT_OWNER_FREE;
	table->fgt_ctrl.fgc_version = 0;
	table->fgt_ctrl.fgc_hint    = 0;
	/* Persist the fully-initialised table BEFORE publishing its offset. */
	flush_region_and_sfence(table, sizeof(*table));

	my_off = fid_cxl_ptr_to_offset(table);
	if (__sync_bool_compare_and_swap(&header->v2_reserved[0], 0, my_off)) {
		flush_region_and_sfence(&header->v2_reserved[0],
					sizeof(header->v2_reserved[0]));
		pr_info("[CXL_FLD]: TraCT grant table published at offset %zu (N=%u)\n",
			my_off, FLD_GRANT_MAX_NODES);
		return;
	}
	/* Lost the publish race; release our copy. */
	fid_cxl_free(table, sizeof(*table));
}

/*
 * fld_grant_acquire — TraCT §4.2 request/grant acquire for the FLD domain.
 *
 * Pre-condition: caller holds fld_cxl_global_gate (Patch 1 tier-1 DRAM
 * lock).  As a consequence, only one thread per node ever calls this
 * function at a time, which is what makes the per-node request slot a
 * single-writer object and the bounded spin safe.
 */
static void fld_grant_acquire(struct cxl_alloc_header *header)
{
	struct fld_grant_table *table;
	struct fld_grant_request *req;
	unsigned int me = fld_node_id;
	unsigned int owner;
	unsigned long iter;

	if (me >= FLD_GRANT_MAX_NODES) {
		atomic_long_inc(&fld_grant_disabled_calls);
		return;
	}
	table = fld_grant_get(header);
	if (!table) {
		atomic_long_inc(&fld_grant_disabled_calls);
		return;
	}

	req = &table->fgt_req[me];

	/* 1. Publish my request on its own cacheline. */
	WRITE_ONCE(req->fgr_request, 1);
	flush_region_and_sfence(req, sizeof(*req));

	/* 2. Wait until I am the owner (either by handoff or by claiming FREE). */
	for (iter = 0; ; iter++) {
		invalidate_region(&table->fgt_ctrl, sizeof(table->fgt_ctrl));
		owner = READ_ONCE(table->fgt_ctrl.fgc_owner);
		if (owner == me) {
			atomic_long_inc(&fld_grant_acquire_handoff_recv);
			break;
		}
		if (owner == FLD_GRANT_OWNER_FREE) {
			if (__sync_bool_compare_and_swap(&table->fgt_ctrl.fgc_owner,
							 FLD_GRANT_OWNER_FREE,
							 me)) {
				flush_region_and_sfence(&table->fgt_ctrl,
							sizeof(table->fgt_ctrl));
				atomic_long_inc(&fld_grant_acquire_claim_free);
				break;
			}
			/* CAS lost; retry */
		}
		cpu_relax();
		if ((iter & 0xfffUL) == 0 && iter)
			atomic_long_add(0x1000, &fld_grant_spin_iters);
		if (iter >= FLD_GRANT_SPIN_BOUND) {
			atomic_long_inc(&fld_grant_timeouts);
			pr_warn_ratelimited("[CXL_FLD]: grant acquire bound exceeded "
				"(node=%u owner=%u); proceeding under cxl_seq_lock\n",
				me, owner);
			break;
		}
	}

	/* 3. I now own the grant — clear my request bit. */
	WRITE_ONCE(req->fgr_request, 0);
	flush_region_and_sfence(req, sizeof(*req));
	atomic_long_inc(&fld_grant_acquire_total);
}

/*
 * fld_grant_release — TraCT §4.2 rotating-fairness handoff.
 *
 * Scans request slots starting at (me+1) mod N and hands ownership
 * directly to the first node observed requesting.  If no node is
 * waiting, marks the owner FREE.  Either way, version is bumped so a
 * future reader fast path (Patch 4) can detect intervening writers.
 */
static void fld_grant_release(struct cxl_alloc_header *header)
{
	struct fld_grant_table *table;
	unsigned int me = fld_node_id;
	unsigned int start;
	unsigned int n;
	unsigned int k;

	if (me >= FLD_GRANT_MAX_NODES)
		return;
	table = fld_grant_get(header);
	if (!table)
		return;

	/* Bump version under our exclusive ownership. */
	table->fgt_ctrl.fgc_version++;

	/* Rotating scan starting just past self. */
	start = (me + 1U) % FLD_GRANT_MAX_NODES;
	for (k = 0; k < FLD_GRANT_MAX_NODES; k++) {
		n = (start + k) % FLD_GRANT_MAX_NODES;
		if (n == me)
			continue;
		invalidate_region(&table->fgt_req[n], sizeof(table->fgt_req[n]));
		if (READ_ONCE(table->fgt_req[n].fgr_request) == 1) {
			WRITE_ONCE(table->fgt_ctrl.fgc_owner, n);
			table->fgt_ctrl.fgc_hint =
				(n + 1U) % FLD_GRANT_MAX_NODES;
			flush_region_and_sfence(&table->fgt_ctrl,
						sizeof(table->fgt_ctrl));
			atomic_long_inc(&fld_grant_release_handoff);
			return;
		}
	}

	/* No requester: release ownership. */
	WRITE_ONCE(table->fgt_ctrl.fgc_owner, FLD_GRANT_OWNER_FREE);
	flush_region_and_sfence(&table->fgt_ctrl, sizeof(table->fgt_ctrl));
	atomic_long_inc(&fld_grant_release_free);
}

/* ====================================================================== *
 * TraCT Section 4.3 — Patch 4: explicit publish ordering + versioning
 * (FLD shared-metadata domain only).
 *
 * See struct fld_seqcount in fld_internal.h for the protocol contract.
 * This file provides:
 *   - bootstrap of the CXL-resident seqcount object (CAS-published into
 *     header->v2_reserved[1]);
 *   - writer enter/exit helpers (FP: ODD → mutate → flush → EVEN);
 *   - reader snapshot helper (invalidate + read);
 *   - diagnostic counters + read-only module param.
 * The reader fast path itself is wired into fld_cache_lookup further
 * below; writer bracketing is added at every site that mutates the
 * cross-node-visible chain pointers or fci_cache_count.
 * ====================================================================== */

atomic_long_t fld_seqcount_fast_hits        = ATOMIC_LONG_INIT(0);
atomic_long_t fld_seqcount_fast_misses      = ATOMIC_LONG_INIT(0);
atomic_long_t fld_seqcount_retries          = ATOMIC_LONG_INIT(0);
atomic_long_t fld_seqcount_odd_observed     = ATOMIC_LONG_INIT(0);
atomic_long_t fld_seqcount_fallbacks        = ATOMIC_LONG_INIT(0);
atomic_long_t fld_seqcount_disabled_calls   = ATOMIC_LONG_INIT(0);
EXPORT_SYMBOL(fld_seqcount_fast_hits);
EXPORT_SYMBOL(fld_seqcount_fast_misses);
EXPORT_SYMBOL(fld_seqcount_retries);
EXPORT_SYMBOL(fld_seqcount_odd_observed);
EXPORT_SYMBOL(fld_seqcount_fallbacks);
EXPORT_SYMBOL(fld_seqcount_disabled_calls);

static int fld_seqcount_stats_show(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE,
		"fast_hits=%lu\n"
		"fast_misses=%lu\n"
		"retries=%lu\n"
		"odd_observed=%lu\n"
		"fallbacks=%lu\n"
		"disabled_calls=%lu\n",
		atomic_long_read(&fld_seqcount_fast_hits),
		atomic_long_read(&fld_seqcount_fast_misses),
		atomic_long_read(&fld_seqcount_retries),
		atomic_long_read(&fld_seqcount_odd_observed),
		atomic_long_read(&fld_seqcount_fallbacks),
		atomic_long_read(&fld_seqcount_disabled_calls));
}

static const struct kernel_param_ops fld_seqcount_stats_ops = {
	.get = fld_seqcount_stats_show,
};
module_param_cb(fld_seqcount_stats, &fld_seqcount_stats_ops, NULL, 0444);
MODULE_PARM_DESC(fld_seqcount_stats,
	"Read-only diagnostics for the TraCT §4.3 seqcount reader protocol.");

/* ====================================================================== *
 * Patch 5 — low-noise counters for the local DRAM gate and the recovery
 * stale-state path.  Two separate axes, exposed through a single
 * read-only sysfs module-param entry to match the existing pattern
 * (`fld_grant_stats`, `fld_seqcount_stats`).  All increments are
 * lock-free atomic_long_inc on a hot path; no printk is added.
 * ====================================================================== */

atomic_long_t fld_gate_acquire_total = ATOMIC_LONG_INIT(0);
atomic_long_t fld_gate_contended     = ATOMIC_LONG_INIT(0);
atomic_long_t fld_recovery_drained   = ATOMIC_LONG_INIT(0);
EXPORT_SYMBOL(fld_gate_acquire_total);
EXPORT_SYMBOL(fld_gate_contended);
EXPORT_SYMBOL(fld_recovery_drained);

static int fld_local_lock_stats_show(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE,
		"gate_acquire_total=%lu\n"
		"gate_contended=%lu\n"
		"recovery_drained=%lu\n",
		atomic_long_read(&fld_gate_acquire_total),
		atomic_long_read(&fld_gate_contended),
		atomic_long_read(&fld_recovery_drained));
}

static const struct kernel_param_ops fld_local_lock_stats_ops = {
	.get = fld_local_lock_stats_show,
};
module_param_cb(fld_local_lock_stats, &fld_local_lock_stats_ops, NULL, 0444);
MODULE_PARM_DESC(fld_local_lock_stats,
	"Read-only diagnostics for the FLD node-local DRAM gate "
	"(acquire/contention counters) and the recovery stale-state "
	"rejection counter.");

/* ====================================================================== *
 * Patch 7C — defensive bounded traversal counters for fld_cache_lookup.
 *
 * Both the seqcount fast path and the locked slow path now route every
 * chain walk through fld_lookup_walk(), which validates and refreshes
 * each CXL offset and lu_seq_range before trusting it.  These counters
 * are bumped from that single helper.
 *
 * Exposed read-only via the `fld_lookup_stats` module-param entry,
 * mirroring `fld_grant_stats`, `fld_seqcount_stats`, and
 * `fld_local_lock_stats`.
 * ====================================================================== */
atomic_long_t fld_lookup_chain_too_long  = ATOMIC_LONG_INIT(0);
atomic_long_t fld_lookup_bad_next_offset = ATOMIC_LONG_INIT(0);
atomic_long_t fld_lookup_bad_data_offset = ATOMIC_LONG_INIT(0);
atomic_long_t fld_lookup_self_loop       = ATOMIC_LONG_INIT(0);
atomic_long_t fld_lookup_bad_range       = ATOMIC_LONG_INIT(0);
EXPORT_SYMBOL(fld_lookup_chain_too_long);
EXPORT_SYMBOL(fld_lookup_bad_next_offset);
EXPORT_SYMBOL(fld_lookup_bad_data_offset);
EXPORT_SYMBOL(fld_lookup_self_loop);
EXPORT_SYMBOL(fld_lookup_bad_range);

static int fld_lookup_stats_show(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE,
		"chain_too_long=%lu\n"
		"bad_next_offset=%lu\n"
		"bad_data_offset=%lu\n"
		"self_loop=%lu\n"
		"bad_range=%lu\n",
		atomic_long_read(&fld_lookup_chain_too_long),
		atomic_long_read(&fld_lookup_bad_next_offset),
		atomic_long_read(&fld_lookup_bad_data_offset),
		atomic_long_read(&fld_lookup_self_loop),
		atomic_long_read(&fld_lookup_bad_range));
}

static const struct kernel_param_ops fld_lookup_stats_ops = {
	.get = fld_lookup_stats_show,
};
module_param_cb(fld_lookup_stats, &fld_lookup_stats_ops, NULL, 0444);
MODULE_PARM_DESC(fld_lookup_stats,
	"Read-only diagnostics for Patch 7C defensive FLD lookup "
	"(bounded traversal, offset validation, self-loop detection, "
	"lu_seq_range validation).");

/* ====================================================================== *
 * [cxl-direct F3] — diagnostics for the single-hold insert path.
 *
 * fld_cache_insert_nolock() now performs the WHOLE logical insert
 * (shrink + find-position walk + splice/overlap handling + range-merge
 * fixup) under ONE cxl_global_lock hold and ONE seqcount writer
 * bracket, so two nodes can no longer interleave the multi-step
 * invariant-restoring sequence (the Apr 23 2026 fld_fix_new_list
 * LASSERT panic, see docs/cxl-redesign/08-write-coordination-target.md).
 *
 * These counters make the one expensive cluster run diagnostic:
 *   insert_domain_holds / insert_hold_ns_total — how often / how long
 *       the whole-insert critical section is held;
 *   insert_walk_len_max — longest find-position walk (chain health);
 *   fixup_merges / fixup_overlap_rewrites / fixup_deletes /
 *   fixup_restarts — what the fixup actually did;
 *   fixup_sanity_trips — bumped immediately BEFORE each kept LASSERT,
 *       so a panic on the console can be correlated with a counter
 *       even if the crashdump is lost.
 * ====================================================================== */
atomic_long_t fld_insert_domain_holds    = ATOMIC_LONG_INIT(0);
atomic_long_t fld_insert_hold_ns_total   = ATOMIC_LONG_INIT(0);
atomic_long_t fld_insert_walk_len_max    = ATOMIC_LONG_INIT(0);
atomic_long_t fld_fixup_merges           = ATOMIC_LONG_INIT(0);
atomic_long_t fld_fixup_overlap_rewrites = ATOMIC_LONG_INIT(0);
atomic_long_t fld_fixup_deletes          = ATOMIC_LONG_INIT(0);
atomic_long_t fld_fixup_restarts         = ATOMIC_LONG_INIT(0);
atomic_long_t fld_fixup_sanity_trips     = ATOMIC_LONG_INIT(0);
atomic_long_t fld_shrink_aborts          = ATOMIC_LONG_INIT(0);
atomic_long_t fld_replace_fused          = ATOMIC_LONG_INIT(0);

static void fld_stat_update_max(atomic_long_t *m, long v)
{
	long cur = atomic_long_read(m);

	while (v > cur) {
		long old = atomic_long_cmpxchg(m, cur, v);

		if (old == cur)
			break;
		cur = old;
	}
}

static int fld_insert_stats_show(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE,
		"insert_domain_holds=%lu\n"
		"insert_hold_ns_total=%lu\n"
		"insert_walk_len_max=%lu\n"
		"fixup_merges=%lu\n"
		"fixup_overlap_rewrites=%lu\n"
		"fixup_deletes=%lu\n"
		"fixup_restarts=%lu\n"
		"fixup_sanity_trips=%lu\n"
		"shrink_aborts=%lu\n"
		"replace_fused=%lu\n",
		atomic_long_read(&fld_insert_domain_holds),
		atomic_long_read(&fld_insert_hold_ns_total),
		atomic_long_read(&fld_insert_walk_len_max),
		atomic_long_read(&fld_fixup_merges),
		atomic_long_read(&fld_fixup_overlap_rewrites),
		atomic_long_read(&fld_fixup_deletes),
		atomic_long_read(&fld_fixup_restarts),
		atomic_long_read(&fld_fixup_sanity_trips),
		atomic_long_read(&fld_shrink_aborts),
		atomic_long_read(&fld_replace_fused));
}

static const struct kernel_param_ops fld_insert_stats_ops = {
	.get = fld_insert_stats_show,
};
module_param_cb(fld_insert_stats, &fld_insert_stats_ops, NULL, 0444);
MODULE_PARM_DESC(fld_insert_stats,
	"Read-only diagnostics for the [cxl-direct F3] single-hold FLD "
	"insert path (domain-hold count/duration, walk length, fixup "
	"merge/overlap/delete/restart activity, sanity-assert trips).");

/* ====================================================================== *
 * Patch 7F — FLD entry lifetime / DRAM_PRIVATE / quarantine.
 *
 * Counters declared in fld_internal.h.  See the long comment block
 * there for what each counter measures and why.
 * ====================================================================== */

atomic_long_t fld_entry_free_linked       = ATOMIC_LONG_INIT(0);
atomic_long_t fld_entry_free_bad_data     = ATOMIC_LONG_INIT(0);
atomic_long_t fld_entry_free_wrong_domain = ATOMIC_LONG_INIT(0);
atomic_long_t fld_entry_quarantined       = ATOMIC_LONG_INIT(0);
atomic_long_t fld_entry_reuse_suppressed  = ATOMIC_LONG_INIT(0);
atomic_long_t fld_data_quarantined        = ATOMIC_LONG_INIT(0);
atomic_long_t fld_c3_private_cxl_attempt  = ATOMIC_LONG_INIT(0);
EXPORT_SYMBOL(fld_entry_free_linked);
EXPORT_SYMBOL(fld_entry_free_bad_data);
EXPORT_SYMBOL(fld_entry_free_wrong_domain);
EXPORT_SYMBOL(fld_entry_quarantined);
EXPORT_SYMBOL(fld_entry_reuse_suppressed);
EXPORT_SYMBOL(fld_data_quarantined);
EXPORT_SYMBOL(fld_c3_private_cxl_attempt);

/*
 * fld_cxl_quarantine_reuse — module param controlling Patch 7F's
 * conservative reclaim policy for deleted FLD entries / payloads.
 *
 * When 1 (default), deleted entries and their lu_seq_range payloads
 * are NOT returned to the CXL entry pool / freelist[1] / freelist[0];
 * they are intentionally leaked for the lifetime of the mount.  This
 * is a deliberate trade of bounded CXL memory for the elimination of
 * the immediate-reuse hazard against in-flight lock-free seqcount
 * readers (which can still hold a stale curr_off from before the
 * writer epoch closed).
 *
 * When 0, the historical behaviour is restored (entry is returned to
 * the pool immediately after the writer epoch closes).  Use only for
 * regression-bisection or once the lock-free reader hazard has been
 * fully addressed by a future patch.
 */
static unsigned int fld_cxl_quarantine_reuse = 1;
module_param(fld_cxl_quarantine_reuse, uint, 0644);
MODULE_PARM_DESC(fld_cxl_quarantine_reuse,
	"Patch 7F: 1 = leak deleted FLD CXL entries/payloads instead of "
	"returning them to the CXL free list (suppresses immediate-reuse "
	"hazard against in-flight lock-free seqcount readers).  0 = "
	"restore historical immediate-reuse (debug only).");

/*
 * g_fld_dram_private_mode — diagnostic-only fallback shadow of the
 * per-cache FLD_CACHE_FLAG_DRAM_PRIVATE flag.
 *
 * Patch 7F-B rule:
 *
 *   Correctness decisions about whether a particular FLD cache is
 *   DRAM-private MUST use fld_cache_is_dram_private(cache) whenever a
 *   struct fld_cache * is in scope.  This module-global is kept only
 *   for two situations where no cache pointer is available:
 *
 *     1. The fld_lifetime_stats sysfs show callback, which has no
 *        cache argument (and emits the value as
 *        "diagnostic_dram_private_mode=...").
 *
 *     2. The defensive bailout at the top of fld_cache_entry_create(),
 *        which is a leaf helper that does not take a struct fld_cache *
 *        argument.  The real gate against DRAM_PRIVATE caches reaching
 *        this leaf is the early-return in fld_cache_insert() /
 *        fld_cache_insert_nolock() (which both use the per-cache flag);
 *        the global check here only fires if a future caller bypasses
 *        the cache-flag gate, in which case fld_c3_private_cxl_attempt
 *        is incremented and -ENOMEM is returned.
 *
 * The flag is set at fld_cache_init() time on client-only / OST-only
 * nodes that do not participate in the shared CXL FLD cache
 * (fid_cxl_is_shared_memory() == false).  It is sticky for the lifetime
 * of the module.
 */
static bool g_fld_dram_private_mode;

static int fld_lifetime_stats_show(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE,
		"quarantine_enabled=%u\n"
		"diagnostic_dram_private_mode=%u\n"
		"entry_free_linked=%lu\n"
		"entry_free_bad_data=%lu\n"
		"entry_free_wrong_domain=%lu\n"
		"entry_quarantined=%lu\n"
		"entry_reuse_suppressed=%lu\n"
		"data_quarantined=%lu\n"
		"c3_private_cxl_attempt=%lu\n",
		fld_cxl_quarantine_reuse,
		g_fld_dram_private_mode ? 1U : 0U,
		atomic_long_read(&fld_entry_free_linked),
		atomic_long_read(&fld_entry_free_bad_data),
		atomic_long_read(&fld_entry_free_wrong_domain),
		atomic_long_read(&fld_entry_quarantined),
		atomic_long_read(&fld_entry_reuse_suppressed),
		atomic_long_read(&fld_data_quarantined),
		atomic_long_read(&fld_c3_private_cxl_attempt));
}

static const struct kernel_param_ops fld_lifetime_stats_ops = {
	.get = fld_lifetime_stats_show,
};
module_param_cb(fld_lifetime_stats, &fld_lifetime_stats_ops, NULL, 0444);
MODULE_PARM_DESC(fld_lifetime_stats,
	"Read-only diagnostics for Patch 7F: FLD entry lifetime / "
	"DRAM_PRIVATE / quarantine counters.");

/*
 * fld_entry_validate_for_free - Patch 7F sanity gate for freeing a
 * struct fld_cache_entry.
 *
 * Checks performed:
 *
 *   1. all four link offsets (fce_next/prev, fce_lru_next/prev) are
 *      zero (entry is fully unlinked).  Otherwise some reader walking
 *      the chain could still reach it through a stale neighbour.
 *
 *   2. fce_data is either zero (caller did fce_data_free already)
 *      OR a non-zero offset that passes fid_cxl_offset_is_valid()
 *      (caller has not yet freed the payload — still acceptable as
 *      long as the offset is plausible).  A non-zero but invalid
 *      fce_data indicates either a corrupted entry or a missed free.
 *
 *   3. entry pointer satisfies the expected allocation domain for the
 *      current node mode (CXL ↔ fid_cxl_ptr_is_cxl, DRAM_PRIVATE ↔
 *      !fid_cxl_ptr_is_cxl).
 *
 * Returns 0 on success.  On failure, bumps the appropriate counter,
 * emits a single pr_warn_ratelimited with the offset / fce_data /
 * link state and the expected domain, and returns a negative errno
 * so the caller can quarantine the entry instead of returning it to
 * the pool.
 */
static int fld_entry_validate_for_free(struct fld_cache_entry *e,
				       bool expect_cxl)
{
	bool is_cxl;
	bool ok = true;

	if (!e)
		return -EINVAL;

	/* Domain check first: a wrong-domain pointer cannot be safely
	 * dereferenced for the link fields below if it is not in any
	 * mapped region — but fid_cxl_ptr_is_cxl is a pure pointer-range
	 * comparison and is safe regardless.
	 */
	is_cxl = fid_cxl_ptr_is_cxl(e);
	if (is_cxl != expect_cxl) {
		atomic_long_inc(&fld_entry_free_wrong_domain);
		pr_warn_ratelimited(
			"[CXL_FLD] entry %p domain mismatch: is_cxl=%d expect_cxl=%d\n",
			e, (int)is_cxl, (int)expect_cxl);
		ok = false;
	}

	if (e->fce_next || e->fce_prev ||
	    e->fce_lru_next || e->fce_lru_prev) {
		atomic_long_inc(&fld_entry_free_linked);
		pr_warn_ratelimited(
			"[CXL_FLD] entry %p still linked at free: "
			"fce_next=%zu fce_prev=%zu lru_next=%zu lru_prev=%zu fce_data=%zu\n",
			e, e->fce_next, e->fce_prev,
			e->fce_lru_next, e->fce_lru_prev,
			e->fce_data);
		ok = false;
	}

	if (e->fce_data && !fid_cxl_offset_is_valid(e->fce_data)) {
		atomic_long_inc(&fld_entry_free_bad_data);
		pr_warn_ratelimited(
			"[CXL_FLD] entry %p bad fce_data offset=%zu at free\n",
			e, e->fce_data);
		ok = false;
	}

	return ok ? 0 : -EINVAL;
}

/*
 * fld_entry_quarantine_cxl - Patch 7F intentional-leak path for a CXL
 * struct fld_cache_entry that has just been removed from both the
 * entries chain and the LRU chain.
 *
 * Returning a CXL FLD entry to the entry pool / freelist[1] is racy
 * against in-flight lock-free seqcount readers on peer nodes: a peer
 * reader that snapshotted the pre-mutation even epoch may still be
 * about to dereference our just-freed offset.  The historical pattern
 * relied on the immediate flush + epoch bump being sufficient, but
 * that only protects readers that re-check the seqcount; a reader
 * mid-traversal cannot.
 *
 * The conservative fix used here is the same shape as RCU's "wait for
 * a grace period" — except we currently lack a CXL grace period
 * primitive, so we just never reclaim.  The freelist[1] bad-guard
 * signal observed in S6/S7 should disappear; if it does, the
 * hypothesis is confirmed and a future patch can add a bounded
 * grace-period reclaim.
 */
static void fld_entry_quarantine_cxl(struct fld_cache_entry *e)
{
	if (!e)
		return;
	/*
	 * Be defensive: clear the link fields and fce_data on a copy
	 * that may still be observed by stale readers.  This is best-
	 * effort — the cacheline is already flushed by the caller.
	 */
	e->fce_next = 0;
	e->fce_prev = 0;
	e->fce_lru_next = 0;
	e->fce_lru_prev = 0;
	e->fce_data = 0;
	if (fid_cxl_ptr_is_cxl(e))
		flush_region_and_sfence(e, sizeof(*e));

	atomic_long_inc(&fld_entry_quarantined);
	atomic_long_inc(&fld_entry_reuse_suppressed);
}

/*
 * fld_seqcount_get — return the published seqcount, or NULL if it has
 * not been bootstrapped yet (or the magic does not validate).  Always
 * invalidates before reading so cross-node bootstrap is observed.
 */
static struct fld_seqcount *fld_seqcount_get(struct cxl_alloc_header *header)
{
	size_t off;
	struct fld_seqcount *sc;

	if (!header)
		return NULL;
	invalidate_region(&header->v2_reserved[1], sizeof(header->v2_reserved[1]));
	off = READ_ONCE(header->v2_reserved[1]);
	if (!off || !fid_cxl_offset_is_valid(off))
		return NULL;
	sc = (struct fld_seqcount *)fid_cxl_offset_to_ptr(off);
	if (!sc)
		return NULL;
	invalidate_region(sc, sizeof(*sc));
	if (READ_ONCE(sc->fsc_magic) != FLD_SEQCOUNT_MAGIC)
		return NULL;
	return sc;
}

/*
 * fld_seqcount_bootstrap — one-shot bump-allocate + CAS-publish.
 *
 * Safe to call concurrently from multiple nodes: only the CAS winner
 * persists its object; all other allocations are returned to the pool.
 * Called from fld_cache_init().
 *
 * FP (flush-and-publish): the object is fully initialised and flushed
 * BEFORE its offset is CAS-published into header->v2_reserved[1].  A
 * reader that observes a non-zero offset is therefore guaranteed to
 * see a valid magic + a well-defined initial epoch.
 */
static void fld_seqcount_bootstrap(struct cxl_alloc_header *header)
{
	struct fld_seqcount *sc;
	size_t my_off;
	size_t cur_off;

	if (!header)
		return;

	invalidate_region(&header->v2_reserved[1], sizeof(header->v2_reserved[1]));
	cur_off = READ_ONCE(header->v2_reserved[1]);
	if (cur_off && fid_cxl_offset_is_valid(cur_off))
		return; /* already published */

	sc = (struct fld_seqcount *)fid_cxl_alloc(sizeof(*sc));
	if (!sc) {
		pr_warn("[CXL_FLD]: seqcount alloc failed; readers will always take locked path\n");
		return;
	}
	memset(sc, 0, sizeof(*sc));
	sc->fsc_magic = FLD_SEQCOUNT_MAGIC;
	sc->fsc_epoch = 0;	/* even / stable */
	/* FP: persist fully-initialised object BEFORE publishing its offset. */
	flush_region_and_sfence(sc, sizeof(*sc));

	my_off = fid_cxl_ptr_to_offset(sc);
	if (__sync_bool_compare_and_swap(&header->v2_reserved[1], 0, my_off)) {
		flush_region_and_sfence(&header->v2_reserved[1],
					sizeof(header->v2_reserved[1]));
		pr_info("[CXL_FLD]: TraCT seqcount published at offset %zu\n",
			my_off);
		return;
	}
	/* Lost the publish race; return our copy to the pool. */
	fid_cxl_free(sc, sizeof(*sc));
}

/*
 * fld_writer_enter — mark "writer in progress" (epoch -> odd).
 *
 * Caller MUST own the FLD domain (gate + grant + cxl_seq_lock).  Under
 * that exclusivity, the read-modify-write of fsc_epoch is safe without
 * any CAS — there is only one writer cluster-wide.
 *
 * Ordering contract (FP): every cacheline that the writer is about to
 * mutate must be flushed BETWEEN this call and the matching
 * fld_writer_exit().  A cross-node reader that observes the post-exit
 * even epoch is therefore guaranteed to also observe the data writes.
 */
static inline void fld_writer_enter(struct fld_seqcount *sc)
{
	u64 e;

	if (!sc)
		return;
	/* No invalidate needed — under XW we are the sole writer and own
	 * the cacheline; the previous exit's flush left it stable.  We
	 * invalidate defensively in case a fallback path was used. */
	invalidate_region(sc, sizeof(*sc));
	e = READ_ONCE(sc->fsc_epoch);
	WARN_ONCE(e & 1ULL,
		  "[CXL_FLD]: seqcount entered with odd epoch %llu — prior writer leaked?\n",
		  e);
	WRITE_ONCE(sc->fsc_epoch, e + 1ULL);	/* odd → "in progress" */
	flush_region_and_sfence(sc, sizeof(*sc));
}

/*
 * fld_writer_exit — publish "new generation" (epoch -> next even).
 *
 * Caller MUST have called fld_writer_enter() earlier in the same
 * critical section AND have already flushed every data cacheline it
 * mutated (the FP contract).  This is the LAST persistent write of the
 * writer transaction; readers that see the new even epoch can rely on
 * having observed all of the writer's data.
 */
static inline void fld_writer_exit(struct fld_seqcount *sc)
{
	u64 e;

	if (!sc)
		return;
	e = READ_ONCE(sc->fsc_epoch);
	WARN_ONCE(!(e & 1ULL),
		  "[CXL_FLD]: seqcount exited with even epoch %llu — missing enter?\n",
		  e);
	WRITE_ONCE(sc->fsc_epoch, e + 1ULL);	/* even → "stable, new gen" */
	flush_region_and_sfence(sc, sizeof(*sc));
}

/*
 * fld_reader_snap — sample the epoch for the seqcount reader protocol.
 *
 * Invalidates the cacheline first so cross-node writer updates are
 * observed.  Returns the current epoch verbatim; the caller is
 * responsible for retry logic (compare v1 == v2, both even).
 */
static inline u64 fld_reader_snap(struct fld_seqcount *sc)
{
	if (!sc)
		return 0;
	invalidate_region(sc, sizeof(*sc));
	return READ_ONCE(sc->fsc_epoch);
}

/*
 * CXL-only FLD cache helpers.
 * The cache is stored as offsets in CXL memory, never as kernel pointers.
 */
static inline struct cxl_alloc_header *fld_cxl_header(void)
{
	return (struct cxl_alloc_header *)fid_cxl_base();
}

static inline void *cxl_off_to_ptr(size_t offset)
{
	if (offset == 0)
		return NULL;
	if (!fid_cxl_offset_is_valid(offset)) {
		pr_err("[CXL_FLD]: Invalid CXL offset %zu\n", offset);
		return NULL;
	}
	return fid_cxl_offset_to_ptr(offset);
}

static inline size_t cxl_ptr_to_off(void *ptr)
{
	if (!ptr)
		return 0;
	return fid_cxl_ptr_to_offset(ptr);
}

static inline struct fld_cache_entry *cxl_entry_get(size_t offset)
{
	struct fld_cache_entry *entry = cxl_off_to_ptr(offset);

	if (entry)
		invalidate_region(entry, sizeof(*entry));
	return entry;
}

static inline void cxl_entry_flush(struct fld_cache_entry *entry)
{
	if (entry)
		flush_region_and_sfence(entry, sizeof(*entry));
}

static inline void cxl_cache_flush(struct fld_cache *cache)
{
	if (cache)
		flush_region_and_sfence(cache, sizeof(*cache));
}

static inline struct lu_seq_range *fce_data_get(struct fld_cache_entry *entry);

/*
 * fld_cxl_recovery_range_valid — sanity check for a lu_seq_range loaded
 * from a recovered FLD cache entry's fce_data.
 *
 * Checks:
 *
 *   1. pointer is non-NULL and offset-valid (fid_cxl_offset_is_valid).
 *   2. range is sane and non-zero (lu_seq_range_is_sane, lu_seq_range_is_zero).
 *   3. start < end (non-empty).
 *   4. range type is MDT or OST (fld_range_is_mdt, fld_range_is_ost).
 *
 * if this checks fails, the recovery will skip it
*/
static inline bool fld_cxl_recovery_range_valid(const struct lu_seq_range *r)
{
	if (!r) // nothing
		return false;
	
	// check the pointer first
	if (!lu_seq_range_is_sane(r) || lu_seq_range_is_zero(r) ||
	    r->lsr_start >= r->lsr_end)
		return false;
	
	// check range
	if (!fld_range_is_mdt(r) && !fld_range_is_ost(r))
		return false;
	return true;
}

/*
 * fld_cache_alloc_private_degraded — fallback allocator for a private
 * degraded FLD cache when the shared CXL cache is unavailable.
 *
 * This is used as a fallback on any node
 * that can't recover a valid cache from CXL at startup.
 * This is so it no longer clears header->fld_cache_root and no longer publishes a replacement global root; 
 *
 * The returned cache is allocated in DRAM and marked with
 * FLD_CACHE_FLAG_DRAM_PRIVATE. 
*/
static struct fld_cache *
fld_cache_alloc_private_degraded(const char *name, int cache_size,
				 int cache_threshold, const char *reason)
{
	struct fld_cache *cache;

	CERROR("[CXL_FLD]: %s; using private degraded FLD cache for '%s' "
	       "without publishing a new global root\n",
	       reason ? reason : "shared FLD cache unavailable", name);

	// fallback alloc
	OBD_ALLOC(cache, sizeof(*cache));
	if (!cache)
		return ERR_PTR(-ENOMEM);

	cache->fci_magic = FLD_CACHE_MAGIC;
	cache->fci_version = FLD_CACHE_VERSION;
	cache->fci_flags = FLD_CACHE_FLAG_DRAM_PRIVATE;
	strscpy(cache->fci_name, name, sizeof(cache->fci_name));
	cache->fci_cache_size = cache_size;
	cache->fci_threshold = cache_threshold;
	g_fld_dram_private_mode = true;

	return cache;
}

/*
 * fld_cxl_validate_recovered_cache — check for a struct fld_cache
 * loaded from CXL at startup.
 *
 * Checks:
 *
 *   1. cache pointer is non-NULL and in CXL (fid_cxl_ptr_is_cxl).
 *   2. header magic and version match expected values.
 *   3. cache size and count are within expected bounds.
 *   4. list head/tail offsets are either both zero or both valid.
 *   5. if list is non-empty, walk the entries and check:
 *      - each entry offset is valid and resolves to a struct fld_cache_entry.
 *      - the prev/next offsets form a consistent doubly-linked list with no cycles.
 *      - each entry's fce_data offset is valid and resolves to a sane, non-empty lu_seq_range.
 *
 * Returns 0 if the cache looks valid, or -EUCLEAN if any check fails.
 *
 * On failure, it should fall back to fld_cache_alloc_private_degraded  
 * The idea is that the MDT MUST NOT attempT to fix up or mutate the 
 * recovered cache in place; it should be treated
 * as read-only that can only be trusted if it fully passes
 * validation checks.
*/
static int fld_cxl_validate_recovered_cache(struct fld_cache *cache)
{
	struct fld_cache_entry *entry;
	struct lu_seq_range *range;
	size_t curr_off;
	size_t prev_off = 0;
	size_t tail_seen = 0;
	u64 prev_start = 0;
	bool have_prev = false;
	int walked = 0;
	int max_cache_entries;

	// check pointer and cache struct first
	if (!cache || !fid_cxl_ptr_is_cxl(cache)) {
		CERROR("[CXL_FLD]: recovered cache %p is not in CXL\n", cache);
		return -EUCLEAN;
	}

	// to do so, invalidate
	invalidate_region(cache, sizeof(*cache));
	if (cache->fci_magic != FLD_CACHE_MAGIC ||
	    cache->fci_version != FLD_CACHE_VERSION) {
		CERROR("[CXL_FLD]: invalid recovered cache header magic=0x%llx version=%u\n",
		       cache->fci_magic, cache->fci_version);
		return -EUCLEAN;
	}

	// sanity check the size/count before trusting them for the walk
	max_cache_entries = FLD_SERVER_CACHE_SIZE /
			    (int)sizeof(struct fld_cache_entry);
	if (cache->fci_cache_size <= 0 ||
	    cache->fci_cache_size > max_cache_entries) {
		CERROR("[CXL_FLD]: invalid recovered cache size %d (max=%d)\n",
		       cache->fci_cache_size, max_cache_entries);
		return -EUCLEAN;
	}
	if (cache->fci_cache_count < 0 ||
	    cache->fci_cache_count > cache->fci_cache_size) {
		CERROR("[CXL_FLD]: invalid recovered cache count %d (size=%d)\n",
		       cache->fci_cache_count, cache->fci_cache_size);
		return -EUCLEAN;
	}

	// check the head/tail offsets before trusting them for the walk
	if ((cache->fci_entries_head &&
	     !fid_cxl_offset_is_valid(cache->fci_entries_head)) ||
	    (cache->fci_entries_tail &&
	     !fid_cxl_offset_is_valid(cache->fci_entries_tail))) {
		CERROR("[CXL_FLD]: invalid recovered list head/tail offsets head=%zu tail=%zu\n",
		       cache->fci_entries_head, cache->fci_entries_tail);
		return -EUCLEAN;
	}
	if ((cache->fci_lru_head &&
	     !fid_cxl_offset_is_valid(cache->fci_lru_head)) ||
	    (cache->fci_lru_tail &&
	     !fid_cxl_offset_is_valid(cache->fci_lru_tail))) {
		CERROR("[CXL_FLD]: invalid recovered LRU head/tail offsets head=%zu tail=%zu\n",
		       cache->fci_lru_head, cache->fci_lru_tail);
		return -EUCLEAN;
	}

	// if empty
	if (!cache->fci_entries_head || !cache->fci_entries_tail) {
		if (cache->fci_entries_head || cache->fci_entries_tail ||
		    cache->fci_lru_head || cache->fci_lru_tail ||
		    cache->fci_cache_count != 0) {
			CERROR("[CXL_FLD]: inconsistent empty recovered list entries_head=%zu entries_tail=%zu lru_head=%zu lru_tail=%zu count=%d\n",
			       cache->fci_entries_head, cache->fci_entries_tail,
			       cache->fci_lru_head, cache->fci_lru_tail,
			       cache->fci_cache_count);
			return -EUCLEAN;
		}
		pr_info("[CXL_FLD]: recovered FLD cache validation passed: empty cache %p\n",
			cache);
		return 0;
	}

	// walk the entries and check the links and data
	curr_off = cache->fci_entries_head;
	while (curr_off) {
		if (!fid_cxl_offset_is_valid(curr_off)) {
			CERROR("[CXL_FLD]: invalid recovered entry offset %zu after %d entries\n",
			       curr_off, walked);
			return -EUCLEAN;
		}
		if (++walked > cache->fci_cache_size) {
			CERROR("[CXL_FLD]: recovered FLD cache cycle/overflow count=%d size=%d\n",
			       walked, cache->fci_cache_size);
			return -EUCLEAN;
		}

		entry = cxl_entry_get(curr_off);
		if (!entry) {
			CERROR("[CXL_FLD]: recovered entry offset %zu did not resolve\n",
			       curr_off);
			return -EUCLEAN;
		}
		if (entry->fce_prev != prev_off) {
			CERROR("[CXL_FLD]: recovered entry %zu has prev=%zu expected=%zu\n",
			       curr_off, entry->fce_prev, prev_off);
			return -EUCLEAN;
		}
		if (entry->fce_next == curr_off) {
			CERROR("[CXL_FLD]: recovered entry %zu self-loop\n", curr_off);
			return -EUCLEAN;
		}
		if (!entry->fce_data ||
		    !fid_cxl_offset_is_valid(entry->fce_data)) {
			CERROR("[CXL_FLD]: recovered entry %zu has invalid fce_data=%zu\n",
			       curr_off, entry->fce_data);
			return -EUCLEAN;
		}

		range = fce_data_get(entry);
		if (!fld_cxl_recovery_range_valid(range)) {
			if (range)
				CERROR("[CXL_FLD]: recovered entry %zu has corrupt range "DRANGE"\n",
				       curr_off, PRANGE(range));
			else
				CERROR("[CXL_FLD]: recovered entry %zu range pointer is invalid\n",
				       curr_off);
			return -EUCLEAN;
		}
		if (have_prev && prev_start > range->lsr_start) {
			CERROR("[CXL_FLD]: recovered FLD cache out-of-order range start prev=%#llx next="DRANGE"\n",
			       prev_start, PRANGE(range));
			return -EUCLEAN;
		}

		have_prev = true;
		prev_start = range->lsr_start;
		tail_seen = curr_off;
		prev_off = curr_off;
		curr_off = entry->fce_next;
	}

	// final consistency checks after the walk
	if (tail_seen != cache->fci_entries_tail) {
		CERROR("[CXL_FLD]: recovered FLD tail mismatch walked_tail=%zu header_tail=%zu\n",
		       tail_seen, cache->fci_entries_tail);
		return -EUCLEAN;
	}
	if (walked != cache->fci_cache_count) {
		CERROR("[CXL_FLD]: recovered FLD count mismatch walked=%d header_count=%d\n",
		       walked, cache->fci_cache_count);
		return -EUCLEAN;
	}

	pr_info("[CXL_FLD]: recovered FLD cache validation passed: cache=%p entries=%d\n",
		cache, walked);
	return 0;
}

/*
 * cxl_global_lock / cxl_global_unlock — FLD shared-metadata domain.
 *
 * Three-layer composition (TraCT Section 4.2):
 *
 *   Tier 1 (Patch 1): fld_cxl_global_gate — node-local DRAM spinlock.
 *           At most ONE local thread per node proceeds past this.
 *
 *   Tier 2 (Patch 2): fld_grant_acquire / fld_grant_release —
 *           CXL-resident request/grant ownership protocol with
 *           rotating-fairness handoff.  At most ONE node owns the FLD
 *           domain at a time, so the cluster-wide contender count on
 *           the inner CXL TAS is reduced from O(N·threads) to O(1).
 *
 *   Tier 3 (legacy): cxl_seq_lock — CXL TAS byte at header->seq_lock.
 *           Retained as a defense-in-depth correctness backstop while
 *           the request/grant protocol matures (also covers the case
 *           where the grant table failed to bootstrap or fld_node_id
 *           is mis-configured: the inner TAS still excludes peers).
 *
 * Acquire order: gate → grant → seq_lock.  Release order is the exact
 * reverse, so no nesting cycle exists with the outer
 * fld_cxl_cache_lock rwlock (see fld_internal.h for the global order).
 */
static inline void cxl_global_lock(struct cxl_alloc_header *header)
{
	/*
	 * Patch 5 — low-noise local-lock telemetry.  spin_trylock is a
	 * single atomic op on the uncontended path and only adds one
	 * extra atomic_long_inc; no printk is added in this hot path.
	 * On failure we count contention then fall back to spin_lock,
	 * so correctness and fairness are unchanged.
	 */
	if (!spin_trylock(&fld_cxl_global_gate)) {
		atomic_long_inc(&fld_gate_contended);
		spin_lock(&fld_cxl_global_gate);
	}
	atomic_long_inc(&fld_gate_acquire_total);
	fld_grant_acquire(header);
	if (header)
		cxl_seq_lock(header);
}

static inline void cxl_global_unlock(struct cxl_alloc_header *header)
{
	if (header)
		cxl_seq_unlock(header);
	fld_grant_release(header);
	spin_unlock(&fld_cxl_global_gate);
}

/*
 * fld_cxl_domain_lock / fld_cxl_domain_unlock — exported FLD-domain
 * ownership for callers outside fld.ko (currently the fid module's
 * super-sequence cursor advance, see fid_handler.c / fid_request.c).
 *
 * Rationale (docs/cxl-redesign/08, F1): the seq_ctrl_root lsr_start
 * cursor was advanced with a bare cross-host CAS, which the S6/S7
 * probe showed loses 28-50% of updates between hosts on this
 * non-coherent CXL part.  Cursor mutation must therefore happen under
 * the same gate -> grant -> TAS stack that protects every other FLD
 * shared-metadata mutation.
 *
 * Contract: the critical section must not sleep (the tier-1 gate is a
 * spinlock held for the whole window) and must keep to short, bounded
 * memory operations — the cross-node grant is held for its duration.
 */
void fld_cxl_domain_lock(void)
{
	cxl_global_lock(fld_cxl_header());
}
EXPORT_SYMBOL(fld_cxl_domain_lock);

void fld_cxl_domain_unlock(void)
{
	cxl_global_unlock(fld_cxl_header());
}
EXPORT_SYMBOL(fld_cxl_domain_unlock);

/* -----------------------------------------------------------------------
 * FLD entry pre-allocation pool
 *
 * g_fld_entry_pool pre-allocates fld_cache_entry objects from the
 * CXL/DRAM arena at module-init (fld_cache_init) time so that
 * fld_cache_entry_create() can serve requests in O(1) without
 * acquiring the global CXL allocator lock on the hot path.
 *
 * Capacity: FLD_ENTRY_POOL_CAP entries.  Sized to hold roughly twice
 * FLD_SERVER_CACHE_SIZE worth of entries so the pool rarely exhausts
 * during normal operation.  Exhaustion falls back to fid_cxl_alloc().
 *
 * The lu_seq_range associated with each entry is still allocated
 * separately; an inline-range optimization would require struct changes
 * and version bumps that are deferred to a later refactoring.
 * --------------------------------------------------------------------- */

#define FLD_ENTRY_POOL_CAP  4096	/* pre-allocated fld_cache_entry slots */

static struct fid_cxl_pool g_fld_entry_pool;
static bool g_fld_entry_pool_ready;

/*
 * fld_entry_pool_alloc - pop one fld_cache_entry from the pool.
 * Falls back to fid_cxl_alloc() if the pool is exhausted or not ready.
 */
static struct fld_cache_entry *fld_entry_pool_alloc(void)
{
	struct fld_cache_entry *e;

	if (g_fld_entry_pool_ready) {
		e = fid_cxl_pool_alloc(&g_fld_entry_pool);
		if (e)
			return e;
	}
	return fid_cxl_alloc(sizeof(struct fld_cache_entry));
}

/*
 * fld_entry_pool_free - return a fld_cache_entry to the pool (or free it).
 * Accepts entries allocated from either the pool or fid_cxl_alloc().
 */
static void fld_entry_pool_free(struct fld_cache_entry *e)
{
	if (!e)
		return;
	if (g_fld_entry_pool_ready)
		fid_cxl_pool_free(&g_fld_entry_pool, e);
	else
		fid_cxl_free(e, sizeof(*e));
}

/*
 * CXL FLD cache helpers
 * The cache is stored as offsets in CXL memory, never as kernel pointers.
 */
/*
 * FLD cache entry data access helpers
 *
 * When using CXL, fce_data stores an OFFSET (not a pointer).
 * These functions handle conversion transparently.
 */
/**
 * fce_data_get - Get fce_data as a valid pointer
 * @entry: The FLD cache entry
 *
 * Returns the fce_data offset converted to a valid kernel pointer.
 */
static inline struct lu_seq_range *fce_data_get(struct fld_cache_entry *entry)
{
	struct lu_seq_range *data;

	if (!entry || entry->fce_data == 0)
		return NULL;

	if (!fid_cxl_ptr_is_cxl(entry)) {
		pr_err("[CXL_FLD]: fce_data_get entry %p not in CXL\n", entry);
		return NULL;
	}

	data = (struct lu_seq_range *)cxl_off_to_ptr(entry->fce_data);
	if (data)
		invalidate_region(data, sizeof(*data));
	return data;
}

/**
 * fce_data_set - Set fce_data with proper offset/pointer conversion
 * @entry: The FLD cache entry
 * @data: Pointer to the lu_seq_range data
 *
 * Sets the fce_data field as an offset and flushes the entry.
 */
static inline void fce_data_set(struct fld_cache_entry *entry,
                                struct lu_seq_range *data)
{
	size_t offset;

	if (!entry || !data)
		return;

	if (!fid_cxl_ptr_is_cxl(entry)) {
		CERROR("[CXL_FLD]: fce_data_set entry %p not in CXL\n", entry);
		return;
	}

	if (!fid_cxl_ptr_is_cxl(data)) {
		CERROR("[CXL_FLD]: fce_data_set mismatch: data %p not in CXL\n", data);
		return;
	}

	offset = cxl_ptr_to_off(data);
	if (offset == 0) {
		CERROR("[CXL_FLD]: Failed to convert data pointer %p to CXL offset\n",
		       data);
		return;
	}
	entry->fce_data = offset;
	cxl_entry_flush(entry);
}

/**
 * fce_data_free - Free fce_data with proper offset-to-pointer conversion
 * @entry: The FLD cache entry whose data should be freed
 *
 * Frees the lu_seq_range data associated with an FLD cache entry.
 */
static inline void fce_data_free(struct fld_cache_entry *entry)
{
	struct lu_seq_range *data_ptr;

	if (!entry || entry->fce_data == 0)
		return;

	if (!fid_cxl_ptr_is_cxl(entry)) {
		pr_err("[CXL_FLD]: fce_data_free entry %p not in CXL\n", entry);
		return;
	}

	data_ptr = fce_data_get(entry);
	if (data_ptr) {
		/*
		 * Patch 7F — quarantine the lu_seq_range payload too while
		 * fld_cxl_quarantine_reuse=1.  Same hazard as the entry
		 * itself: a lock-free seqcount reader on a peer node may
		 * still hold a stale fce_data offset that resolves to this
		 * lu_seq_range; returning it to freelist[0] for immediate
		 * reuse causes torn reads on the payload.  Intentional
		 * leak; counted in fld_data_quarantined.
		 */
		if (READ_ONCE(fld_cxl_quarantine_reuse) &&
		    fid_cxl_ptr_is_cxl(data_ptr)) {
			atomic_long_inc(&fld_data_quarantined);
		} else {
			fid_cxl_free(data_ptr, sizeof(struct lu_seq_range));
		}
	}

	entry->fce_data = 0;
	cxl_entry_flush(entry);
}

/*
 * fld_data_release_or_quarantine - Patch 7F-B uniform release path for a
 * lu_seq_range payload that is being *replaced* via fce_data_atomic_update
 * (or any other publish-then-replace mutation on an entry's fce_data).
 *
 * Semantics:
 *
 * The @old_data pointer was previously visible to peer-node lock-free
 * seqcount readers through some entry's fce_data offset.  A reader that
 * snapshotted the pre-mutation even epoch may still be mid-dereference
 * on this exact payload.  Returning it to freelist[0] for immediate
 * reuse therefore has the same hazard as immediate reuse of a deleted
 * fld_cache_entry (which Patch 7F already quarantines via
 * fld_entry_quarantine_cxl).
 *
 * While fld_cxl_quarantine_reuse=1 (default), leak CXL-backed @old_data
 * — do NOT return it to freelist[0] — and account it in
 * fld_data_quarantined.  DRAM-backed payloads (vzalloc fallback domain)
 * are not visible across nodes and free normally.
 *
 * This wraps the seven LIVE-published payload free sites in
 * fld_fix_new_list / fld_cache_punch_hole / fld_cache_overlap_handle that
 * were previously calling fid_cxl_free(old_data, sizeof(*old_data))
 * directly, bypassing the Patch-7F quarantine introduced by fce_data_free.
 */
static inline void
fld_data_release_or_quarantine(struct lu_seq_range *old_data)
{
	if (!old_data)
		return;

	if (READ_ONCE(fld_cxl_quarantine_reuse) &&
	    fid_cxl_ptr_is_cxl(old_data)) {
		atomic_long_inc(&fld_data_quarantined);
		return;
	}

	fid_cxl_free(old_data, sizeof(*old_data));
}

/**
 * fce_data_atomic_update - Replace fce_data with a new CXL-resident range.
 * @entry: The FLD cache entry to update.
 * @new_data: Fully initialised + flushed lu_seq_range pointer in CXL.
 *
 * Returns the old lu_seq_range pointer so the caller can free it AFTER the
 * new offset has been published.
 *
 * Patch 7D — TraCT publish-ordering rule:
 *
 *   This helper is only ever called from FLD writer paths that already
 *   own the full FLD writer context (cxl_global_lock(header) composing
 *   the local DRAM gate, the §4.2 grant, and the cxl_seq_lock backstop),
 *   between fld_writer_enter() and fld_writer_exit().  Under that
 *   exclusivity the previous xchg() on a CXL-resident field is both
 *   unnecessary and TraCT-incorrect — CXL Type-3 must not rely on
 *   cross-host atomic RMWs for shared metadata.  The publish ordering
 *   now is:
 *
 *     1. caller has *already* memcpy'd into @new_data and called
 *        flush_region_and_sfence(new_data, sizeof(*new_data));
 *        (FP: the new payload is durable BEFORE we publish it).
 *     2. invalidate the entry cacheline so the old fce_data is read
 *        fresh from CXL (FP for the read of old_off).
 *     3. snapshot old offset via READ_ONCE so the caller-returned
 *        pointer reflects the value present BEFORE publication.
 *     4. WRITE_ONCE the new offset.  This is the publication point.
 *     5. flush_region_and_sfence the entry so any reader on another
 *        node observing the new offset will not see a stale
 *        cacheline still pointing at the old offset.
 *     6. Caller frees old_data ONLY AFTER step 5 returned, because
 *        any in-flight reader on another node may still hold a copy
 *        of the old offset until it observes our published flush.
 *
 * Do not change caller semantics: the returned pointer is exactly
 * what the caller would have obtained from xchg() — the lu_seq_range
 * that was reachable through entry->fce_data prior to this call.
 */
static inline struct lu_seq_range *fce_data_atomic_update(
    struct fld_cache_entry *entry,
    struct lu_seq_range *new_data)
{
	struct lu_seq_range *old_data_ptr;
	size_t new_offset;
	size_t old_offset;

	if (!entry || !new_data)
		return NULL;

	if (!fid_cxl_ptr_is_cxl(entry)) {
		pr_err("[CXL_FLD]: fce_data_atomic_update entry %p not in CXL\n", entry);
		return NULL;
	}

	if (!fid_cxl_ptr_is_cxl(new_data)) {
		pr_err("[CXL_FLD]: new_data %p not in CXL\n", new_data);
		return NULL;
	}

	new_offset = cxl_ptr_to_off(new_data);
	if (new_offset == 0) {
		pr_err("[CXL_FLD]: Failed to convert new_data %p to CXL offset\n",
		       new_data);
		return NULL;
	}

	/*
	 * Step 2: FP for the read side — read fce_data fresh, not from
	 * a possibly-stale local cacheline.
	 */
	invalidate_region(entry, sizeof(*entry));

	/*
	 * Step 3: snapshot the old offset to compute old_data_ptr.  The
	 * lu_seq_range payload itself does not need to be re-read; we
	 * only need its pointer to hand back to the caller for freeing.
	 */
	old_offset = READ_ONCE(entry->fce_data);
	old_data_ptr = (old_offset && fid_cxl_offset_is_valid(old_offset))
		? (struct lu_seq_range *)fid_cxl_offset_to_ptr(old_offset)
		: NULL;

	/*
	 * Step 4: publish the new offset.  No xchg / no CAS — TraCT XW
	 * holds: writer owns the FLD domain through cxl_global_lock and
	 * is bracketed by fld_writer_enter/exit.  WRITE_ONCE is the
	 * single visible publication store.
	 */
	WRITE_ONCE(entry->fce_data, new_offset);

	/*
	 * Step 5: flush+fence the entry cacheline so cross-node readers
	 * see the new offset (and not a torn write).
	 */
	flush_region_and_sfence(entry, sizeof(*entry));

	return old_data_ptr;
}

/**
 * This function initializes the FLD cache.
 * It first tries to recover an existing cache from CXL.
 * If not found, it allocates a new cache structure using CXL.
 * It then initializes the cache structure and registers it as the root.
 */
struct fld_cache *fld_cache_init(const char *name, int cache_size,
				 int cache_threshold, bool use_global_root)
{
	struct fld_cache *cache = NULL;
	struct cxl_alloc_header *header;
	int cxl_rc;
	int max_cache_entries;

	ENTRY;

	LASSERT(name != NULL);
	LASSERT(cache_threshold < cache_size);

	/* Initialize CXL allocator */
	cxl_rc = fid_cxl_ensure_pool();

	/*
	 * Regression guard: the FLD cache rwlock MUST live in per-node DRAM.
	 * If &fld_cxl_cache_lock ever resolves inside the CXL pool, cross-node
	 * rwlock bits are not coherent and recovery will silently hang.
	 */
	WARN_ONCE(fid_cxl_ptr_is_cxl(&fld_cxl_cache_lock),
		  "[CXL_FLD]: fld_cxl_cache_lock must live in DRAM, not CXL\n");

	if (cxl_rc != 0) {
		/*
		 * Level 3 fallback: neither CXL nor DRAM pool is available.
		 * Allocate the cache struct from kernel memory (OBD_ALLOC).
		 * The cache will be permanently empty – inserts silently fail,
		 * lookups always return -ENOENT – but the server can still
		 * mount and run using the persistent on-disk FLD index.
		 */
		pr_warn("[CXL_FLD]: No CXL/DRAM pool available for cache '%s', "
			"using OBD_ALLOC fallback (degraded in-memory cache)\n",
			name);
		OBD_ALLOC(cache, sizeof(*cache));
		if (!cache)
			RETURN(ERR_PTR(-ENOMEM));
		/* OBD_ALLOC zeroes memory; fci_magic == 0 intentionally marks
		 * this as a non-CXL cache (fld_cache_fini detects this). */
		/*
		 * NOTE: Do not rwlock_init() on the cache struct — the lock
		 * is a per-node DRAM object (fld_cxl_cache_lock) initialised
		 * statically by DEFINE_RWLOCK().
		 */
		strscpy(cache->fci_name, name, sizeof(cache->fci_name));
		cache->fci_cache_size = cache_size;
		cache->fci_threshold = cache_threshold;
		/*
		 * Patch 7F — mark this cache DRAM_PRIVATE so the entry
		 * create/free paths never try to use fid_cxl_alloc /
		 * fid_cxl_free.  The Level-3 cache is already private (the
		 * fci_magic == 0 sentinel below was an indirect mark); we
		 * additionally set FLD_CACHE_FLAG_DRAM_PRIVATE so callers
		 * can detect this explicitly without relying on the magic.
		 */
		cache->fci_flags |= FLD_CACHE_FLAG_DRAM_PRIVATE;
		g_fld_dram_private_mode = true;
		RETURN(cache);
	}

	/*
	 * Patch 7F — DRAM_PRIVATE plumbing for client-only nodes.
	 *
	 * If this node is using the CXL pool's vzalloc fallback (i.e.
	 * fid_cxl_is_shared_memory() == false) AND the caller asked for a
	 * private cache (use_global_root == false), then there is no
	 * cross-node CXL coherence to preserve and we can — and must —
	 * keep the per-entry allocations in node-local kernel DRAM.
	 *
	 * Without this, C3 (a client-only node with no real CXL DAX
	 * device) was observed logging repeated "[CXL_FID]: Allocating N
	 * bytes" / "[CXL_FLD]: Failed to allocate FLD cache entry" lines,
	 * because fld_cache_entry_create() unconditionally called
	 * fid_cxl_alloc().
	 *
	 * Server caches (use_global_root == true) and nodes that DO have
	 * shared CXL keep the original behaviour: the cache and its
	 * entries live in the shared CXL pool so cross-node recovery
	 * still works.
	 */
	if (!use_global_root && !fid_cxl_is_shared_memory()) {
		pr_info("[CXL_FLD]: Client cache %s - using DRAM_PRIVATE (no shared CXL device)\n",
			name);
		OBD_ALLOC(cache, sizeof(*cache));
		if (!cache)
			RETURN(ERR_PTR(-ENOMEM));
		cache->fci_magic = FLD_CACHE_MAGIC;
		cache->fci_version = FLD_CACHE_VERSION;
		cache->fci_flags = FLD_CACHE_FLAG_DRAM_PRIVATE;
		strscpy(cache->fci_name, name, sizeof(cache->fci_name));
		cache->fci_cache_size = cache_size;
		cache->fci_threshold = cache_threshold;
		g_fld_dram_private_mode = true;
		RETURN(cache);
	}

	/*
	 * Initialise the FLD entry pre-allocation pool on first call.
	 * This is intentionally done after fid_cxl_ensure_pool() so the
	 * pool objects come from the CXL/DRAM arena.
	 *
	 * The pool is a module-level singleton; init it only once.
	 */
	if (!g_fld_entry_pool_ready) {
		if (fid_cxl_pool_init(&g_fld_entry_pool,
				      sizeof(struct fld_cache_entry),
				      FLD_ENTRY_POOL_CAP) == 0)
			g_fld_entry_pool_ready = true;
	}

	/*
	 * TraCT §4.2 (Patch 2): bootstrap the per-domain request/grant
	 * table once per pool lifetime.  Safe to call repeatedly — only
	 * the CAS winner persists; losers free their copy.  Done here
	 * (cold path) so the hot path in cxl_global_lock can assume the
	 * table is either ready or permanently disabled (NULL grant_get).
	 */
	fld_grant_table_bootstrap(fld_cxl_header());

	/*
	 * TraCT §4.3 (Patch 4): bootstrap the CXL-resident seqcount object
	 * used by the lock-free reader fast path.  Same one-shot CAS-publish
	 * pattern as the grant table above.  If this fails the reader fast
	 * path is silently disabled and lookups always take the Patch-3
	 * locked path (still correct, just no fast-path optimisation).
	 */
	fld_seqcount_bootstrap(fld_cxl_header());

	/*
	 * CXL is available.
	 * Server caches (use_global_root=true): try to recover from the
	 * shared global root so multiple MDTs share a single FLD cache.
	 * Client caches (use_global_root=false): always allocate a private
	 * cache — clients don't need shared persistence.
	 */
	if (use_global_root) {
		pr_info("[CXL_FLD]: Server cache %s - attempting recovery from global root...\n", name);
		cache = (struct fld_cache *)fid_cxl_get_fld_cache();

		if (cache) {
			/* VALIDATE THE RECOVERED CACHE STRUCTURE */

			/* 1. Check cache is in valid CXL range */
			if (!fid_cxl_ptr_is_cxl(cache)) {
				pr_err("[CXL_FLD]: Recovered cache %p not in CXL range\n", cache);
				cache = NULL;
				atomic_long_inc(&fld_recovery_drained);
				goto allocate_new;
			}

			/* 2. Invalidate before reading to ensure cache coherence */
			invalidate_region(cache, sizeof(*cache));

			/* 3. Validate magic/version before trusting any fields */
			if (cache->fci_magic != FLD_CACHE_MAGIC ||
			    cache->fci_version != FLD_CACHE_VERSION) {
				pr_err("[CXL_FLD]: Invalid cache header (magic=0x%llx, version=%u)\n",
				       cache->fci_magic, cache->fci_version);
				pr_err("[CXL_FLD]: Cache layout mismatch, reinitializing (consider cxl_reset)\n");
				cache = NULL;
				atomic_long_inc(&fld_recovery_drained);
				goto allocate_new;
			}

			/* 4. Sanity check fields */
			max_cache_entries = FLD_SERVER_CACHE_SIZE /
					    (int)sizeof(struct fld_cache_entry);
			if (cache->fci_cache_size <= 0 ||
			    cache->fci_cache_size > max_cache_entries) {
				pr_err("[CXL_FLD]: Invalid cache_size %d, expected positive <= %d\n",
				       cache->fci_cache_size, max_cache_entries);
				cache = NULL;
				atomic_long_inc(&fld_recovery_drained);
				goto allocate_new;
			}

			if (cache->fci_cache_count < 0 ||
			    cache->fci_cache_count > cache->fci_cache_size) {
				pr_err("[CXL_FLD]: Invalid cache_count %d (size=%d)\n",
				       cache->fci_cache_count, cache->fci_cache_size);
				cache = NULL;
				atomic_long_inc(&fld_recovery_drained);
				goto allocate_new;
			}

			/* 5. Validate list head offsets */
			if (cache->fci_entries_head &&
			    !fid_cxl_offset_is_valid(cache->fci_entries_head)) {
				pr_err("[CXL_FLD]: Invalid entries head offset %zu\n",
				       cache->fci_entries_head);
				cache = NULL;
				atomic_long_inc(&fld_recovery_drained);
				goto allocate_new;
			}
			if (cache->fci_entries_tail &&
			    !fid_cxl_offset_is_valid(cache->fci_entries_tail)) {
				pr_err("[CXL_FLD]: Invalid entries tail offset %zu\n",
				       cache->fci_entries_tail);
				cache = NULL;
				atomic_long_inc(&fld_recovery_drained);
				goto allocate_new;
			}
			if (cache->fci_lru_head &&
			    !fid_cxl_offset_is_valid(cache->fci_lru_head)) {
				pr_err("[CXL_FLD]: Invalid LRU head offset %zu\n",
				       cache->fci_lru_head);
				cache = NULL;
				atomic_long_inc(&fld_recovery_drained);
				goto allocate_new;
			}
			if (cache->fci_lru_tail &&
			    !fid_cxl_offset_is_valid(cache->fci_lru_tail)) {
				pr_err("[CXL_FLD]: Invalid LRU tail offset %zu\n",
				       cache->fci_lru_tail);
				cache = NULL;
				atomic_long_inc(&fld_recovery_drained);
				goto allocate_new;
			}

			// we need to validate again
			// walk the recovered entry chain and verify link consistency, fce_data offset validity, range sanity, and sort order
			// before any code path 

			// I think this is what happened earlier in re-mount-time FLDB replay in fld_index_init())
			if (fld_cxl_validate_recovered_cache(cache) != 0) {
				atomic_long_inc(&fld_recovery_drained);
				cache = fld_cache_alloc_private_degraded(
						name, cache_size,
						cache_threshold,
						"recovered FLD cache failed deep validation");
				RETURN(cache);
			}
			// on failure, do not allocate new since
			// the global root is is already published

			// if this happened, corrupted cache will be used
			// try falling back to obd instead and do not touch
			// shared root

			/* All validation passed - recovered from CXL */
			printk(KERN_ALERT "[CXL_FLD]: Successfully recovered and validated FLD cache from CXL at %p\n", cache);
			pr_info("[CXL_FLD]: Recovered cache stats - magic: 0x%llx, version: %u, size: %d, count: %d\n",
				cache->fci_magic, cache->fci_version,
				cache->fci_cache_size, cache->fci_cache_count);
			/*
			 * Intentionally do NOT touch cache->fci_lock_unused_in_cxl.
			 * The active cache lock is per-node DRAM
			 * (fld_cxl_cache_lock, statically initialised).
			 * Re-initialising an rwlock that lives in CXL shared
			 * memory here would clobber lock state the creator
			 * node may currently be holding and caused the
			 * previously-observed post-FLD-insert recovery hang.
			 */
			RETURN(cache);
		}
	} else {
		pr_info("[CXL_FLD]: Client cache %s - allocating private CXL cache (no global root)\n", name);
	}

allocate_new:
	pr_info("[CXL_FLD]: Allocating new FLD cache in CXL for %s...\n", name);
	cache = (struct fld_cache *)fid_cxl_alloc(sizeof(struct fld_cache));
	if (cache)
		printk(KERN_ALERT "[CXL_FLD]: Allocated new FLD cache in CXL at %p\n", cache);

	if (!cache) {
		printk(KERN_ALERT "[CXL_FLD]: CXL allocation failed for FLD cache\n");
		RETURN(ERR_PTR(-ENOMEM));
	}

	/* Clear and initialize the cache structure */
	memset(cache, 0, sizeof(struct fld_cache));
	cache->fci_magic = FLD_CACHE_MAGIC;
	cache->fci_version = FLD_CACHE_VERSION;
	cache->fci_entries_head = 0;
	cache->fci_entries_tail = 0;
	cache->fci_lru_head = 0;
	cache->fci_lru_tail = 0;

	cache->fci_cache_count = 0;
	/*
	 * No rwlock_init here: the active cache lock is the per-node
	 * DRAM fld_cxl_cache_lock (statically initialised).  Leaving the
	 * layout-compat fci_lock_unused_in_cxl slot zeroed is correct.
	 */

	strscpy(cache->fci_name, name, sizeof(cache->fci_name));
	cache->fci_cache_size = cache_size;
	cache->fci_threshold = cache_threshold;
	memset(&cache->fci_stat, 0, sizeof(cache->fci_stat));

	/* Persist the new cache structure to CXL */
	cxl_cache_flush(cache);

	pr_info("[CXL_FLD]: FLD cache allocated at %p (%s), size %zu bytes\n",
		cache,
		use_global_root ? "CXL shared/server" : "CXL private/client",
		sizeof(struct fld_cache));
	CDEBUG(D_INFO, "%s: FLD cache - Size: %d, Threshold: %d\n",
	       cache->fci_name, cache_size, cache_threshold);

	/*
	 * Only server caches register as the global root in CXL.
	 * Client caches are private and never touch the global root.
	 */
	if (!use_global_root) {
		pr_info("[CXL_FLD]: Client cache %s - skipping global root registration\n", name);
		RETURN(cache);
	}

	/*
	 * Register cache as global root in CXL using a lock-free CAS on
	 * the header->fld_cache_root word (no cxl_seq_lock held).  The
	 * root is written at most once per pool lifetime; the loser of
	 * the race frees its newly-allocated cache and reads the winning
	 * pointer below.
	 */
	header = fld_cxl_header();
	if (!header) {
		pr_err("[CXL_FLD]: CXL header unavailable, cannot set cache root\n");
		fid_cxl_free(cache, sizeof(struct fld_cache));
		RETURN(ERR_PTR(-EIO));
	}

	{
		size_t my_off = cxl_ptr_to_off(cache);
		size_t zero = 0;

		invalidate_region(&header->fld_cache_root,
				  sizeof(header->fld_cache_root));
		if (__sync_bool_compare_and_swap(&header->fld_cache_root,
						 zero, my_off)) {
			pr_info("[CXL_FLD]: Registering cache as global root in CXL\n");
			flush_region_and_sfence(&header->fld_cache_root,
						sizeof(header->fld_cache_root));
			RETURN(cache);
		}
	}

	/* Another node already registered a cache root; use that instead. */
	pr_info("[CXL_FLD]: Cache root already set, discarding newly allocated cache\n");
	fid_cxl_free(cache, sizeof(struct fld_cache));
	cache = (struct fld_cache *)fid_cxl_get_fld_cache();
	if (!cache) {
		pr_err("[CXL_FLD]: Failed to recover cache after root was set\n");
		RETURN(ERR_PTR(-EIO));
	}
	if (!fid_cxl_ptr_is_cxl(cache)) {
		pr_err("[CXL_FLD]: Recovered cache %p not in CXL range\n", cache);
		RETURN(ERR_PTR(-EIO));
	}
	invalidate_region(cache, sizeof(*cache));
	if (cache->fci_magic != FLD_CACHE_MAGIC ||
	    cache->fci_version != FLD_CACHE_VERSION) {
		pr_err("[CXL_FLD]: Invalid cache header after root set (magic=0x%llx, version=%u)\n",
		       cache->fci_magic, cache->fci_version);
		RETURN(ERR_PTR(-EIO));
	}
	max_cache_entries = FLD_SERVER_CACHE_SIZE /
			    (int)sizeof(struct fld_cache_entry);
	if (cache->fci_cache_size <= 0 ||
	    cache->fci_cache_size > max_cache_entries) {
		pr_err("[CXL_FLD]: Invalid cache_size %d in recovered root (expected 1..%d)\n",
		       cache->fci_cache_size, max_cache_entries);
		RETURN(ERR_PTR(-EIO));
	}
	/* No rwlock_init on recovered CXL cache — see fci_lock_unused_in_cxl. */
	RETURN(cache);
}

/**
 * This function destroys the FLD cache.
 *
 * CXL/DRAM-pool caches are shared across MDT instances and persist for the
 * lifetime of the CXL/DRAM pool (i.e. until the kernel module is unloaded).
 * Calling fld_cache_flush() on them during teardown of one MDT is unsafe:
 *
 *  1. fld_cache_flush() sets fci_cache_size = 0 and persists that to CXL
 *     memory.  Any peer MDT that recovers the cache on a subsequent mount
 *     will fail the fci_cache_size validation and fall back to a fresh
 *     (empty) allocation, losing all persisted FLD entries.
 *
 *  2. fld_cache_shrink() inside fld_cache_flush() frees every cache entry
 *     back to the CXL/DRAM pool.  A peer MDT that is still mounted and
 *     holds a pointer to the same cache will suffer a use-after-free the
 *     next time it tries to traverse the (now-empty) entry list.
 *
 * For OBD_ALLOC (Level 3 fallback) caches the memory is not in any shared
 * pool, so flushing and freeing is correct as before.
 */
void fld_cache_fini(struct fld_cache *cache)
{
	LASSERT(cache != NULL);

	pr_info("[CXL_FID]: reached %s:%d\n", __func__, __LINE__);
	pr_info("[CXL_FLD]: Destroying FLD cache at %p\n", cache);

	if (fid_cxl_ptr_is_cxl(cache)) {
		/*
		 * CXL/DRAM-pool cache: do NOT flush or free entries.
		 * The cache and its entries live in the pool and will be
		 * recovered by the next mount via the global root pointer.
		 * The volatile rwlock is re-initialized in fld_cache_init()
		 * on recovery, so there is nothing else to do here.
		 */
		pr_info("[CXL_FLD]: CXL/DRAM cache at %p left intact for recovery\n",
			cache);
		/*
		 * Tear down the FLD entry pre-allocation pool.  The pool
		 * objects live in CXL/DRAM and remain valid across mounts, but
		 * the kernel-DRAM pool bookkeeping (pointer array, spinlock)
		 * must be released when the module unloads.
		 */
		if (g_fld_entry_pool_ready) {
			fid_cxl_pool_fini(&g_fld_entry_pool);
			g_fld_entry_pool_ready = false;
		}
		return;
	}

	/*
	 * OBD_ALLOC (Level 3) cache: private, non-persistent.
	 * Flush all entries and free the cache structure normally.
	 */
	fld_cache_flush(cache);
	OBD_FREE(cache, sizeof(*cache));
}

/*
 * Patch 7D — TraCT FP / publish-ordering audit (link insertion).
 *
 * The publication of @node into the sorted entries list is performed
 * in this exact order so that no reader, on any node, can observe a
 * partially-linked entry:
 *
 *   1. Read predecessor's fce_next AFTER invalidate (FP for the read).
 *   2. Set node->fce_prev = pos_off and node->fce_next = next_off.
 *   3. flush_region_and_sfence(node) — node is now durable with valid
 *      forward + backward link state BEFORE it is reachable.
 *   4. Publish from predecessor (or cache head) to @node.
 *      If pos != NULL: pos->fce_next = node_off, then flush pos.
 *      Else:           cache->fci_entries_head = node_off
 *                      (cache is flushed by caller).
 *   5. Patch the successor's back-link (next->fce_prev = node_off),
 *      then flush successor.  Or update cache->fci_entries_tail
 *      (flushed by caller).
 *
 * Caller (fld_cache_entry_add) issues the final cxl_cache_flush(cache)
 * INSIDE the writer epoch (fld_writer_enter/exit) so the seqcount even
 * publish strictly follows every metadata flush above.
 */
static void cxl_entries_insert_after(struct fld_cache *cache,
				     struct fld_cache_entry *pos,
				     struct fld_cache_entry *node)
{
	size_t node_off = cxl_ptr_to_off(node);
	size_t pos_off = pos ? cxl_ptr_to_off(pos) : 0;
	size_t next_off;

	if (node_off == 0)
		return;
	if (pos && !fid_cxl_ptr_is_cxl(pos)) {
		pr_err("[CXL_FLD]: insert_after pos %p not in CXL\n", pos);
		pos = NULL;
		pos_off = 0;
	}

	if (pos) {
		invalidate_region(pos, sizeof(*pos));
		next_off = pos->fce_next;
	} else {
		next_off = cache->fci_entries_head;
	}

	node->fce_prev = pos_off;
	node->fce_next = next_off;
	cxl_entry_flush(node);

	if (pos_off) {
		pos->fce_next = node_off;
		cxl_entry_flush(pos);
	} else {
		cache->fci_entries_head = node_off;
	}

	if (next_off) {
		struct fld_cache_entry *next = cxl_entry_get(next_off);
		if (next) {
			next->fce_prev = node_off;
			cxl_entry_flush(next);
		}
	} else {
		cache->fci_entries_tail = node_off;
	}
}

static void cxl_entries_unlink(struct fld_cache *cache,
			       struct fld_cache_entry *node)
{
	size_t prev_off = node->fce_prev;
	size_t next_off = node->fce_next;

	if (prev_off) {
		struct fld_cache_entry *prev = cxl_entry_get(prev_off);
		if (prev) {
			prev->fce_next = next_off;
			cxl_entry_flush(prev);
		}
	} else {
		cache->fci_entries_head = next_off;
	}

	if (next_off) {
		struct fld_cache_entry *next = cxl_entry_get(next_off);
		if (next) {
			next->fce_prev = prev_off;
			cxl_entry_flush(next);
		}
	} else {
		cache->fci_entries_tail = prev_off;
	}

	node->fce_prev = 0;
	node->fce_next = 0;
	cxl_entry_flush(node);
}

/*
 * Patch 7D — TraCT FP / publish-ordering audit (LRU insertion).
 *
 * Mirrors cxl_entries_insert_after().  Order:
 *
 *   1. Set node->fce_lru_prev = 0 and node->fce_lru_next = head_off.
 *   2. flush_region_and_sfence(node) — LRU link state is durable
 *      BEFORE @node becomes reachable through the LRU chain.
 *   3. Patch the old head's back-link (head->fce_lru_prev = node_off)
 *      then flush old head.  If there was no previous head, update
 *      cache->fci_lru_tail = node_off (cache is flushed by caller).
 *   4. Publish cache->fci_lru_head = node_off (cache flush is the
 *      caller's responsibility — fld_cache_entry_add issues it
 *      inside the writer epoch).
 *
 * Note: fld_cache_lookup() does not traverse the LRU chain, so the
 * primary visibility consumer is the eviction/shrink path, which is
 * also a writer and serialises on cxl_global_lock().
 */
static void cxl_lru_insert_head(struct fld_cache *cache,
				struct fld_cache_entry *node)
{
	size_t node_off = cxl_ptr_to_off(node);
	size_t head_off = cache->fci_lru_head;

	if (node_off == 0)
		return;
	if (!fid_cxl_ptr_is_cxl(node)) {
		pr_err("[CXL_FLD]: lru_insert_head node %p not in CXL\n", node);
		return;
	}

	node->fce_lru_prev = 0;
	node->fce_lru_next = head_off;
	cxl_entry_flush(node);

	if (head_off) {
		struct fld_cache_entry *head = cxl_entry_get(head_off);
		if (head) {
			head->fce_lru_prev = node_off;
			cxl_entry_flush(head);
		}
	} else {
		cache->fci_lru_tail = node_off;
	}
	cache->fci_lru_head = node_off;
}

static void cxl_lru_unlink(struct fld_cache *cache,
			   struct fld_cache_entry *node)
{
	size_t prev_off = node->fce_lru_prev;
	size_t next_off = node->fce_lru_next;

	if (prev_off) {
		struct fld_cache_entry *prev = cxl_entry_get(prev_off);
		if (prev) {
			prev->fce_lru_next = next_off;
			cxl_entry_flush(prev);
		}
	} else {
		cache->fci_lru_head = next_off;
	}

	if (next_off) {
		struct fld_cache_entry *next = cxl_entry_get(next_off);
		if (next) {
			next->fce_lru_prev = prev_off;
			cxl_entry_flush(next);
		}
	} else {
		cache->fci_lru_tail = prev_off;
	}

	node->fce_lru_prev = 0;
	node->fce_lru_next = 0;
	cxl_entry_flush(node);
}

/**
 * This function deletes a given node from the list.
 *
 * Patch 3 — Critical section boundary:
 *
 *   PRE-CRITICAL (no shared lock):
 *     - NULL / CXL-range sanity checks
 *
 *   CRITICAL (shared ownership window — only link mutations remain):
 *     - invalidate_region(cache, ...)
 *     - cxl_entries_unlink() / cxl_lru_unlink()
 *     - cache->fci_cache_count--
 *     - cxl_cache_flush(cache)
 *
 *   POST-CRITICAL (no shared lock):
 *     - pr_info trace
 *     - fce_data_free()           [payload alloc/free is local]
 *     - fld_entry_pool_free()     [pool return is local]
 */
/*
 * [cxl-direct F3] Core of the entry delete: unlink + count-- + flush.
 *
 * Caller MUST own the FLD domain (cxl_global_lock) AND be inside an
 * open seqcount writer bracket (fld_writer_enter .. fld_writer_exit).
 * Callers: the single-hold insert/replace path (shrink / fixup /
 * overlap handling) and __fld_cache_delete_locked — every chain
 * unlink in the module goes through this one function.
 *
 * The payload/pool frees at the end are node-local, non-sleeping
 * operations (entry pool + CXL arena free-lists use their own
 * spinlocks), so they are safe under the held tier-1 gate.
 */
static void fld_cache_entry_delete_locked(struct fld_cache *cache,
					  struct fld_cache_entry *node)
{
	if (!cache || !node) {
		CDEBUG(D_ERROR,
		       "[CXL_FLD]: entry_delete_locked NULL cache or node\n");
		return;
	}
	if (!fid_cxl_ptr_is_cxl(node)) {
		CDEBUG(D_ERROR,
		       "[CXL_FLD]: entry_delete_locked node %p not in CXL\n",
		       node);
		return;
	}

	invalidate_region(cache, sizeof(*cache));
	cxl_entries_unlink(cache, node);
	cxl_lru_unlink(cache, node);
	cache->fci_cache_count--;
	cxl_cache_flush(cache);

	/*
	 * Post-unlink lifetime handling: payload free + the Patch 7F
	 * quarantine gate.  Lock-free seqcount readers on other nodes can
	 * still hold a stale curr_off snapshot pointing at this entry, so
	 * while fld_cxl_quarantine_reuse=1 (default) the entry is
	 * quarantined, NOT returned to the pool.  All of this is
	 * node-local and non-sleeping, so it is safe under the caller's
	 * domain hold.
	 */
	if (node->fce_data)
		fce_data_free(node);
	if (fid_cxl_ptr_is_cxl(node)) {
		(void)fld_entry_validate_for_free(node, true);
		if (fld_cxl_quarantine_reuse) {
			fld_entry_quarantine_cxl(node);
			return;
		}
	} else {
		(void)fld_entry_validate_for_free(node, false);
	}
	fld_entry_pool_free(node);
}

/*
 * [cxl-direct review round 3] The former self-locking
 * fld_cache_entry_delete wrapper was removed: after the D1 fix made
 * fld_cache_delete_nolock self-lock and call the _locked core
 * directly, the wrapper had zero callers, and an unused static
 * function fails -Werror builds.  A future standalone single-entry
 * delete should follow the fld_cache_delete_nolock pattern below:
 * cxl_global_lock + fld_writer_enter + fld_cache_entry_delete_locked
 * + fld_writer_exit + cxl_global_unlock.
 */

/**
 * This function fixes the list by checking new entry with NEXT entry in order.
 *
 * [cxl-direct F3] Contract change: the caller MUST own the FLD domain
 * (cxl_global_lock) and be inside an open seqcount writer bracket.
 * Every remaining call site (fld_cache_insert_nolock, the overlap
 * handler, fld_cache_entry_add) satisfies this — the whole logical
 * insert now runs under ONE hold, so a peer node can no longer
 * interleave between the splice and this invariant-restoring fixup
 * (the Apr 23 2026 LASSERT panic scenario).  All chain mutations go
 * through fld_cache_entry_delete_locked / fce_data_atomic_update,
 * which are domain-held primitives.
 */
static void fld_fix_new_list(struct fld_cache *cache)
{
	struct fld_cache_entry *f_curr;
	struct fld_cache_entry *f_next;
	struct lu_seq_range *c_range;
	struct lu_seq_range *n_range;
	size_t curr_off;
	size_t next_off;

	ENTRY;

	if (!cache) {
		CDEBUG(D_ERROR,
		       "[CXL_FLD]: fld_fix_new_list called with NULL cache\n");
		EXIT;
		return;
	}

restart_fixup:
	curr_off = cache->fci_entries_head;
	while (curr_off) {
		f_curr = cxl_entry_get(curr_off);
		if (!f_curr)
			break;
		next_off = f_curr->fce_next;

		/* Get current range (helper handles invalidation in CXL mode) */
		c_range = fce_data_get(f_curr);
		if (!c_range) {
			CDEBUG(D_ERROR,
			       "[CXL_FLD]: Failed to get fce_data from current entry\n");
			curr_off = next_off;
			continue;
		}

		if (unlikely(!lu_seq_range_is_sane(c_range)))
			atomic_long_inc(&fld_fixup_sanity_trips);
		LASSERT(lu_seq_range_is_sane(c_range));

		/* if we are at the last range, break */
		if (next_off == 0)
			break;

		f_next = cxl_entry_get(next_off);
		if (!f_next) {
			curr_off = next_off;
			continue;
		}

		/* Get next range (helper handles invalidation in CXL mode) */
		n_range = fce_data_get(f_next);
		if (!n_range) {
			CDEBUG(D_ERROR,
			       "[CXL_FLD]: Failed to get fce_data from next entry\n");
			curr_off = next_off;
			continue;
		}

		if (c_range->lsr_flags != n_range->lsr_flags) {
			curr_off = next_off;
			continue;
		}

		if (unlikely(c_range->lsr_start > n_range->lsr_start))
			atomic_long_inc(&fld_fixup_sanity_trips);
		LASSERTF(c_range->lsr_start <= n_range->lsr_start,
			 "cur lsr_start "DRANGE" next lsr_start "DRANGE"\n",
			 PRANGE(c_range), PRANGE(n_range));

		/* check merge possibility with next range */
		if (c_range->lsr_end == n_range->lsr_start) {
			struct lu_seq_range new_val;
			struct lu_seq_range *new_slot;

			if (c_range->lsr_index != n_range->lsr_index) {
				curr_off = next_off;
				continue;
			}

			/* Update n_range->lsr_start atomically */
			new_val = *n_range;
			new_val.lsr_start = c_range->lsr_start;

			/* Allocate new slot for update */
			new_slot = fid_cxl_alloc(sizeof(struct lu_seq_range));
			if (new_slot) {
				struct lu_seq_range *old_data;

				*new_slot = new_val;
				flush_region_and_sfence(new_slot, sizeof(*new_slot));

				/* Atomic swap using helper (handles offset conversion) */
				old_data = fce_data_atomic_update(f_next, new_slot);

				/* Free old data (already converted to pointer by helper) */
				fld_data_release_or_quarantine(old_data);
			}

			atomic_long_inc(&fld_fixup_merges);
			atomic_long_inc(&fld_fixup_deletes);
			atomic_long_inc(&fld_fixup_restarts);
			fld_cache_entry_delete_locked(cache, f_curr);
			goto restart_fixup;
		}

		/* check if current range overlaps with next range. */
		if (n_range->lsr_start < c_range->lsr_end) {
			struct lu_seq_range new_val = *n_range;
			int updated = 0;

			if (c_range->lsr_index == n_range->lsr_index) {
				new_val.lsr_start = c_range->lsr_start;
				new_val.lsr_end = max(c_range->lsr_end,
						       n_range->lsr_end);
				updated = 1;
				atomic_long_inc(&fld_fixup_deletes);
				fld_cache_entry_delete_locked(cache, f_curr);
			} else {
				if (n_range->lsr_end <= c_range->lsr_end) {
					new_val = *c_range;
					updated = 1;
					atomic_long_inc(&fld_fixup_deletes);
					fld_cache_entry_delete_locked(cache,
								      f_curr);
				} else {
					new_val.lsr_start = c_range->lsr_end;
					updated = 1;
				}
			}

			if (updated) {
				struct lu_seq_range *new_slot = fid_cxl_alloc(sizeof(struct lu_seq_range));
				if (new_slot) {
					struct lu_seq_range *old_data;

					*new_slot = new_val;
					flush_region_and_sfence(new_slot, sizeof(*new_slot));

					/* Atomic swap using helper (handles offset conversion) */
					old_data = fce_data_atomic_update(f_next, new_slot);

					/* Free old data (already converted to pointer by helper) */
					fld_data_release_or_quarantine(old_data);
				}
				atomic_long_inc(&fld_fixup_overlap_rewrites);
			}

			/* we could have overlap over next range too. better restart. */
			atomic_long_inc(&fld_fixup_restarts);
			goto restart_fixup;
		}

		/* kill duplicates */
		if (c_range->lsr_start == n_range->lsr_start &&
		    c_range->lsr_end == n_range->lsr_end) {
			atomic_long_inc(&fld_fixup_deletes);
			atomic_long_inc(&fld_fixup_restarts);
			fld_cache_entry_delete_locked(cache, f_curr);
			goto restart_fixup;
		}

		curr_off = next_off;
	}

	EXIT;
}

/**
 * This function adds a new entry to the FLD cache.
 * It updates the cache and fixes the list.
 * Now the structure being updated is in CXL memory.
 *
 * Patch 3 — Critical section boundary:
 *
 *   BEFORE (Patch 2):
 *     cxl_global_lock()
 *       invalidate_region(cache, ...)
 *       cxl_ptr_to_off(f_new) == 0 check          [pure-local validation]
 *       pr_err / pr_info diagnostics              [pure-local]
 *       cxl_entries_insert_after()                [shared publication]
 *       cxl_lru_insert_head()                     [shared publication]
 *       cache->fci_cache_count++                  [shared mutation]
 *       cxl_cache_flush(cache)                    [persistence fence]
 *     cxl_global_unlock()
 *     fld_fix_new_list()                          [held DRAM rwlock only]
 *
 *   AFTER (Patch 3):
 *     # PRE-CRITICAL (no shared lock):
 *     - pr_info diagnostics
 *     - cxl_ptr_to_off(f_new) == 0 sanity check
 *
 *     cxl_global_lock()
 *     # CRITICAL (shared ownership window — only chain-link + version
 *     # mutations + persistence fence remain here):
 *       invalidate_region(cache, ...)
 *       cxl_entries_insert_after()                [link mutation]
 *       cxl_lru_insert_head()                     [link mutation]
 *       cache->fci_cache_count++                  [version/count mutation]
 *       cxl_cache_flush(cache)                    [persistence fence]
 *     cxl_global_unlock()
 *
 *     # POST-CRITICAL (no shared lock):
 *     - fld_fix_new_list()                        [unchanged]
 */
/*
 * [cxl-direct F3] Core of the entry add: splice + LRU + count++ + flush.
 *
 * Caller MUST own the FLD domain (cxl_global_lock) AND be inside an
 * open seqcount writer bracket.  Does NOT run the range-merge fixup —
 * the single-hold insert path runs fld_fix_new_list() once, at the end
 * of the whole logical insert, under the same hold.
 */
static void __fld_cache_entry_add_locked(struct fld_cache *cache,
					 struct fld_cache_entry *f_new,
					 struct fld_cache_entry *pos)
{
	/*
	 * Reject a node that does not live in the CXL/DRAM pool — a
	 * pure-local check on the caller-supplied pointer.
	 */
	if (cxl_ptr_to_off(f_new) == 0) {
		CDEBUG(D_ERROR,
		       "[CXL_FLD]: Failed to convert entry %p to CXL offset\n",
		       f_new);
		return;
	}

	invalidate_region(cache, sizeof(*cache));

	/* Insert into sorted entries list (after pos, or at head if pos is NULL) */
	cxl_entries_insert_after(cache, pos, f_new);

	/* Insert into LRU list at head */
	cxl_lru_insert_head(cache, f_new);

	cache->fci_cache_count++;
	cxl_cache_flush(cache);
}

/*
 * [cxl-direct review fix] The former self-locking fld_cache_entry_add
 * wrapper was deleted: after the F3 single-hold refactor it had zero
 * callers (insert_nolock / punch_hole / overlap_handle all use
 * __fld_cache_entry_add_locked under the caller's hold), and an
 * uncalled lock-taking primitive is latent drift risk.  A future
 * standalone-add caller should follow the fld_cache_entry_delete
 * wrapper pattern: lock + writer bracket + the _locked core + fixup.
 */

/**
 * Check if cache needs to be shrunk. If so - do it.
 * Remove one entry in list and so on until cache is shrunk enough.
 *
 * [cxl-direct F3] Contract change: the caller MUST own the FLD domain
 * (cxl_global_lock) and be inside an open seqcount writer bracket.
 * Call sites: fld_cache_insert_nolock (single-hold insert) and
 * fld_cache_flush (which now takes the domain itself).
 */
static int fld_cache_shrink(struct fld_cache *cache)
{
	int num = 0;

	ENTRY;

	LASSERT(cache != NULL);

	CDEBUG(D_INFO, "[CXL_FLD]: Shrinking FLD cache at %p\n", cache);
	invalidate_region(cache, sizeof(*cache));

	if (cache->fci_cache_count < cache->fci_cache_size)
		RETURN(0);

	while (cache->fci_cache_count + cache->fci_threshold >
	       cache->fci_cache_size &&
	       cache->fci_lru_tail != 0) {
		struct fld_cache_entry *flde = cxl_entry_get(cache->fci_lru_tail);
		if (!flde) {
			cache->fci_lru_tail = 0;
			break;
		}

		/*
		 * [cxl-direct review fix] delete_locked early-returns
		 * (no unlink, no count--) for a non-CXL/corrupt node;
		 * without forward progress this loop would spin forever —
		 * and it now runs under the held gate with an ODD seqcount
		 * epoch, which would wedge every reader cluster-wide.
		 * Abort the shrink instead and make it countable.
		 */
		if (unlikely(!fid_cxl_ptr_is_cxl(flde))) {
			atomic_long_inc(&fld_shrink_aborts);
			CDEBUG(D_ERROR,
			       "[CXL_FLD]: shrink abort: LRU tail %p not in CXL\n",
			       flde);
			break;
		}

		fld_cache_entry_delete_locked(cache, flde);
		num++;
	}

	RETURN(0);
}

/**
 * This function flushes the FLD cache.
 * It sets the cache size to 0 and shrinks the cache.
 * Now the structure being updated is in CXL memory.
 *
 * [cxl-direct F3] fld_cache_shrink now assumes the FLD domain is held,
 * so this wrapper takes it (and the writer bracket) around the whole
 * size-reset + shrink sequence — previously each individual delete
 * re-acquired the domain.
 */
void fld_cache_flush(struct fld_cache *cache)
{
	struct cxl_alloc_header *header = fld_cxl_header();

	ENTRY;

	pr_info("[CXL_FLD]: Flushing FLD cache at %p\n", cache);

	write_lock(fld_cache_lockptr(cache));
	cxl_global_lock(header);
	{
		struct fld_seqcount *sc = fld_seqcount_get(header);

		fld_writer_enter(sc);
		cache->fci_cache_size = 0; // set cache size to 0
		fld_cache_shrink(cache); // shrink the cache
		cxl_cache_flush(cache);
		fld_writer_exit(sc);
	}
	cxl_global_unlock(header);
	write_unlock(fld_cache_lockptr(cache));

	EXIT;
}

/**
 * This function punches a hole in the FLD cache.
 * It divides the existing range and adds a new entry accordingly.
 * Now the structure being updated is in CXL memory.
 * In terms of our data structure, it is like adding a new entry to the cache.
 */

static void fld_cache_punch_hole(struct fld_cache *cache,
				 struct fld_cache_entry *f_curr,
				 struct fld_cache_entry *f_new)
{
	const struct lu_seq_range *range = fce_data_get(f_new);
	u64 new_start;
	u64 new_end;
	struct lu_seq_range *f_curr_data;
	struct fld_cache_entry *fldt;
	struct lu_seq_range *fldt_data;
	struct lu_seq_range *f_new_data;
	struct lu_seq_range *curr_new_data;

	ENTRY;

	/* [cxl-direct F3] runs under the caller's held domain — CDEBUG only */
	if (!range) {
		CDEBUG(D_ERROR,
		       "[CXL_FLD]: Failed to get range data from f_new\n");
		EXIT;
		return;
	}

	new_start = range->lsr_start;
	new_end  = range->lsr_end;

	f_curr_data = fce_data_get(f_curr);
	if (!f_curr_data) {
		CDEBUG(D_ERROR,
		       "[CXL_FLD]: Failed to get range data from f_curr\n");
		EXIT;
		return;
	}

	CDEBUG(D_INFO, "[CXL_FLD]: Punching hole in FLD cache at %p\n", cache);

	/* Allocate cache entry using pool or CXL fallback */
	fldt = fld_entry_pool_alloc();
	if (!fldt) {
		/*
		 * Allocation of the tail-half entry failed: clean up f_new
		 * (the pre-allocated head-half) and abort the punch operation.
		 */
		f_new_data = fce_data_get(f_new);
		if (f_new_data)
			fid_cxl_free(f_new_data, sizeof(struct lu_seq_range));
		fld_entry_pool_free(f_new);
		EXIT;
		return;
	}
	memset(fldt, 0, sizeof(*fldt));
	/* Allocate cache entry data using CXL */
	fldt_data = (struct lu_seq_range *)fid_cxl_alloc(sizeof(struct lu_seq_range));
	if (!fldt_data) {
		/* Release fldt entry and f_new (the head-half entry) */
		fld_entry_pool_free(fldt);
		f_new_data = fce_data_get(f_new);
		if (f_new_data)
			fid_cxl_free(f_new_data, sizeof(struct lu_seq_range));
		fld_entry_pool_free(f_new);
		EXIT;
		return;
	}

	/*
	 * Patch 7D — FP: initialise the lu_seq_range payload and flush
	 * it BEFORE publishing it through fldt->fce_data.  Previously
	 * fce_data_set() ran on uninitialised payload bytes, then the
	 * payload was filled and flushed.  fldt was not yet linked into
	 * the chain so no reader could observe the gap, but the
	 * per-step invariant is now strict-FP correct.
	 */
	fldt_data->lsr_start = new_end;
	fldt_data->lsr_end = f_curr_data->lsr_end;
	fldt_data->lsr_index = f_curr_data->lsr_index;
	fldt_data->lsr_flags = f_curr_data->lsr_flags;
	flush_region_and_sfence(fldt_data, sizeof(*fldt_data));

	/*
	 * Now publish the (fully initialised + durable) payload into
	 * fldt via fce_data_set, which flushes the entry cacheline.
	 * fldt is still NOT linked into the chain at this point; it is
	 * linked by fld_cache_entry_add(cache, fldt, f_new) below.
	 */
	fce_data_set(fldt, fldt_data);

	/* f_curr update - Atomic */
	curr_new_data = fid_cxl_alloc(sizeof(struct lu_seq_range));
	if (curr_new_data) {
		struct lu_seq_range *old_data;

		*curr_new_data = *f_curr_data;
		curr_new_data->lsr_end = new_start;
		flush_region_and_sfence(curr_new_data, sizeof(*curr_new_data));

		/* Atomic swap using helper (handles offset conversion) */
		old_data = fce_data_atomic_update(f_curr, curr_new_data);

		/* Free old data (already converted to pointer by helper) */
		fld_data_release_or_quarantine(old_data);
	}

	/*
	 * add these two entries to list
	 *
	 * [cxl-direct F3] punch_hole runs inside the single-hold insert
	 * (fld_cache_insert_nolock owns the domain + writer bracket), so
	 * use the domain-held splice core; the range-merge fixup runs once
	 * at the end of the whole insert.
	 */
	__fld_cache_entry_add_locked(cache, f_new, f_curr);
	__fld_cache_entry_add_locked(cache, fldt, f_new);

	CDEBUG(D_INFO, "[CXL_FLD]: Added new entry to FLD cache at %p\n",
	       f_new);

	EXIT;
}

/**
 * handle range overlap in fld cache.
 *
 * [cxl-direct F3] Contract: caller (fld_cache_insert_nolock) owns the
 * FLD domain and an open writer bracket for the WHOLE logical insert.
 * All splices below use the domain-held core; the range-merge fixup is
 * no longer triggered from inside this function — the caller runs
 * fld_fix_new_list() exactly once after the overlap handling, under
 * the same hold, which covers every case (the fixup is a global
 * invariant-restoring pass with its own restart loop).
 */
static void fld_cache_overlap_handle(struct fld_cache *cache,
				struct fld_cache_entry *f_curr,
				struct fld_cache_entry *f_new)
{
	const struct lu_seq_range *range;
	struct lu_seq_range *curr_data;
	struct lu_seq_range *new_slot;
	u64 new_start;
	u64 new_end;
	u32 mdt;

	// Get the range of the new entry
	range = fce_data_get(f_new);
	if (!range) {
		CDEBUG(D_ERROR,
		       "[CXL_FLD]: Failed to get fce_data from f_new\n");
		return;
	}

	/* Ensure cache coherence if in CXL mode */
	if (fid_cxl_ptr_is_cxl(range)) {
		invalidate_region((void *)range, sizeof(*range));
	}

	new_start = range->lsr_start;
	new_end = range->lsr_end;
	mdt = range->lsr_index;

	// Get the range of the current entry
	curr_data = fce_data_get(f_curr);
	if (!curr_data) {
		CDEBUG(D_ERROR,
		       "[CXL_FLD]: Failed to get fce_data from f_curr\n");
		return;
	}

	/* Ensure cache coherence if in CXL mode */
	if (fid_cxl_ptr_is_cxl(curr_data)) {
		invalidate_region(curr_data, sizeof(*curr_data));
	}

	CDEBUG(D_INFO, "[CXL_FLD]: Handling overlap in FLD cache at %p\n",
	       cache);

	/* this is overlap case, these case are checking overlapping with
	 * prev range only. fixup will handle overlaping with next range.
	 */

	if (curr_data->lsr_index == mdt) {
		/* allocate new slot for the current entry into CXL memory */
		new_slot = fid_cxl_alloc(sizeof(struct lu_seq_range));

		if (new_slot) {
			struct lu_seq_range *old_data;

			*new_slot = *curr_data; // copy the current data into the new slot
			new_slot->lsr_start = min(curr_data->lsr_start, new_start); // update the start of the new slot
			new_slot->lsr_end = max(curr_data->lsr_end, new_end); // update the end of the new slot
			flush_region_and_sfence(new_slot, sizeof(*new_slot)); // flush the new slot to CXL memory

			/* Atomic swap using helper (handles offset conversion) */
			old_data = fce_data_atomic_update(f_curr, new_slot);

			/* Free old data (already converted to pointer by helper) */
			fld_data_release_or_quarantine(old_data);
		}

		/* Free the new entry using proper helper (handles offset-to-pointer conversion) */
		fce_data_free(f_new);
		fld_entry_pool_free(f_new);
		/* [cxl-direct F3] fixup runs once in the caller, same hold */
	// so, if the new entry is not in the same MDT as the current entry, we need to add it to the list
	// we need to free the new entry and the current entry
	} else if (new_start <= curr_data->lsr_start &&
			curr_data->lsr_end <= new_end) {
		/* case 1: new range completely overshadowed existing range.
		 *         e.g. whole range migrated. update fld cache entry
		 */

		new_slot = fid_cxl_alloc(sizeof(struct lu_seq_range));
		if (new_slot) {
			struct lu_seq_range *old_data;

			*new_slot = *range;
			flush_region_and_sfence(new_slot, sizeof(*new_slot));

			/* Atomic swap using helper (handles offset conversion) */
			old_data = fce_data_atomic_update(f_curr, new_slot);

			/* Free old data (already converted to pointer by helper) */
			fld_data_release_or_quarantine(old_data);
		}

		/* Free the new entry using proper helper (handles offset-to-pointer conversion) */
		fce_data_free(f_new);
		fld_entry_pool_free(f_new);
		/* [cxl-direct F3] fixup runs once in the caller, same hold */
	// in this other case, we punch a new hole since it fits
	} else if (curr_data->lsr_start < new_start &&
			new_end < curr_data->lsr_end) {
		/* case 2: new range fit within existing range.
		 *
		 * fld_cache_punch_hole() takes ownership of f_new: on success it
		 * links f_new into the cache list; on allocation failure it frees
		 * f_new itself before returning.  Either way the caller must NOT
		 * touch f_new after this call.
		 */
		fld_cache_punch_hole(cache, f_curr, f_new);
		/* [cxl-direct F3] fixup runs once in the caller, same hold */
	// in this case, it overlaps with the current entry
	// we need to free the new entry and the current entry
	} else  if (new_end <= curr_data->lsr_end) {
		/* case 3: overlap:
		 *         [new_start [c_start  new_end)  c_end)
		 */

		LASSERT(new_start <= curr_data->lsr_start);

		// first, we create a new slot for the current entry
		new_slot = fid_cxl_alloc(sizeof(struct lu_seq_range));
		if (new_slot) {
			struct lu_seq_range *old_data;

			*new_slot = *curr_data; // copy the current data into the new slot
			new_slot->lsr_start = new_end; // update the start of the new slot
			flush_region_and_sfence(new_slot, sizeof(*new_slot)); // flush the new slot to CXL memory

			/* Atomic swap using helper (handles offset conversion) */
			old_data = fce_data_atomic_update(f_curr, new_slot);

			/* Free old data (already converted to pointer by helper) */
			fld_data_release_or_quarantine(old_data);
		}

		{
			struct fld_cache_entry *prev = cxl_entry_get(f_curr->fce_prev);
			/* [cxl-direct F3] domain-held splice; fixup in caller */
			__fld_cache_entry_add_locked(cache, f_new, prev); // add after previous (or head if NULL)
		}
	// in case 4, it overlaps so we need to create a new slot for the current entry
	} else if (curr_data->lsr_start <= new_start) {
		/* case 4: overlap:
		 *         [c_start [new_start c_end) new_end)
		 */

		LASSERT(curr_data->lsr_end <= new_end);

		// first, we create a new slot for the current entry
		new_slot = fid_cxl_alloc(sizeof(struct lu_seq_range));
		if (new_slot) {
			struct lu_seq_range *old_data;

			*new_slot = *curr_data; // copy the current data into the new slot
			new_slot->lsr_end = new_start; // update the end of the new slot
			flush_region_and_sfence(new_slot, sizeof(*new_slot)); // flush the new slot to CXL memory

			/* Atomic swap using helper (handles offset conversion) */
			old_data = fce_data_atomic_update(f_curr, new_slot);

			/* Free old data (already converted to pointer by helper) */
			fld_data_release_or_quarantine(old_data);
		}

		/* [cxl-direct F3] domain-held splice; fixup in caller */
		__fld_cache_entry_add_locked(cache, f_new, f_curr);
	} else
		CERROR("NEW range ="DRANGE" curr = "DRANGE"\n",
		       PRANGE(range), PRANGE(curr_data));
}

/**
 * Create a new FLD cache entry.
 *
 * This function allocates a new FLD cache entry and its associated data
 * using CXL memory. It initializes the data with the provided range and
 * returns a pointer to the new entry.
 *
 * @param range The range to be stored in the new entry
 *
 * @return A pointer to the new FLD cache entry, or an error pointer if
 *         allocation fails
 */
struct fld_cache_entry
*fld_cache_entry_create(const struct lu_seq_range *range)
{
	struct fld_cache_entry *f_new;
	struct lu_seq_range *data;

	LASSERT(lu_seq_range_is_sane(range));

	/*
	 * Patch 7F — DRAM_PRIVATE accounting.
	 *
	 * On a client-only / OST-only node without a real CXL DAX device,
	 * g_fld_dram_private_mode is set at fld_cache_init() time.  In
	 * that mode the FLD cache structure itself lives in node-local
	 * DRAM (OBD_ALLOC), and the per-entry CXL allocator merely
	 * routes through the vzalloc fallback — there is no actual shared
	 * memory.  Per the patch spec, such nodes "must not use CXL
	 * allocation for private FLD cache entries", so each call from a
	 * DRAM_PRIVATE node into the CXL entry allocator is counted as a
	 * "C3 private CXL attempt" so we can confirm the wiring on a
	 * clean run (counter must be 0 on a healthy client-only node
	 * after a full mdtest).
	 *
	 * A future patch (out of scope for 7F) will introduce a fully
	 * DRAM-backed FLD entry path so that DRAM_PRIVATE caches no
	 * longer touch the CXL allocator bookkeeping; until then we
	 * still allocate from the CXL pool's vzalloc fallback because
	 * the lookup helpers (cxl_entry_get / fce_data_get) currently
	 * assume CXL offsets for all chain traversal.
	 */
	/*
	 * Patch 7F-A — Option A defensive bailout.
	 *
	 * On a client-only / OST-only node (g_fld_dram_private_mode == true),
	 * fld_cache_insert() now short-circuits before calling this function,
	 * so this branch must never fire on a healthy run.  If it does, it
	 * means a new caller has been added that bypasses the cache-flag
	 * gate; refuse with -ENOMEM rather than route through the CXL
	 * allocator.  The counter lets us detect the regression on the
	 * next mdtest cycle.
	 */
	if (g_fld_dram_private_mode) {
		atomic_long_inc(&fld_c3_private_cxl_attempt);
		pr_warn_ratelimited(
			"[CXL_FLD] fld_cache_entry_create called on DRAM_PRIVATE node — refusing\n");
		RETURN(ERR_PTR(-ENOMEM));
	}

	if (!g_fld_dram_private_mode)
		pr_info("[CXL_FID]: Creating new FLD cache entry\n");

	/*
	 * Allocate the entry from the pre-allocation pool (O(1) spinlock pop)
	 * or fall back to fid_cxl_alloc() if the pool is exhausted.
	 */
	f_new = fld_entry_pool_alloc();
	if (!f_new) {
		if (!g_fld_dram_private_mode)
			pr_err("[CXL_FLD]: Failed to allocate FLD cache entry\n");
		RETURN(ERR_PTR(-ENOMEM));
	}
	memset(f_new, 0, sizeof(*f_new));

	/* Allocate data from CXL */
	data = (struct lu_seq_range *)fid_cxl_alloc(sizeof(struct lu_seq_range));
	if (!data) {
		fld_entry_pool_free(f_new);
		RETURN(ERR_PTR(-ENOMEM));
	}

	/* Initialize data */
	*data = *range;

	flush_region_and_sfence(data, sizeof(*data));

	/* Use helper to set fce_data (handles offset/pointer conversion and flushing) */
	fce_data_set(f_new, data);
	f_new->fce_next = 0;
	f_new->fce_prev = 0;
	f_new->fce_lru_next = 0;
	f_new->fce_lru_prev = 0;
	cxl_entry_flush(f_new);

	RETURN(f_new);
}

void fld_cache_entry_free(struct fld_cache_entry *flde)
{
	if (!flde)
		return;

	/*
	 * Patch 7F — defensive domain check.  A DRAM-resident entry
	 * (not in the CXL allocator's range) must never be routed
	 * through fid_cxl_free / the entry pool's CXL free-list.  This
	 * cannot currently happen — fld_cache_entry_create always
	 * allocates from fid_cxl_alloc (possibly via the vzalloc
	 * fallback, which is still in the cxl_addr range) — but the
	 * guard catches future regressions and any callers that hand us
	 * a kernel-DRAM entry.
	 */
	if (!fid_cxl_ptr_is_cxl(flde)) {
		atomic_long_inc(&fld_entry_free_wrong_domain);
		pr_warn_ratelimited(
			"[CXL_FLD] fld_cache_entry_free DRAM entry %p — leaking, not pool-freeing\n",
			flde);
		return;
	}

	fce_data_free(flde);
	fld_entry_pool_free(flde);
}

/**
 * Insert FLD entry in FLD cache. Now, this function is called when we need to insert a new entry into the FLD cache.
 * This cache now is in CXL memory.
 * This function handles all cases of merging and breaking up of ranges.
 *
 * [cxl-direct F3] The WHOLE logical insert — shrink, find-position
 * walk, splice / overlap handling, and the range-merge fixup — now
 * runs under ONE cxl_global_lock hold and ONE seqcount writer bracket.
 *
 * Previously the walk was unlocked and each mutation re-acquired the
 * domain, so a peer node could splice between our walk and our add
 * (stale prev_entry), or interleave between our splice and the fixup —
 * the Apr 23 2026 fld_fix_new_list LASSERT panic.  With CXL_DIRECT
 * re-enabled there are two live writer nodes, so the multi-step
 * sequence must be atomic cluster-wide.
 *
 * Everything inside the hold is non-sleeping: chain loads/stores,
 * flushes, the entry pool (spinlock pop) and fid_cxl_alloc (arena
 * free-list) — all already ran under the spinning rwlock before.
 */
/* [cxl-direct D1] defined below with fld_cache_delete_nolock */
static void __fld_cache_delete_locked(struct fld_cache *cache,
				      const struct lu_seq_range *range);

/*
 * [cxl-direct D1] Core of the logical insert: shrink + find-position
 * walk + splice/overlap handling + the range-merge fixup.  Caller MUST
 * own the FLD domain (cxl_global_lock) and an open seqcount writer
 * bracket.  Returns the find-position walk length (diagnostics).
 */
static long __fld_cache_insert_locked(struct fld_cache *cache,
				      struct fld_cache_entry *f_new,
				      struct lu_seq_range *f_new_data)
{
	struct fld_cache_entry *f_curr;
	struct fld_cache_entry *prev_entry = NULL;
	struct lu_seq_range *curr_data;
	u64 new_start = f_new_data->lsr_start;
	u64 new_end = f_new_data->lsr_end;
	__u32 new_flags = f_new_data->lsr_flags;
	long walk_len = 0;
	size_t curr_off;

	invalidate_region(cache, sizeof(*cache));
	fld_cache_shrink(cache);
	// shrink the cache to free up space for the new entry

	curr_off = cache->fci_entries_head;
	while (curr_off) {
		f_curr = cxl_entry_get(curr_off);
		if (!f_curr)
			break;
		walk_len++;

		/*
		 * Get data using helper - invalidates only if in CXL mode
		 * (helper checks fid_cxl_ptr_is_cxl before invalidating)
		 */
		curr_data = fce_data_get(f_curr);

		if (!curr_data) {
			CDEBUG(D_ERROR,
			       "[CXL_FLD]: Failed to get fce_data from f_curr\n");
			curr_off = f_curr->fce_next;
			continue;
		}

		/* add list if next is end of list */
		if (new_end < curr_data->lsr_start ||
		   (new_end == curr_data->lsr_start &&
		    new_flags != curr_data->lsr_flags))
			break;

		prev_entry = f_curr;
		/* check if this range is to left of new range. */
		if (new_start < curr_data->lsr_end &&
		    new_flags == curr_data->lsr_flags) {
			fld_cache_overlap_handle(cache, f_curr, f_new);
			goto fixup;
		}

		curr_off = f_curr->fce_next;
	}

	// flush
	cxl_entry_flush(f_new);

	CDEBUG(D_INFO, "insert range "DRANGE"\n", PRANGE(f_new_data));
	/* Add new entry to cache and lru list. */
	__fld_cache_entry_add_locked(cache, f_new, prev_entry);

fixup:
	/*
	 * One invariant-restoring pass per logical insert, under the same
	 * hold — covers the plain-add path and every overlap_handle case.
	 */
	fld_fix_new_list(cache);

	return walk_len;
}

int fld_cache_insert_nolock(struct fld_cache *cache,
			    struct fld_cache_entry *f_new)
{
	struct cxl_alloc_header *header;
	struct fld_seqcount *sc;
	struct lu_seq_range *f_new_data;
	u64 t0;
	long walk_len;

	ENTRY;

	/*
	 * Patch 7F-A — Option A: defensive guard.  fld_cache_insert() already
	 * short-circuits before allocating a CXL entry on DRAM_PRIVATE caches,
	 * so this path should never be reached with a DRAM_PRIVATE cache.  If
	 * it is, refuse rather than touch CXL memory through a DRAM-resident
	 * fld_cache header (which would mis-route invalidate_region/cxl_entry_get
	 * calls into node-local kernel DRAM addresses).
	 */
	if (fld_cache_is_dram_private(cache)) {
		CDEBUG(D_INFO,
		       "[CXL_FLD]: insert_nolock skipped on DRAM_PRIVATE cache %p\n",
		       cache);
		/*
		 * [cxl-direct review round 3] Consume f_new on the skip:
		 * callers free the entry only on rc != 0, so returning 0
		 * without linking it leaked one pool entry per call on
		 * mixed-config (per-cache DRAM_PRIVATE, global CXL) nodes.
		 * Contract: rc == 0 means the entry was consumed (linked
		 * or freed).
		 */
		fld_cache_entry_free(f_new);
		RETURN(0);
	}

	f_new_data = fce_data_get(f_new);

	if (!f_new_data) {
		pr_err("[CXL_FLD]: Failed to get fce_data from f_new in insert_nolock\n");
		RETURN(-EINVAL);
	}

	pr_info("[CXL_FID]: Inserting new FLD cache entry nolock\n");

	/* ----- [cxl-direct F3] single-hold critical section begin ----- */
	header = fld_cxl_header();
	sc = fld_seqcount_get(header);
	t0 = ktime_get_ns();
	cxl_global_lock(header);
	fld_writer_enter(sc);

	walk_len = __fld_cache_insert_locked(cache, f_new, f_new_data);

	fld_writer_exit(sc);
	cxl_global_unlock(header);
	/* ----- [cxl-direct F3] single-hold critical section end ----- */

	atomic_long_inc(&fld_insert_domain_holds);
	atomic_long_add(ktime_get_ns() - t0, &fld_insert_hold_ns_total);
	fld_stat_update_max(&fld_insert_walk_len_max, walk_len);

	RETURN(0);
}

/*
 * [cxl-direct D1] Fused replace: delete the old range AND insert the
 * new one under ONE domain hold + ONE seqcount writer bracket, so no
 * other node can ever observe the intermediate "range missing" state.
 *
 * Rationale: fld_index_create()'s extend-merge previously did
 * delete_nolock then insert_nolock as two separate holds.  Each hold
 * was individually atomic, but between them the shared chain said the
 * live range did not exist — a peer running lookup/fixup in that
 * window makes wrong merge decisions (the Apr-23 LASSERT class).
 * Classic bank-transfer bug; this is the single-transaction form.
 *
 * drop_range == NULL degrades to a plain insert (one call site serves
 * both fld_index_create cases).  Caller holds the per-node rwlock,
 * same as fld_cache_insert_nolock.
 */
int fld_cache_replace_nolock(struct fld_cache *cache,
			     const struct lu_seq_range *drop_range,
			     struct fld_cache_entry *f_new)
{
	struct cxl_alloc_header *header;
	struct fld_seqcount *sc;
	struct lu_seq_range *f_new_data;
	u64 t0;
	long walk_len;

	ENTRY;

	if (fld_cache_is_dram_private(cache)) {
		CDEBUG(D_INFO,
		       "[CXL_FLD]: replace_nolock skipped on DRAM_PRIVATE cache %p\n",
		       cache);
		/* [cxl-direct review round 3] rc==0 => entry consumed;
		 * see the matching fix in fld_cache_insert_nolock. */
		fld_cache_entry_free(f_new);
		RETURN(0);
	}

	f_new_data = fce_data_get(f_new);
	if (!f_new_data) {
		pr_err("[CXL_FLD]: Failed to get fce_data from f_new in replace_nolock\n");
		RETURN(-EINVAL);
	}

	pr_info("[CXL_FID]: Replacing FLD cache entry (fused delete+insert)\n");

	header = fld_cxl_header();
	sc = fld_seqcount_get(header);
	t0 = ktime_get_ns();
	cxl_global_lock(header);
	fld_writer_enter(sc);

	if (drop_range)
		__fld_cache_delete_locked(cache, drop_range);
	walk_len = __fld_cache_insert_locked(cache, f_new, f_new_data);

	fld_writer_exit(sc);
	cxl_global_unlock(header);

	atomic_long_inc(&fld_insert_domain_holds);
	atomic_long_inc(&fld_replace_fused);
	atomic_long_add(ktime_get_ns() - t0, &fld_insert_hold_ns_total);
	fld_stat_update_max(&fld_insert_walk_len_max, walk_len);

	RETURN(0);
}

/* 
This function is called when we need to insert a new entry into the FLD cache.
This cache now is in CXL memory.
This function handles all cases of merging and breaking up of ranges.
*/
int fld_cache_insert(struct fld_cache *cache,
		     const struct lu_seq_range *range)
{
	struct fld_cache_entry	*flde;
	int rc;

	/*
	 * Patch 7F-A — Option A: DRAM_PRIVATE caches (client-only / OST-only
	 * nodes without real shared CXL) do NOT allocate FLD cache entries
	 * at all.  The cache is a safe degraded cache: inserts are skipped,
	 * lookups miss, and the persistent/server FLD path remains
	 * authoritative.  Skipping the insert prevents any call to
	 * fld_cache_entry_create() → fld_entry_pool_alloc() / fid_cxl_alloc()
	 * from this path, which is what the patch requires.
	 */
	if (fld_cache_is_dram_private(cache)) {
		CDEBUG(D_INFO,
		       "[CXL_FLD]: insert skipped on DRAM_PRIVATE cache %p\n",
		       cache);
		RETURN(0);
	}

	pr_info("[CXL_FID]: reached %s:%d struct lu_seq_range %zu\n", __func__, __LINE__, sizeof(struct lu_seq_range));
	pr_info("[CXL_FID]: Inserting new FLD cache entry\n");

	flde = fld_cache_entry_create(range); // flde is a pointer to the new entry
	if (IS_ERR(flde))
		RETURN(PTR_ERR(flde));

	write_lock(fld_cache_lockptr(cache)); // takes care of locking
	rc = fld_cache_insert_nolock(cache, flde); // this will flush the new entry to CXL memory
	write_unlock(fld_cache_lockptr(cache));
	if (rc) {
		/* Free the entry using proper helper (handles offset-to-pointer conversion) */
		if (flde->fce_data)
			fce_data_free(flde);
		fld_entry_pool_free(flde);
	}

	RETURN(rc);
}

/* 
This function is called when we need to delete an entry from the FLD cache.
This cache now is in CXL memory.
*/
/*
 * [cxl-direct D1] Core of the range delete: walk + match + unlink.
 * Caller MUST own the FLD domain and an open writer bracket.
 *
 * Previously this walk ran holding only the per-node DRAM rwlock,
 * which excludes nobody on the other host: a peer's (legitimate,
 * domain-locked) unlink zeroes the victim's fce_next, so this walk
 * could terminate early or — with quarantine_reuse=0 — chase a
 * recycled entry.  The walk is now a full participant in the
 * coordination scheme, same as the insert walk and the seqcount
 * readers.
 */
static void __fld_cache_delete_locked(struct fld_cache *cache,
				      const struct lu_seq_range *range)
{
	struct fld_cache_entry *flde;
	struct lu_seq_range *data;
	size_t curr_off;
	size_t next_off;

	invalidate_region(cache, sizeof(*cache));
	curr_off = cache->fci_entries_head;
	while (curr_off) {
		flde = cxl_entry_get(curr_off);
		if (!flde)
			break;
		next_off = flde->fce_next;
		data = fce_data_get(flde); /* get the data from the current entry */
		if (!data) {
			CDEBUG(D_ERROR,
			       "[CXL_FLD]: Failed to get fce_data from flde\n");
			curr_off = next_off;
			continue;
		}

		/* Ensure cache coherence across nodes if in CXL mode */
		if (fid_cxl_ptr_is_cxl(data)) {
			invalidate_region(data, sizeof(*data));
		}

		/* add list if next is end of list */
		if (range->lsr_start == data->lsr_start ||
		   (range->lsr_end == data->lsr_end &&
		    range->lsr_flags == data->lsr_flags)) {
			fld_cache_entry_delete_locked(cache, flde);
			break;
		}
		curr_off = next_off;
	} // do we need to flush the cache?
}

/*
 * Standalone range delete.  NAMING NOTE: "_nolock" refers ONLY to the
 * per-node fld_cache rwlock (which the caller holds, as for
 * insert/replace); the cross-node CXL domain lock IS taken internally.
 *
 * [cxl-direct review round 3] Currently caller-less: fld_index_create,
 * the former sole caller, switched to the fused
 * fld_cache_replace_nolock().  Kept deliberately as the module's only
 * standalone delete API — it is a thin, drift-free delegation to the
 * shared __fld_cache_delete_locked core.
 */
void fld_cache_delete_nolock(struct fld_cache *cache,
		      const struct lu_seq_range *range)
{
	struct cxl_alloc_header *header = fld_cxl_header();

	pr_info("[CXL_FID]: Deleting FLD cache entry\n");

	/* [cxl-direct D1] standalone delete = one hold + one bracket */
	cxl_global_lock(header);
	{
		struct fld_seqcount *sc = fld_seqcount_get(header);

		fld_writer_enter(sc);
		__fld_cache_delete_locked(cache, range);
		fld_writer_exit(sc);
	}
	cxl_global_unlock(header);
}

/**
 * Patch 7C — lu_seq_range validation rule used by fld_lookup_walk()
 * before any range snapshot is propagated to the caller.
 *
 *   - lu_seq_range_is_sane() must hold (lsr_end >= lsr_start)
 *   - the range must be strictly non-empty (lsr_start < lsr_end)
 *   - lsr_flags type must be either LU_SEQ_RANGE_MDT or
 *     LU_SEQ_RANGE_OST.  LU_SEQ_RANGE_ANY is intentionally rejected:
 *     FLD entries always denote a concrete target type and an entry
 *     with ANY indicates either uninitialised or torn metadata.
 *     This mirrors the validation rule already used by
 *     fld_fix_new_list() and the fld_cache_init() recovery walk.
 *
 * Use the existing helpers from <seq_range.h> rather than inventing
 * new flag constants, as required by the patch spec.
 */
static inline bool fld_lookup_range_valid(const struct lu_seq_range *r)
{
	if (!lu_seq_range_is_sane(r))
		return false;
	if (r->lsr_start >= r->lsr_end)
		return false;
	if (!fld_range_is_mdt(r) && !fld_range_is_ost(r))
		return false;
	return true;
}

/**
 * Patch 7C — defensive bounded walk of the CXL FLD entry chain.
 *
 * Used by BOTH the seqcount fast path and the locked slow path of
 * fld_cache_lookup() so that both paths share IDENTICAL defensive
 * traversal behaviour:
 *
 *   I.   Iteration is bounded by max_iters = fci_cache_count*2 + 1024,
 *        clamped at FLD_LOOKUP_CHAIN_MAX so a corrupted CXL
 *        fci_cache_count cannot inflate the bound.  fci_cache_count is
 *        read after a fresh invalidate of the cache header.
 *   II.  Every curr_off (chain head and every fce_next) is validated
 *        with fid_cxl_offset_is_valid() before being converted to a
 *        kernel pointer.  curr_off==0 terminates the walk normally.
 *   III. cxl_entry_get() refreshes the entry cacheline before its
 *        fields are read.  fce_next / fce_data are read with
 *        READ_ONCE() after the refresh.
 *   IV.  fce_data is validated (non-zero + fid_cxl_offset_is_valid)
 *        before fce_data_get() converts it.  fce_data_get() refreshes
 *        the lu_seq_range cacheline before any lsr_* field is read.
 *   V.   fce_next == curr_off triggers an immediate self-loop
 *        fallback.  Combined with (I) this is sufficient to bound
 *        forward progress without complex cycle detection.
 *   VI.  Every lu_seq_range snapshot — both the direct hit AND the
 *        previous/sentinel range — is validated with
 *        fld_lookup_range_valid() before being copied into
 *        *out_found.  Validation failure is treated as corruption.
 *
 * Return value follows the original fld_cache_lookup() contract:
 *
 *   0       — hit; *out_found contains a validated range and
 *             *out_have_found is true.  Caller must memcpy *out_found
 *             into the caller-supplied *range.
 *   -ENOENT — miss.  *out_have_found is true ONLY if the legacy
 *             sentinel branch ran AND the previous range passed
 *             validation; in that case the caller writes *out_found
 *             into *range (preserving the documented Patch-3 quirk).
 *             On any corruption-detected fallback, *out_have_found
 *             is cleared so the caller will never propagate a
 *             possibly-corrupt range.
 *
 * TraCT mapping:
 *   - FP: every CXL cacheline (cache header, entry, payload) is
 *     refreshed before its fields are trusted.
 *   - bounded forward progress: max_iters + self-loop check.
 *   - safe fallback: corruption → -ENOENT (cache miss), never a hang
 *     and never a corrupted range returned to the caller.
 */
static int fld_lookup_walk(struct fld_cache *cache, u64 seq,
			   struct lu_seq_range *out_found,
			   bool *out_have_found)
{
	struct fld_cache_entry *flde;
	struct fld_cache_entry *prev = NULL;
	struct lu_seq_range *data;
	struct lu_seq_range snap;
	size_t curr_off;
	size_t next_off;
	size_t data_off;
	unsigned int iters = 0;
	unsigned int max_iters;

	*out_have_found = false;

	/*
	 * Refresh the cache header before reading fci_cache_count or
	 * fci_entries_head.  Writers also flush the header after each
	 * mutation under cxl_global_lock; this invalidate ensures cross-
	 * node visibility on a non-coherent CXL link.
	 */
	invalidate_region(cache, sizeof(*cache));

	max_iters = (unsigned int)cache->fci_cache_count * 2U + 1024U;
	if (max_iters > FLD_LOOKUP_CHAIN_MAX)
		max_iters = FLD_LOOKUP_CHAIN_MAX;

	curr_off = READ_ONCE(cache->fci_entries_head);

	while (curr_off) {
		/* I. bounded traversal */
		if (++iters > max_iters) {
			atomic_long_inc(&fld_lookup_chain_too_long);
			*out_have_found = false;
			return -ENOENT;
		}

		/* II. validate offset before any pointer conversion */
		if (!fid_cxl_offset_is_valid(curr_off)) {
			atomic_long_inc(&fld_lookup_bad_next_offset);
			*out_have_found = false;
			return -ENOENT;
		}

		/* III. cxl_entry_get() refreshes the entry cacheline */
		flde = cxl_entry_get(curr_off);
		if (!flde) {
			atomic_long_inc(&fld_lookup_bad_next_offset);
			*out_have_found = false;
			return -ENOENT;
		}

		/* Read shared CXL offset fields once, after refresh. */
		next_off = READ_ONCE(flde->fce_next);

		/* V. self-loop on fce_next == curr_off */
		if (next_off == curr_off) {
			atomic_long_inc(&fld_lookup_self_loop);
			*out_have_found = false;
			return -ENOENT;
		}

		/* IV. validate fce_data offset before converting */
		data_off = READ_ONCE(flde->fce_data);
		if (data_off == 0 || !fid_cxl_offset_is_valid(data_off)) {
			atomic_long_inc(&fld_lookup_bad_data_offset);
			*out_have_found = false;
			return -ENOENT;
		}

		/*
		 * fce_data_get() refreshes the lu_seq_range cacheline
		 * before returning the pointer; do not read lsr_* fields
		 * before this refresh.
		 */
		data = fce_data_get(flde);
		if (!data) {
			atomic_long_inc(&fld_lookup_bad_data_offset);
			*out_have_found = false;
			return -ENOENT;
		}

		if (data->lsr_start > seq) {
			/*
			 * Sentinel/previous-range branch.  Preserve the
			 * existing semantic where *range is filled from the
			 * previous entry and -ENOENT is returned, BUT only
			 * when the previous range passes validation.
			 */
			if (prev != NULL) {
				struct lu_seq_range *pd = fce_data_get(prev);

				if (pd) {
					/*
					 * VI. validate the sentinel snapshot
					 * before propagating it to the caller.
					 */
					snap = *pd;
					if (!fld_lookup_range_valid(&snap)) {
						atomic_long_inc(&fld_lookup_bad_range);
						*out_have_found = false;
						return -ENOENT;
					}
					*out_found = snap;
					*out_have_found = true;
				}
			}
			return -ENOENT;
		}

		prev = flde;

		if (lu_seq_range_within(data, seq)) {
			snap = *data;
			/* VI. validate the hit before returning success. */
			if (!fld_lookup_range_valid(&snap)) {
				atomic_long_inc(&fld_lookup_bad_range);
				*out_have_found = false;
				return -ENOENT;
			}
			*out_found = snap;
			*out_have_found = true;
			return 0;
		}

		curr_off = next_off;
	}

	/* Walked the whole chain to the natural end; clean miss. */
	return -ENOENT;
}

/**
 * This function is called when we need to lookup a range in the FLD cache.
 * This cache now is in CXL memory.
 */
int fld_cache_lookup(struct fld_cache *cache,
		     const u64 seq, struct lu_seq_range *range)
{
	/*
	 * Patch 3 — Critical section boundary:
	 *
	 *   PRE-CRITICAL: invalidate cache header (the chain head/tail
	 *   offsets we are about to read), then take the DRAM read_lock +
	 *   CXL ownership.
	 *
	 *   CRITICAL (shared ownership window): walk the chain and, on a
	 *   hit, SNAPSHOT the matched lu_seq_range into the stack local
	 *   @found.  No memcpy into the caller-supplied *range happens
	 *   here.  Only the version counter (fci_stat.fst_cache /
	 *   fst_count) is mutated as before.
	 *
	 *   POST-CRITICAL: copy @found into *range outside the shared
	 *   ownership window.  lu_seq_range is 24 bytes, so removing this
	 *   from under cxl_global_lock measurably shortens the cluster-
	 *   visible critical section without changing correctness:
	 *   @found is private to this thread and its lifetime extends
	 *   through the return.
	 *
	 * Patch 4 — Reader fast path (TraCT §4.3):
	 *
	 *   Before the locked walk above, we try a sequence of lock-free
	 *   chain walks bracketed by a CXL-resident even/odd epoch:
	 *
	 *       v1 = snap(epoch); if (v1 & 1) -> retry (writer in progress)
	 *       walk-into-local-snapshot      (no cxl_global_lock held)
	 *       v2 = snap(epoch); if (v1 != v2) -> retry (writer ran)
	 *       on success — return without ever taking cxl_global_lock.
	 *
	 *   On persistent retry-exhaustion or if the seqcount object was
	 *   not bootstrapped, we fall through to the Patch-3 locked path.
	 *   The locked path always succeeds, so correctness is unchanged.
	 *
	 * Patch 7C — Defensive bounded traversal (TraCT FP + bounded
	 *   forward progress + safe fallback): the chain walk in BOTH the
	 *   fast path and the slow path is now performed by
	 *   fld_lookup_walk(), which bounds iteration, validates every
	 *   CXL offset, refreshes every entry/range cacheline before any
	 *   field is trusted, detects fce_next == curr_off self-loops,
	 *   and validates every lu_seq_range snapshot (sane + MDT/OST
	 *   flag) before returning it.  Corruption is reported via the
	 *   fld_lookup_* counters and downgraded to a cache miss; the
	 *   caller never sees a corrupted range.  Writer behaviour
	 *   (fld_writer_enter/exit), cxl_global_lock/unlock ordering,
	 *   and the seqcount retry budget are unchanged.
	 *
	 * [path-c 3.0] cxl_seq_lock (now folded into cxl_global_lock) is
	 * still taken for the chain walk because writers in
	 * fld_cache_entry_add publish chain pointers under that same
	 * lock; readers were missing it, leaving cross-host reader-vs-
	 * writer races on the chain pointers.  DRAM outer / CXL inner
	 * nesting is unchanged.
	 */
	struct cxl_alloc_header *header;
	struct fld_seqcount *sc;
	struct lu_seq_range found;
	bool have_found = false;
	unsigned int attempt;
	int rc;

	ENTRY;

	/*
	 * Patch 7F-A — Option A: DRAM_PRIVATE caches are a safe degraded
	 * cache (no entries, no CXL state).  Always report miss; the caller
	 * falls back to the persistent/server FLD path which is authoritative.
	 * Short-circuiting here also avoids fld_cxl_header() / fld_seqcount_get()
	 * (which touch CXL globals) on nodes that do not participate in the
	 * shared CXL FLD cache.
	 */
	if (fld_cache_is_dram_private(cache)) {
		CDEBUG(D_INFO,
		       "[CXL_FLD]: lookup miss on DRAM_PRIVATE cache %p seq=%#llx\n",
		       cache, seq);
		RETURN(-ENOENT);
	}

	header = fld_cxl_header();
	sc = fld_seqcount_get(header);

	CDEBUG(D_INFO, "[CXL_FLD]: lookup seq=%#llx cache=%p\n", seq, cache);

	/* ===== Patch 4: seqcount FAST PATH (lock-free, retry-bounded) ===== */
	if (sc) {
		for (attempt = 0; attempt < FLD_SEQCOUNT_RETRY_MAX; attempt++) {
			u64 v1, v2;
			/*
			 * fast_have_found — *range will be written even on
			 *                  -ENOENT.  Required to preserve the
			 *                  Patch-3 sentinel quirk: when the
			 *                  walk overshoots and prev != NULL,
			 *                  the original code writes
			 *                  *range = *prev_data but still
			 *                  returns -ENOENT.
			 */
			bool fast_have_found = false;
			struct lu_seq_range fast_found;

			v1 = fld_reader_snap(sc);
			if (v1 & 1ULL) {
				/* Writer in progress — back off and retry. */
				atomic_long_inc(&fld_seqcount_odd_observed);
				atomic_long_inc(&fld_seqcount_retries);
				cpu_relax();
				continue;
			}

			/*
			 * Patch 7C: shared defensive walk used by both
			 * fast and slow paths.  rc==0 hit, rc==-ENOENT
			 * miss (with sentinel iff fast_have_found).
			 */
			rc = fld_lookup_walk(cache, seq, &fast_found,
					     &fast_have_found);

			v2 = fld_reader_snap(sc);
			if (v1 != v2 || (v1 & 1ULL)) {
				/*
				 * A writer published a new generation while
				 * we walked — our snapshot is potentially
				 * torn (chain pointers may have changed
				 * mid-walk).  Retry.
				 */
				atomic_long_inc(&fld_seqcount_retries);
				cpu_relax();
				continue;
			}

			/* Stable snapshot.  Commit to the caller. */
			atomic_long_inc(&fld_seqcount_fast_hits);
			if (rc == 0) {
				*range = fast_found;
				RETURN(0);
			}
			/*
			 * Miss path: preserve Patch-3 behaviour where the
			 * sentinel branch writes *range even on -ENOENT.
			 * On corruption, fld_lookup_walk() cleared
			 * fast_have_found, so *range is left untouched and
			 * only -ENOENT propagates.
			 */
			if (fast_have_found)
				*range = fast_found;
			atomic_long_inc(&fld_seqcount_fast_misses);
			RETURN(-ENOENT);
		}
		/* Retry budget exhausted — fall through to locked path. */
		atomic_long_inc(&fld_seqcount_fallbacks);
	} else {
		atomic_long_inc(&fld_seqcount_disabled_calls);
	}

	/* ===== Patch 3 locked SLOW PATH (fallback, always correct) ===== */
	have_found = false;

	read_lock(fld_cache_lockptr(cache));
	if (header)
		cxl_global_lock(header);
	/* ----- Patch 3: CRITICAL section begin ----- */
	cache->fci_stat.fst_count++;

	rc = fld_lookup_walk(cache, seq, &found, &have_found);
	if (rc == 0)
		cache->fci_stat.fst_cache++;

	if (header)
		cxl_global_unlock(header);
	read_unlock(fld_cache_lockptr(cache));
	/* ----- Patch 3: CRITICAL section end ----- */

	/*
	 * POST-CRITICAL: the only memcpy into the caller-supplied buffer.
	 * Note: the original implementation wrote *range = *prev_data
	 * during the "data->lsr_start > seq with prev != NULL" sentinel
	 * branch even though that path returns -ENOENT.  We preserve that
	 * exact behaviour here when @have_found is set; on any
	 * corruption-detected fallback, fld_lookup_walk() cleared
	 * have_found so *range is left untouched.
	 */
	if (rc == 0) {
		*range = found;
		RETURN(0);
	}
	if (have_found)
		*range = found;
	RETURN(-ENOENT);
}
