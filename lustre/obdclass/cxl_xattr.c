/*
 * This file is part of Lustre, http://www.lustre.org/
 *
 * CXL shared-memory xattr cache.
 *
 * The active implementation is a flat CXL-resident array of fixed-size
 * entries. Each slot is 512 bytes: one metadata cacheline followed by
 * 448 bytes of inline xattr payload. The slot index derives the private
 * TraCT-style read/write lock; lock coordinates are not stored in entries.
 *
 * MDTs consult the CXL-backed cache before issuing a backend OSD xattr
 * fetch. On a miss they fall through to the backend, then populate the
 * cache entry. On an update or delete the entry is invalidated so the
 * next reader re-populates from the backend.
 */

/*
 * Fixed-size slots cache LMA, LOV, LMV, getattr and directory-entry records.
 * Cross-host readers invalidate local cachelines before reading shared records.
 * Writers publish records under per-slot locks with explicit flushes and fences.
 */

#include <linux/string.h>
#include <linux/module.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <libcfs/libcfs.h>
#include <obd_support.h>
#include <lustre_fid.h>
#include <lustre_lmv.h>		/* lmv_name_to_stripe_index */
#include <uapi/linux/lustre/lustre_idl.h>
#include <fid_cxl_alloc.h>
#include <cxl_xattr.h>
#include <linux/hash.h>
#include <linux/jump_label.h>

#include <linux/srcu.h>

#include <linux/log2.h>

#include "cacheline.h"

#define CACHELINE_BYTES         64

/* Human-readable xattr kind names (exported; defined once here) */
const char * const cxl_xattr_kind_name[CXL_XATTR_MAX] = {
	[CXL_XATTR_LMA] = "lma",
	[CXL_XATTR_LOV] = "lov",
	[CXL_XATTR_LMV] = "lmv",
	[CXL_XATTR_GETATTR] = "getattr",
	[CXL_XATTR_DIRENT]  = "dirent",
};
EXPORT_SYMBOL(cxl_xattr_kind_name);

atomic64_t cxl_xattr_stat_fallbacks = ATOMIC64_INIT(0);
EXPORT_SYMBOL(cxl_xattr_stat_fallbacks);

atomic64_t cxl_xattr_stat_size_probes = ATOMIC64_INIT(0);
EXPORT_SYMBOL(cxl_xattr_stat_size_probes);

/*
 * Event counters track cache operations. Timing is sampled only when
 * cxl_xattr_perf_debug is enabled to limit overhead on the normal path.
 */

/* Operation call counts */
static atomic64_t cxl_xattr_perf_get_calls         = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_populate_calls    = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_invalidate_calls  = ATOMIC64_INIT(0);

/* Direct-indexed get counters */
static atomic64_t cxl_xattr_perf_get_hit                   = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_get_miss_empty            = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_get_miss_collision        = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_get_miss_bad_len          = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_get_miss_bad_payload      = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_get_lock_fail             = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_get_bytes_returned        = ATOMIC64_INIT(0);
/* single-cacheline lock-free read path outcomes */
static atomic64_t cxl_xattr_perf_lockfree_hit              = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_lockfree_giveup           = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_lockfree_large            = ATOMIC64_INIT(0);
/* cross-MDT (OSP) read path: distinguishes the foreign
 * read path from the local owned path so we can see the cross-MDT hit rate
 * (remote_get_hit / remote_get_calls) without an RPC trace. */
static atomic64_t cxl_xattr_perf_remote_get_calls          = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_remote_get_hit            = ATOMIC64_INIT(0);
/* cross-MDT hits split by kind, so we can see WHICH kinds
 * (LMA/LOV/LMV) the owner-publish coverage starts serving from the pool. */
static atomic64_t cxl_xattr_perf_remote_get_hit_by_kind[CXL_XATTR_MAX] = {
	ATOMIC64_INIT(0), ATOMIC64_INIT(0), ATOMIC64_INIT(0)
};
static atomic64_t cxl_xattr_perf_get_by_kind[CXL_XATTR_MAX] = {
	ATOMIC64_INIT(0), ATOMIC64_INIT(0), ATOMIC64_INIT(0)
};

/* Populate counters */
static atomic64_t cxl_xattr_perf_populate_published         = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_populate_collision_evict   = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_populate_lock_fail         = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_populate_bad_payload       = ATOMIC64_INIT(0);
/*
 * populate_by_kind[] counts attempts entering cxl_xattr_populate().
 * It does NOT prove the value reached CXL. For confirmed CXL publication,
 * use populate_published_by_kind[].
 */

static atomic64_t cxl_xattr_perf_populate_by_kind[CXL_XATTR_MAX] = {
	ATOMIC64_INIT(0), ATOMIC64_INIT(0), ATOMIC64_INIT(0)
};
/*
 * Incremented only after cxe_valid=1 has been flushed and the final
 * write fence has completed.
 */
static atomic64_t cxl_xattr_perf_populate_published_by_kind[CXL_XATTR_MAX] = {
	ATOMIC64_INIT(0), ATOMIC64_INIT(0), ATOMIC64_INIT(0)
};
static atomic64_t cxl_xattr_perf_populate_bad_payload_by_kind[CXL_XATTR_MAX] = {
	ATOMIC64_INIT(0), ATOMIC64_INIT(0), ATOMIC64_INIT(0)
};
static atomic64_t cxl_xattr_perf_populate_cache_disabled_by_kind[CXL_XATTR_MAX] = {
	ATOMIC64_INIT(0), ATOMIC64_INIT(0), ATOMIC64_INIT(0)
};
static atomic64_t cxl_xattr_perf_populate_lock_fail_by_kind[CXL_XATTR_MAX] = {
	ATOMIC64_INIT(0), ATOMIC64_INIT(0), ATOMIC64_INIT(0)
};
static atomic64_t cxl_xattr_perf_populate_bytes             = ATOMIC64_INIT(0);

/* Invalidate counters */
static atomic64_t cxl_xattr_perf_invalidate_found            = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_invalidate_not_found        = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_invalidate_collision        = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_invalidate_lock_fail        = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_invalidate_by_kind[CXL_XATTR_MAX] = {
	ATOMIC64_INIT(0), ATOMIC64_INIT(0), ATOMIC64_INIT(0)
};

/* Direct-index behavior */
static atomic64_t cxl_xattr_perf_slot_collision_valid_occupied = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_slot_evictions                = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_slot_reuse_same_fid           = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_slot_reuse_different_fid      = ATOMIC64_INIT(0);

/* Cache outcome (best-effort; not authoritative for correctness) */
static atomic64_t cxl_xattr_perf_hits              = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_misses            = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_fallbacks         = ATOMIC64_INIT(0);

/* Slot scan cost */
static atomic64_t cxl_xattr_perf_slots_scanned_total       = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_max_slots_scanned         = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_get_slots_scanned         = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_populate_slots_scanned    = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_invalidate_slots_scanned  = ATOMIC64_INIT(0);

/* Lock acquisition wait time (ns) — only sampled when perf debug enabled */
static atomic64_t cxl_xattr_perf_read_lock_wait_ns   = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_write_lock_wait_ns  = ATOMIC64_INIT(0);

/* CXL visibility cost (ns) — only sampled when perf debug enabled */
static atomic64_t cxl_xattr_perf_flush_read_ns       = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_flush_write_ns      = ATOMIC64_INIT(0);

/* Payload/key validation cost (ns) — only sampled when perf debug enabled */
static atomic64_t cxl_xattr_perf_payload_validate_ns = ATOMIC64_INIT(0);

/* Local DRAM wrapper counters.
 *
 * cxl_xattr_local_read_join     : a local reader was admitted by piggy-
 *                                 backing on an already-acquired CXL
 *                                 global read lock (no CXL traffic).
 * cxl_xattr_global_read_acquire : the first local reader on a stripe
 *                                 actually went out to CXL and acquired
 *                                 the global read lock.
 * cxl_xattr_local_write_wait    : a local writer had to spin at least
 *                                 one bounded retry waiting for local
 *                                 readers/writer/in-flight transition
 *                                 to drain before reaching the CXL
 *                                 global write lock.
 */
static atomic64_t cxl_xattr_local_read_join     = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_global_read_acquire = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_local_write_wait    = ATOMIC64_INIT(0);

static bool cxl_xattr_perf_debug;
MODULE_PARM_DESC(cxl_xattr_perf_debug,
		 "[CXL_XATTR_ARRAY] Enable CXL xattr cache perf debug logging "
		 "(also enables ns timing samples on hot paths)");

bool cxl_xattr_perf_debug_enabled(void)
{
	return READ_ONCE(cxl_xattr_perf_debug);
}
EXPORT_SYMBOL(cxl_xattr_perf_debug_enabled);

/*
 * Master cache switch -- the NON-CXL baseline knob.  Default 1.
 * Set 0 to make cxl_xattr_array_current() report the cache as absent: every
 * get/populate/invalidate falls back to the OSD / OUT_XATTR_GET RPC, exactly
 * like stock Lustre, in the SAME binary (the cleanest controlled baseline --
 * no build/version confound).  This is the floor the CXL configs are measured
 * against; cxl_xattr_publish_enable below is only meaningful when this is 1.
 *
 * A/B/C matrix:
 *   cache_enable=0                  -> vanilla   (no CXL cache; all RPC)
 *   cache_enable=1, publish=0       -> cxl-nopub (local cache + read-through
 *                                      only; cross-MDT create-publish off)
 *   cache_enable=1, publish=1       -> cxl-full  (owner publishes LMA/LOV/LMV)
 */
static unsigned int cxl_xattr_cache_enable = 1;
module_param(cxl_xattr_cache_enable, uint, 0644);
MODULE_PARM_DESC(cxl_xattr_cache_enable,
		 "[CXL_XATTR] Master switch for the CXL xattr cache (default 1; "
		 "0 = NON-CXL baseline: all xattr ops fall back to OSD/RPC)");

/*
 * Owner publish-on-write switch.  Default 1: the owning MDT
 * publishes managed xattrs (LMA/LOV/LMV) into the shared pool on create and
 * setxattr, so a cross-MDT reader can hit instead of issuing an RPC.  Set 0
 * for the cxl-nopub config -- no owner publishing, so cross-MDT reads miss
 * and the OUT_XATTR_GET RPC path runs as before (the local cache still works).
 */
static unsigned int cxl_xattr_publish_enable = 1;
module_param(cxl_xattr_publish_enable, uint, 0644);
MODULE_PARM_DESC(cxl_xattr_publish_enable,
		 "[CXL_XATTR] Owner publishes LMA/LOV/LMV into the shared pool "
		 "on write (default 1; 0 = cxl-nopub / no publish)");

/* Publishing requires the cache to be enabled at all. */
int cxl_xattr_publish_enabled(void)
{
	return READ_ONCE(cxl_xattr_cache_enable) &&
	       READ_ONCE(cxl_xattr_publish_enable);
}
EXPORT_SYMBOL(cxl_xattr_publish_enabled);

/*
 * Owner publishes the getattr-serving record (inode attrs) into the
 * shared pool on write, so a non-owner MDT can serve a getattr for a foreign
 * FID from CXL instead of RPC-ing the owner. Default 0: the branch is
 * behaviour-identical to stock Lustre until explicitly enabled. Requires the
 * cache on (a separate switch from the LMA/LOV/LMV publish above).
 */
static unsigned int cxl_meta_publish;
module_param(cxl_meta_publish, uint, 0644);
MODULE_PARM_DESC(cxl_meta_publish,
		 "[CXL_META] Owner publishes the getattr record into the shared "
		 "pool on write (default 0; owner metadata publication)");

int cxl_meta_publish_enabled(void)
{
	return READ_ONCE(cxl_xattr_cache_enable) && READ_ONCE(cxl_meta_publish);
}
EXPORT_SYMBOL(cxl_meta_publish_enabled);

/*
 * Owner publishes directory entries (name -> child FID) into the
 * shared pool on insert/delete, so an MDT can resolve a cross-MDT path component
 * from CXL instead of RPC-ing the owner. Default 0; requires the cache on. A
 * separate switch from the getattr/LMA/LOV/LMV publishes above.
 */
static unsigned int cxl_dir_publish;
module_param(cxl_dir_publish, uint, 0644);
MODULE_PARM_DESC(cxl_dir_publish,
		 "[CXL_RESOLVE] Owner publishes dir entries into the shared pool "
		 "for cross-MDT path resolution (default 0)");

int cxl_dirent_publish_enabled(void)
{
	return READ_ONCE(cxl_xattr_cache_enable) && READ_ONCE(cxl_dir_publish);
}
EXPORT_SYMBOL(cxl_dirent_publish_enabled);

/*
 * A non-owner MDT serves a getattr for a foreign FID from the shared
 * pool (the record the owner published) instead of returning -ENOTSUPP, so read
 * load can be spread off the owning MDT . Default 0.
 * Requires the cache on. Independent of cxl_meta_publish (one node may publish,
 * another serve).
 */
static unsigned int cxl_meta_serve;
module_param(cxl_meta_serve, uint, 0644);
MODULE_PARM_DESC(cxl_meta_serve,
		 "[CXL_META] Non-owner MDT serves a foreign-FID getattr from the "
		 "shared pool instead of -ENOTSUPP (default 0; read-offload)");

int cxl_meta_serve_enabled(void)
{
	return READ_ONCE(cxl_xattr_cache_enable) && READ_ONCE(cxl_meta_serve);
}
EXPORT_SYMBOL(cxl_meta_serve_enabled);

/*
 * Lock-free single-cacheline read switch.  Default 1: a get
 * for an entry whose payload fits in cacheline 0 (<= CXL_XATTR_SINGLELINE_MAX)
 * is served with no per-slot read lock, via the cxe_version seqcount.  Larger
 * entries and giveups fall back to the locked read path.  Set 0 to force every
 * read through the locked path (A/B against the lock-free fast path).  The
 * writer always maintains cxe_version regardless, so toggling this is safe at
 * runtime.
 */
static unsigned int cxl_xattr_lockfree_enable = 1;
module_param(cxl_xattr_lockfree_enable, uint, 0644);
MODULE_PARM_DESC(cxl_xattr_lockfree_enable,
		 "[CXL_XATTR] Lock-free single-cacheline reads for small entries "
		 "(default 1; 0 = always take the per-slot read lock)");

DEFINE_STATIC_KEY_FALSE(cxl_xattr_perf_key);

#define cxl_xattr_perf_inc(counter)\
	do {\
		if (static_branch_unlikely(&cxl_xattr_perf_key))\
			atomic64_inc(counter);\
	} while (0)

#define cxl_xattr_perf_acc_ns_gated(acc, start, end)\
	do {\
		if (static_branch_unlikely(&cxl_xattr_perf_key))\
			cxl_xattr_perf_acc_ns(acc, start, end);\
	} while (0)

static int cxl_xattr_perf_enable_set(const char *val, const struct kernel_param *kp)
{
	int rc = param_set_bool(val, kp);

	if (rc)
		return rc;

	if (READ_ONCE(cxl_xattr_perf_debug))
		static_branch_enable(&cxl_xattr_perf_key);
	else
		static_branch_disable(&cxl_xattr_perf_key);

	return 0;
}

static const struct kernel_param_ops cxl_xattr_perf_enable_ops = {
	.set = cxl_xattr_perf_enable_set,
	.get = param_get_bool,
};
module_param_cb(cxl_xattr_perf_debug, &cxl_xattr_perf_enable_ops,
		&cxl_xattr_perf_debug, 0644);

/*
 * cxl_xattr_perf_ts - sample ktime_get_ns() only when perf debug is on.
 *
 * Returns 0 when timing is disabled so that subsequent subtraction
 * is harmless (and the caller's "elapsed" addition collapses to a
 * no-op accumulation of 0 ns).
 */
static inline u64 cxl_xattr_perf_ts(void)
{
	if (likely(!READ_ONCE(cxl_xattr_perf_debug)))
		return 0;
	return ktime_get_ns();
}

/*
 * cxl_xattr_perf_acc_ns - accumulate end-start (ns) when both samples
 * were taken. If either sample is 0 (timing disabled or skipped) the
 * accumulation is suppressed to avoid bogus huge deltas.
 */
static inline void cxl_xattr_perf_acc_ns(atomic64_t *acc, u64 start, u64 end)
{
	if (start == 0 || end == 0 || end < start)
		return;
	atomic64_add((s64)(end - start), acc);
}

/*
 * cxl_xattr_perf_update_max - safe atomic max via cmpxchg.
 */
static inline void cxl_xattr_perf_update_max(atomic64_t *amax, u64 val)
{
	s64 cur = atomic64_read(amax);

	while ((u64)cur < val) {
		s64 old = atomic64_cmpxchg(amax, cur, (s64)val);

		if (old == cur)
			break;
		cur = old;
	}
}

/*
 * cxl_xattr_reset_stats - zero all perf counters. Safe to call any time;
 * does not touch the cache state or any CXL-resident memory.
 */
static void cxl_xattr_reset_stats(void)
{
	int i;

	atomic64_set(&cxl_xattr_perf_get_calls, 0);
	atomic64_set(&cxl_xattr_perf_populate_calls, 0);
	atomic64_set(&cxl_xattr_perf_invalidate_calls, 0);

	atomic64_set(&cxl_xattr_perf_get_hit, 0);
	atomic64_set(&cxl_xattr_perf_get_miss_empty, 0);
	atomic64_set(&cxl_xattr_perf_get_miss_collision, 0);
	atomic64_set(&cxl_xattr_perf_get_miss_bad_len, 0);
	atomic64_set(&cxl_xattr_perf_get_miss_bad_payload, 0);
	atomic64_set(&cxl_xattr_perf_get_lock_fail, 0);
	atomic64_set(&cxl_xattr_perf_get_bytes_returned, 0);
	atomic64_set(&cxl_xattr_perf_lockfree_hit, 0);
	atomic64_set(&cxl_xattr_perf_lockfree_giveup, 0);
	atomic64_set(&cxl_xattr_perf_lockfree_large, 0);
	atomic64_set(&cxl_xattr_perf_remote_get_calls, 0);
	atomic64_set(&cxl_xattr_perf_remote_get_hit, 0);
	for (i = 0; i < CXL_XATTR_MAX; i++)
		atomic64_set(&cxl_xattr_perf_remote_get_hit_by_kind[i], 0);
	for (i = 0; i < CXL_XATTR_MAX; i++)
		atomic64_set(&cxl_xattr_perf_get_by_kind[i], 0);
	atomic64_set(&cxl_xattr_perf_populate_published, 0);
	atomic64_set(&cxl_xattr_perf_populate_collision_evict, 0);
	atomic64_set(&cxl_xattr_perf_populate_lock_fail, 0);
	atomic64_set(&cxl_xattr_perf_populate_bad_payload, 0);
	atomic64_set(&cxl_xattr_perf_populate_bytes, 0);
	for (i = 0; i < CXL_XATTR_MAX; i++) {
		atomic64_set(&cxl_xattr_perf_populate_by_kind[i], 0);
		atomic64_set(&cxl_xattr_perf_populate_published_by_kind[i], 0);
		atomic64_set(&cxl_xattr_perf_populate_bad_payload_by_kind[i], 0);
		atomic64_set(&cxl_xattr_perf_populate_cache_disabled_by_kind[i], 0);
		atomic64_set(&cxl_xattr_perf_populate_lock_fail_by_kind[i], 0);
	}
	atomic64_set(&cxl_xattr_perf_invalidate_found, 0);
	atomic64_set(&cxl_xattr_perf_invalidate_not_found, 0);
	atomic64_set(&cxl_xattr_perf_invalidate_collision, 0);
	atomic64_set(&cxl_xattr_perf_invalidate_lock_fail, 0);
	for (i = 0; i < CXL_XATTR_MAX; i++)
		atomic64_set(&cxl_xattr_perf_invalidate_by_kind[i], 0);
	atomic64_set(&cxl_xattr_perf_slot_collision_valid_occupied, 0);
	atomic64_set(&cxl_xattr_perf_slot_evictions, 0);
	atomic64_set(&cxl_xattr_perf_slot_reuse_same_fid, 0);
	atomic64_set(&cxl_xattr_perf_slot_reuse_different_fid, 0);

	atomic64_set(&cxl_xattr_perf_hits, 0);
	atomic64_set(&cxl_xattr_perf_misses, 0);
	atomic64_set(&cxl_xattr_perf_fallbacks, 0);

	atomic64_set(&cxl_xattr_perf_slots_scanned_total, 0);
	atomic64_set(&cxl_xattr_perf_max_slots_scanned, 0);
	atomic64_set(&cxl_xattr_perf_get_slots_scanned, 0);
	atomic64_set(&cxl_xattr_perf_populate_slots_scanned, 0);
	atomic64_set(&cxl_xattr_perf_invalidate_slots_scanned, 0);

	atomic64_set(&cxl_xattr_perf_read_lock_wait_ns, 0);
	atomic64_set(&cxl_xattr_perf_write_lock_wait_ns, 0);

	atomic64_set(&cxl_xattr_perf_flush_read_ns, 0);
	atomic64_set(&cxl_xattr_perf_flush_write_ns, 0);

	atomic64_set(&cxl_xattr_perf_payload_validate_ns, 0);

	atomic64_set(&cxl_xattr_local_read_join,     0);
	atomic64_set(&cxl_xattr_global_read_acquire, 0);
	atomic64_set(&cxl_xattr_local_write_wait,    0);
}

void cxl_xattr_perf_log(void)
{
	s64 g  = atomic64_read(&cxl_xattr_perf_get_calls);
	s64 p  = atomic64_read(&cxl_xattr_perf_populate_calls);
	s64 iv = atomic64_read(&cxl_xattr_perf_invalidate_calls);
	s64 gs = atomic64_read(&cxl_xattr_perf_get_slots_scanned);
	s64 ps = atomic64_read(&cxl_xattr_perf_populate_slots_scanned);
	s64 is = atomic64_read(&cxl_xattr_perf_invalidate_slots_scanned);
	s64 read_lock_wait_ns = atomic64_read(&cxl_xattr_perf_read_lock_wait_ns);
	s64 flush_read_ns = atomic64_read(&cxl_xattr_perf_flush_read_ns);
	s64 payload_validate_ns = atomic64_read(&cxl_xattr_perf_payload_validate_ns);

	pr_info("[CXL_XATTR_ARRAY_PERF] get_calls=%lld populate_calls=%lld invalidate_calls=%lld\n",
		(long long)g, (long long)p, (long long)iv);
	pr_info("[CXL_XATTR_ARRAY_PERF] hits=%lld misses=%lld fallbacks=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_hits),
		(long long)atomic64_read(&cxl_xattr_perf_misses),
		(long long)atomic64_read(&cxl_xattr_perf_fallbacks));
	pr_info("[CXL_XATTR_ARRAY_PERF] slots_scanned_total=%lld max_slots_scanned=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_slots_scanned_total),
		(long long)atomic64_read(&cxl_xattr_perf_max_slots_scanned));
	pr_info("[CXL_XATTR_ARRAY_PERF] get_slots_scanned_total=%lld populate_slots_scanned_total=%lld invalidate_slots_scanned_total=%lld\n",
		(long long)gs, (long long)ps, (long long)is);
	pr_info("[CXL_XATTR_ARRAY_PERF] avg_slots_per_get=%lld avg_slots_per_populate=%lld avg_slots_per_invalidate=%lld\n",
		(long long)(g  > 0 ? gs / g  : 0),
		(long long)(p  > 0 ? ps / p  : 0),
		(long long)(iv > 0 ? is / iv : 0));
	pr_info("[CXL_XATTR_ARRAY_PERF] read_lock_wait_ns=%lld write_lock_wait_ns=%lld\n",
		(long long)read_lock_wait_ns,
		(long long)atomic64_read(&cxl_xattr_perf_write_lock_wait_ns));
	pr_info("[CXL_XATTR_ARRAY_PERF] flush_read_ns=%lld flush_write_ns=%lld\n",
		(long long)flush_read_ns,
		(long long)atomic64_read(&cxl_xattr_perf_flush_write_ns));
	pr_info("[CXL_XATTR_ARRAY_PERF] payload_validate_ns=%lld\n",
		(long long)payload_validate_ns);
	pr_info("[CXL_XATTR_ARRAY_PERF] read_lock_wait_ns_per_call=%lld flush_read_ns_per_call=%lld payload_validate_ns_per_call=%lld\n",
		(long long)(g > 0 ? read_lock_wait_ns / g : 0),
		(long long)(g > 0 ? flush_read_ns / g : 0),
		(long long)(g > 0 ? payload_validate_ns / g : 0));
	pr_info("[CXL_XATTR_ARRAY_PERF] local_read_join=%lld global_read_acquire=%lld local_write_wait=%lld\n",
		(long long)atomic64_read(&cxl_xattr_local_read_join),
		(long long)atomic64_read(&cxl_xattr_global_read_acquire),
		(long long)atomic64_read(&cxl_xattr_local_write_wait));
	pr_info("[CXL_XATTR_ARRAY_PERF] get_hit=%lld get_miss_empty=%lld get_miss_collision=%lld get_miss_bad_len=%lld get_miss_bad_payload=%lld get_lock_fail=%lld get_bytes_returned=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_get_hit),
		(long long)atomic64_read(&cxl_xattr_perf_get_miss_empty),
		(long long)atomic64_read(&cxl_xattr_perf_get_miss_collision),
		(long long)atomic64_read(&cxl_xattr_perf_get_miss_bad_len),
		(long long)atomic64_read(&cxl_xattr_perf_get_miss_bad_payload),
		(long long)atomic64_read(&cxl_xattr_perf_get_lock_fail),
		(long long)atomic64_read(&cxl_xattr_perf_get_bytes_returned));
	pr_info("[CXL_XATTR_ARRAY_PERF] lockfree_hit=%lld lockfree_giveup=%lld lockfree_large=%lld (single-cacheline lock-free read: hit / retry-exhausted->locked / large->locked)\n",
		(long long)atomic64_read(&cxl_xattr_perf_lockfree_hit),
		(long long)atomic64_read(&cxl_xattr_perf_lockfree_giveup),
		(long long)atomic64_read(&cxl_xattr_perf_lockfree_large));
	pr_info("[CXL_XATTR_ARRAY_PERF] remote_get_calls=%lld remote_get_hit=%lld (cross-MDT/OSP path; misses fall back to RPC)\n",
		(long long)atomic64_read(&cxl_xattr_perf_remote_get_calls),
		(long long)atomic64_read(&cxl_xattr_perf_remote_get_hit));
	pr_info("[CXL_XATTR_ARRAY_PERF] remote_get_hit_lma=%lld remote_get_hit_lov=%lld remote_get_hit_lmv=%lld (cross-MDT hits by kind)\n",
		(long long)atomic64_read(&cxl_xattr_perf_remote_get_hit_by_kind[CXL_XATTR_LMA]),
		(long long)atomic64_read(&cxl_xattr_perf_remote_get_hit_by_kind[CXL_XATTR_LOV]),
		(long long)atomic64_read(&cxl_xattr_perf_remote_get_hit_by_kind[CXL_XATTR_LMV]));
	/* read-offload getattr record: publish/serve counters. */
	pr_info("[CXL_XATTR_ARRAY_PERF] META getattr: publish_calls=%lld published=%lld serve_calls=%lld serve_hits=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_populate_by_kind[CXL_XATTR_GETATTR]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_published_by_kind[CXL_XATTR_GETATTR]),
		(long long)atomic64_read(&cxl_xattr_perf_get_by_kind[CXL_XATTR_GETATTR]),
		(long long)atomic64_read(&cxl_xattr_perf_remote_get_hit_by_kind[CXL_XATTR_GETATTR]));
	pr_info("[CXL_XATTR_ARRAY_PERF] DIRENT: publish_calls=%lld published=%lld bad_payload=%lld get_calls=%lld remote_hits=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_populate_by_kind[CXL_XATTR_DIRENT]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_published_by_kind[CXL_XATTR_DIRENT]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_bad_payload_by_kind[CXL_XATTR_DIRENT]),
		(long long)atomic64_read(&cxl_xattr_perf_get_by_kind[CXL_XATTR_DIRENT]),
		(long long)atomic64_read(&cxl_xattr_perf_remote_get_hit_by_kind[CXL_XATTR_DIRENT]));
	pr_info("[CXL_XATTR_ARRAY_PERF] get_by_kind_lma=%lld get_by_kind_lov=%lld get_by_kind_lmv=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_get_by_kind[CXL_XATTR_LMA]),
		(long long)atomic64_read(&cxl_xattr_perf_get_by_kind[CXL_XATTR_LOV]),
		(long long)atomic64_read(&cxl_xattr_perf_get_by_kind[CXL_XATTR_LMV]));
	pr_info("[CXL_XATTR_ARRAY_PERF] populate_published=%lld populate_collision_evict=%lld populate_lock_fail=%lld populate_bad_payload=%lld populate_bytes=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_populate_published),
		(long long)atomic64_read(&cxl_xattr_perf_populate_collision_evict),
		(long long)atomic64_read(&cxl_xattr_perf_populate_lock_fail),
		(long long)atomic64_read(&cxl_xattr_perf_populate_bad_payload),
		(long long)atomic64_read(&cxl_xattr_perf_populate_bytes));
	pr_info("[CXL_XATTR_ARRAY_PERF] populate_by_kind_lma=%lld populate_by_kind_lov=%lld populate_by_kind_lmv=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_populate_by_kind[CXL_XATTR_LMA]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_by_kind[CXL_XATTR_LOV]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_by_kind[CXL_XATTR_LMV]));
	pr_info("[CXL_XATTR_ARRAY_PERF] populate_published_by_kind_lma=%lld populate_published_by_kind_lov=%lld populate_published_by_kind_lmv=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_populate_published_by_kind[CXL_XATTR_LMA]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_published_by_kind[CXL_XATTR_LOV]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_published_by_kind[CXL_XATTR_LMV]));
	pr_info("[CXL_XATTR_ARRAY_PERF] populate_bad_payload_by_kind_lma=%lld populate_bad_payload_by_kind_lov=%lld populate_bad_payload_by_kind_lmv=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_populate_bad_payload_by_kind[CXL_XATTR_LMA]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_bad_payload_by_kind[CXL_XATTR_LOV]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_bad_payload_by_kind[CXL_XATTR_LMV]));
	pr_info("[CXL_XATTR_ARRAY_PERF] populate_cache_disabled_by_kind_lma=%lld populate_cache_disabled_by_kind_lov=%lld populate_cache_disabled_by_kind_lmv=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_populate_cache_disabled_by_kind[CXL_XATTR_LMA]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_cache_disabled_by_kind[CXL_XATTR_LOV]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_cache_disabled_by_kind[CXL_XATTR_LMV]));
	pr_info("[CXL_XATTR_ARRAY_PERF] populate_lock_fail_by_kind_lma=%lld populate_lock_fail_by_kind_lov=%lld populate_lock_fail_by_kind_lmv=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_populate_lock_fail_by_kind[CXL_XATTR_LMA]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_lock_fail_by_kind[CXL_XATTR_LOV]),
		(long long)atomic64_read(&cxl_xattr_perf_populate_lock_fail_by_kind[CXL_XATTR_LMV]));
	pr_info("[CXL_XATTR_ARRAY_PERF] invalidate_found=%lld invalidate_not_found=%lld invalidate_collision=%lld invalidate_lock_fail=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_invalidate_found),
		(long long)atomic64_read(&cxl_xattr_perf_invalidate_not_found),
		(long long)atomic64_read(&cxl_xattr_perf_invalidate_collision),
		(long long)atomic64_read(&cxl_xattr_perf_invalidate_lock_fail));
	pr_info("[CXL_XATTR_ARRAY_PERF] invalidate_by_kind_lma=%lld invalidate_by_kind_lov=%lld invalidate_by_kind_lmv=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_invalidate_by_kind[CXL_XATTR_LMA]),
		(long long)atomic64_read(&cxl_xattr_perf_invalidate_by_kind[CXL_XATTR_LOV]),
		(long long)atomic64_read(&cxl_xattr_perf_invalidate_by_kind[CXL_XATTR_LMV]));
	pr_info("[CXL_XATTR_ARRAY_PERF] slot_collision_valid_occupied=%lld slot_evictions=%lld slot_reuse_same_fid=%lld slot_reuse_different_fid=%lld\n",
		(long long)atomic64_read(&cxl_xattr_perf_slot_collision_valid_occupied),
		(long long)atomic64_read(&cxl_xattr_perf_slot_evictions),
		(long long)atomic64_read(&cxl_xattr_perf_slot_reuse_same_fid),
		(long long)atomic64_read(&cxl_xattr_perf_slot_reuse_different_fid));

}
EXPORT_SYMBOL(cxl_xattr_perf_log);

/*
 * Module parameter trigger: write '1' to dump the perf counters; write
 * '2' to dump and then reset. Reads always return 0 — this is a write-only
 * trigger so it does not perturb the counters when scraped.
 */
static int cxl_xattr_perf_dump_set(const char *val, const struct kernel_param *kp)
{
	unsigned int v;
	int rc = kstrtouint(val, 0, &v);

	if (rc)
		return rc;

	if (v == 0)
		return 0;

	cxl_xattr_perf_log();
	if (v >= 2)
		cxl_xattr_reset_stats();
	return 0;
}

static int cxl_xattr_perf_dump_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "0\n");
}

static const struct kernel_param_ops cxl_xattr_perf_dump_ops = {
	.set = cxl_xattr_perf_dump_set,
	.get = cxl_xattr_perf_dump_get,
};
module_param_cb(cxl_xattr_perf_dump, &cxl_xattr_perf_dump_ops, NULL, 0644);
MODULE_PARM_DESC(cxl_xattr_perf_dump,
		 "[CXL_XATTR_ARRAY] Write 1 to dump perf counters, 2 to dump+reset");

enum cxl_xattr_kind cxl_xattr_kind_for_name(const char *xattr_name)
{
	if (!xattr_name)
		return CXL_XATTR_MAX;
	if (strcmp(xattr_name, XATTR_NAME_LMA) == 0)
		return CXL_XATTR_LMA;
	if (strcmp(xattr_name, XATTR_NAME_LOV) == 0)
		return CXL_XATTR_LOV;
	if (strcmp(xattr_name, XATTR_NAME_LMV) == 0)
		return CXL_XATTR_LMV;

	return CXL_XATTR_MAX;
}
EXPORT_SYMBOL(cxl_xattr_kind_for_name);

/*
 * cxl_xattr_clflush_write - flush a region after a write.
 *
 * On real CXL (persistent memory): issues clflush per cache line + sfence
 * so that stores are visible to other nodes accessing the same physical memory.
 */
static inline void cxl_xattr_clflush_write(void *ptr, size_t size)
{
    flush_region_and_sfence(ptr, size);
}

static inline void cxl_xattr_clflush_write_nofence(void *ptr, size_t size)
{
	flush_region_internal(ptr, size);
}

static inline void cxl_xattr_write_fence(void)
{
	memory_sfence();
}

/*
 * cxl_xattr_clflush_read - evict stale cache lines before a read.
 *
 * On real CXL: issues clflush per cache line + lfence to force a fresh
 * load from the CXL device (required on non-cache-coherent interconnects).
 */
static inline void cxl_xattr_clflush_read(void *ptr, size_t size)
{
	invalidate_region(ptr, size);
}

/*
    * cxl_xattr_clflush_invalidate - flush and invalidate a region.
    *
    * Used on updates/deletes to ensure other nodes see the invalidation.
    * On real CXL: issues clflush per cache line + sfence + lfence.
*/
static inline void cxl_xattr_clflush_invalidate(void *ptr, size_t size)
{
	flush_region_internal(ptr, size);
	memory_sfence();
	invalidate_region(ptr, size);
}
/*
xattrs will be stored in CXL as a contiguous byte array. The layout of this array is as follows:

    [Header][Entry 0][Entry 1]...[Entry N-1]

The size of the CXL device is fixed:
    sudo daxctl list
    [
    {
        "chardev":"dax0.0",
        "size":137438953472,
        "target_node":4,
        "align":2097152,
        "mode":"devdax"
    }
    ]
However, there are other data structures being stored in CXL.
We need to reserve a fixed-size portion of the CXL deivce for the xattr array.
Given that we will be storing the xattrs within an entry of the CXL xattr array,
we need to ensure that the maximum size of the xattr payloads
(trusted.lov, trusted.lma, trusted.lmv) can fit within the reserved portion of the CXL device.

Determining Array Capacity
We must ensure this capacity meets the minimum cache-hit ratio required by your MDTs to maintain performance.

*/

/*
 * 512 bytes total: 8 cache lines.
 * First cacheline stores entry metadata only.
 * Remaining 7 cachelines store inline xattr payload.
 *
 * Locking is NOT stored inside this object. The logical lock is derived
 * from the array slot index:
 *
 *     group_idx = index / 512;
 *     lock_bit  = index % 512;
 *
 * Storing lock coordinates inside the CXL entry would be unsafe: if the
 * slot is reused, wiped, or silently corrupted, the in-entry lock fields
 * could disagree with the real slot position, causing an MDT to release
 * or acquire the wrong bit in a tract_lock_group. Keeping the lock
 * identity purely positional (a function of the slot index) avoids this
 * class of bug entirely.
 *
 * cxe_valid is NOT an access-control field. It only describes the data
 * state of this slot:
 *     cxe_valid = 1 -> valid/published xattr payload
 *     cxe_valid = 0 -> empty, invalid, or deleted slot
 *
 * Inter-node access control is provided by the per-entry TraCT
 * read/write lock implemented at the end of this file:
 *     cxl_xattr_get()        takes a read-lock
 *     cxl_xattr_populate()   takes a write-lock
 *     cxl_xattr_invalidate() takes a write-lock
 */
/*
 * Max payload that lives entirely inside cacheline 0
 * (cxe_inline).  Header is fid(16) + kind(4) + len(4) + valid(4) +
 * version(4) = 32 bytes, leaving 32 bytes of the 64-byte line for the
 * inline payload.  An entry whose payload is <= this is read lock-free via
 * the cxe_version seqcount (everything the reader needs is in one cacheline,
 * which the probe proved is the only cross-host-atomic granularity on this
 * CXL hardware).  Larger payloads spill to cxe_payload (lines 1..7) and stay
 * on the per-slot locked read path.
 */
#define CXL_XATTR_SINGLELINE_MAX 32U

/* bounded seqcount retries before falling back to the lock */
#define CXL_XATTR_LOCKFREE_MAX_TRIES 5

struct cxl_xattr_entry {
	/* --- cacheline 0: header + single-line inline payload --- */
	struct lu_fid cxe_fid;       /* 16 bytes: Unique Lustre object key */
	__u32         cxe_kind;      /* 4 bytes: LMA, LOV, or LMV classification */
	__u32         cxe_len;       /* 4 bytes: Actual byte size of the payload */
	__u32         cxe_valid;     /* 4 bytes: Validity state (1 = Valid, 0 = Invalid/Empty). */
	__u32         cxe_version;   /* 4 bytes: seqcount.  0 = never
				      * written (empty), even = stable, odd = write in
				      * progress.  Lets readers detect a torn mid-write
				      * snapshot of cacheline 0 without the per-slot lock. */
	__u8          cxe_inline[CXL_XATTR_SINGLELINE_MAX];
				     /* 32 bytes: payload for small
				      * entries, co-located with version in line 0 so a
				      * lock-free reader gets header+payload atomically. */

	/* Payload starts exactly at the 2nd cacheline boundary */
	char          cxe_payload[CXL_XATTR_INLINE_MAX]; /* 448 bytes inline data buffer. Total struct size = 512 bytes */
} __attribute__((aligned(64)));

/*
 * cxe_valid marks a published record. Writers update the version odd/even
 * under the slot lock. Small records can use a bounded version-checked read;
 * larger records use the locked path.
 */

#define CXL_XATTR_CACHE_MAGIC   0x43584c58 /* "CXLX" */
#define CXL_MAX_NODES           2          /* Maximum number of sharing MDT nodes */

/* TraCT Lock Group structure handling 512 logical locks
* The metric of 512 logical locks per group is entirely dictated
* by hardware cacheline geometry, not by the number of nodes in the cluster.
* keeping 512 logical locks per group is the mathematically optimal choice to avoid wasting CXL memory space.
*/

/*
 * Separate request and grant bitmaps track readers and writers.
 * Each node owns a cacheline-aligned row; writers require exclusive access.
 */

struct tract_lock_group {
    /* Reader state: many nodes may be granted read access together */
    __u64 read_req[CXL_MAX_NODES][8]     __attribute__((aligned(64)));
    __u64 read_granted[CXL_MAX_NODES][8] __attribute__((aligned(64)));

    /* Writer state: only one node (at most) can be granted write access at a time */
    __u64 write_req[CXL_MAX_NODES][8]     __attribute__((aligned(64)));
    __u64 write_granted[CXL_MAX_NODES][8] __attribute__((aligned(64)));

    __u64 alloc[8]                       __attribute__((aligned(64))); /* Bitmap tracking which locks are currently allocated (in use) */
};

struct cxl_xattr_array {
	/* Cache Geometry & Metadata Information */
	__u32 cxc_magic;              /* Magic signature verification */
	__u32 cxc_version;            /* Version configuration control */
	__u64 cxc_total_size;         /* Total reserved memory pool bytes */
	__u32 cxc_entry_size;         /* Active entry slot size (e.g., 512) */
	__u32 cxc_array_capacity;     /* Total entry slots available in the array */
	__u64 cxc_array_offset;       /* Byte offset where cxl_xattr_entry[0] starts */

	/* TraCT Global Coordination Layer Data */
	__u64 cxc_epoch;              /* Global round-robin fairness epoch counter */
	__u32 cxc_num_lock_groups;    /* Total lock groups instantiated (Capacity / 512) */

	/* Flexible array containing the lock structures needed to serialize entries */
	struct tract_lock_group cxc_lock_groups[];
} __attribute__((aligned(64)));

static inline void *xattr_array_off_to_ptr(size_t off)
{
	if (!off)
		return NULL;

	if (!fid_cxl_offset_is_valid(off))
		return NULL;

	return fid_cxl_offset_to_ptr(off);
}

static inline size_t xattr_array_ptr_to_off(const void *ptr)
{
	if (!ptr)
		return 0;

	return fid_cxl_ptr_to_offset((void *)ptr);
}

/* -----------------------------------------------------------------------
 *   - Eager fid_cxl_ensure_pool() (CXL allocator is lazy).
 *   - Cache disabled cleanly when CXL is not ready / not shared memory.
 *   - hdr->xattr_table_root is the persistent CXL root offset.
 *   - cxl_seq_lock(hdr) wraps cold-path root recovery/publication only.
 *   - Module-global pointer is published only after init + flush.
 *   - Init failure is non-fatal; backend fallback kicks in.
 *
* --------------------------------------------------------------------- */
#define CXL_XATTR_ARRAY_CAPACITY (1U << 24)  /* 16,777,216 (~8 GiB @ 512 B/slot) */

#define CXL_XATTR_ARRAY_VERSION   4U          /* on-CXL layout schema version
						* (3 = cxe_version +
						* cxe_inline in line 0; 4 = capacity
						* 1M -> 16M, which changes the array
						* geometry, so bump to force a clean
						* re-create instead of re-adopting the
						* old 1M array. bumped so stale persisted
						* arrays are re-initialized) */
#define CXL_XATTR_LOCKS_PER_GROUP 512U        /* tract_lock_group size   */

static struct cxl_xattr_array *cxl_xattr_array_ptr;
DEFINE_STATIC_SRCU(cxl_xattr_array_srcu);

static void cxl_xattr_array_clear_slot_headers(struct cxl_xattr_array *arr)
{
	u32 i;
	u32 capacity = arr->cxc_array_capacity;
	char *slots = (char *)arr + arr->cxc_array_offset;
	struct cxl_xattr_entry *e = NULL;

	pr_info("[CXL_XATTR_ARRAY]: slot-header clear begin: capacity=%u bytes_per_slot=%zu flush_bytes_per_slot=%u\n",
		capacity, sizeof(struct cxl_xattr_entry), CACHELINE_BYTES);

	for (i = 0; i < capacity; i++) {
		e = (struct cxl_xattr_entry *)(slots +
					     (u64)i * sizeof(struct cxl_xattr_entry));
		WRITE_ONCE(e->cxe_valid, 0);
		WRITE_ONCE(e->cxe_version, 0);
		cxl_xattr_clflush_write_nofence(e, CACHELINE_BYTES);
		if ((i & 0xfffU) == 0)
			cond_resched();
	}
	cxl_xattr_write_fence();
	pr_info("[CXL_XATTR_ARRAY]: slot-header clear done: cleared=%u flushed_mb=%llu\n",
		capacity,
		(unsigned long long)(((u64)capacity * CACHELINE_BYTES) >> 20));
}

/* -----------------------------------------------------------------------
 * Array root pointer + slot helper
 *
 * cxl_xattr_array_init() publishes the active CXL-resident array here after
 * the array header, lock groups, and slots have been fully initialized and
 * flushed. Until then, the hot paths treat a NULL pointer as "cache disabled"
 * and safely fall back to the backend xattr path.
 *
 * Lifetime note:
 * READ_ONCE() gives each operation a stable pointer snapshot, but it does
 * not by itself protect against teardown/unmap. cxl_xattr_array_fini() must
 * provide the real lifetime synchronization: first stop new users by
 * publishing NULL, then wait for any in-flight get/populate/invalidate calls
 * to finish before freeing or unmapping the array.
 * --------------------------------------------------------------------- */

static inline struct cxl_xattr_array *cxl_xattr_array_current(void)
{
	/* NON-CXL baseline: report the cache absent so every
	 * get/populate/invalidate falls back to OSD/RPC (stock behaviour). */
	if (!READ_ONCE(cxl_xattr_cache_enable))
		return NULL;
	return srcu_dereference(cxl_xattr_array_ptr, &cxl_xattr_array_srcu);
}
static inline bool cxl_xattr_array_layout_ok(struct cxl_xattr_array *arr);
static int  cxl_xattr_read_lock(struct cxl_xattr_array *arr, u32 index);
static void cxl_xattr_read_unlock(struct cxl_xattr_array *arr, u32 index);
static int  cxl_xattr_write_lock(struct cxl_xattr_array *arr, u32 index);
static void cxl_xattr_write_unlock(struct cxl_xattr_array *arr, u32 index);

static int cxl_xattr_local_locks_init(void);
static void cxl_xattr_local_locks_fini(void);
static inline u32 cxl_xattr_slot_index(const struct lu_fid *fid, enum cxl_xattr_kind kind, u32 capacity);

/* -----------------------------------------------------------------------
 * cxl_xattr_array_init / _fini
* --------------------------------------------------------------------- */
/*
 * Module-global runtime pointer. Published by cxl_xattr_array_init() after
 * the CXL-resident array has been fully initialized and flushed; nulled by
 * cxl_xattr_array_fini(). NULL means "cache disabled, use backend".
 */

int cxl_xattr_array_init(void)
{
    struct cxl_alloc_header *hdr;
	struct cxl_xattr_array *arr;
	size_t off;
	u32 capacity = CXL_XATTR_ARRAY_CAPACITY;
	u32 groups;
	u64 array_off;
	u64 total;

    fid_cxl_ensure_pool();

	if (!fid_cxl_ready() || !fid_cxl_is_shared_memory()) {
		WRITE_ONCE(cxl_xattr_array_ptr, NULL);
		pr_info("[CXL_XATTR_ARRAY]: init skipped: ready=%d shared=%d " "(backend fallback active)\n", fid_cxl_ready(), fid_cxl_is_shared_memory());
		return 0;
	}

    hdr = fid_cxl_base();

	if (!hdr) {
		WRITE_ONCE(cxl_xattr_array_ptr, NULL);
		return 0;
	}
	pr_info("[CXL_XATTR_ARRAY]: init start: hdr=%p pool_size=%zu next_free=%zu "
	"fld_cache_root=%zu seq_ctrl_root=%zu xattr_table_root=%zu "
	"fld_grant_root=%llu fld_seqcount_root=%llu\n",
	hdr, hdr->pool_size, hdr->next_free_offset,
	hdr->fld_cache_root, hdr->seq_ctrl_root, hdr->xattr_table_root,
	(unsigned long long)hdr->v2_reserved[0],
	(unsigned long long)hdr->v2_reserved[1]);

    cxl_seq_lock(hdr);
    /* Recovery: a previously-published array may already live at
	 * hdr->xattr_table_root. Adopt it only after strict validation. */

    off = READ_ONCE(hdr->xattr_table_root);

	if (off) {
		arr = fid_cxl_offset_to_ptr(off);
		groups = DIV_ROUND_UP(capacity, CXL_XATTR_LOCKS_PER_GROUP);

		if (arr &&
		    arr->cxc_magic == CXL_XATTR_CACHE_MAGIC &&
		    arr->cxc_version == CXL_XATTR_ARRAY_VERSION &&
		    arr->cxc_entry_size == sizeof(struct cxl_xattr_entry) &&
		    arr->cxc_entry_size == 512 &&
		    arr->cxc_array_capacity > 0 &&
		    arr->cxc_num_lock_groups ==
			    DIV_ROUND_UP(arr->cxc_array_capacity,
					 CXL_XATTR_LOCKS_PER_GROUP) &&
		    IS_ALIGNED(arr->cxc_array_offset, 64) &&
		    arr->cxc_array_offset +
			    (u64)arr->cxc_array_capacity *
			    arr->cxc_entry_size <= arr->cxc_total_size) {

			WRITE_ONCE(cxl_xattr_array_ptr, arr);
			cxl_seq_unlock(hdr);
			return 0;
		}

		/* Invalid root: wipe and create fresh. */
		WRITE_ONCE(hdr->xattr_table_root, 0);
		cxl_xattr_clflush_write(&hdr->xattr_table_root,
					sizeof(hdr->xattr_table_root));
	}
    /* Layout:
	 *   [tract_lock_group * groups]
	 *   * array_off is 512-byte aligned so each 512-byte slot is
	 * cacheline aligned. */

	groups = DIV_ROUND_UP(capacity, CXL_XATTR_LOCKS_PER_GROUP);
	array_off = ALIGN(sizeof(*arr) +
			  (u64)groups * sizeof(struct tract_lock_group),
			  512);
	total = ALIGN(array_off +
		      (u64)capacity * sizeof(struct cxl_xattr_entry),
		      512);

	pr_info("[CXL_XATTR_ARRAY]: raw allocation begin: total=%llu total_mb=%llu metadata_bytes=%llu capacity=%u\n",
		(unsigned long long)total, (unsigned long long)(total >> 20),
		(unsigned long long)array_off, capacity);
	arr = fid_cxl_alloc_uninit((size_t)total, 512);
	if (!arr) {
		WRITE_ONCE(cxl_xattr_array_ptr, NULL);
		cxl_seq_unlock(hdr);
		pr_err("[CXL_XATTR_ARRAY]: allocation failed: requested=%llu bytes "
       "(%llu MiB) capacity=%u pool_size=%zu next_free=%zu\n",
       (unsigned long long)total,
       (unsigned long long)(total >> 20),
       capacity, hdr->pool_size, hdr->next_free_offset);
		return 0;
	}
	pr_info("[CXL_XATTR_ARRAY]: raw allocation done : arr=%p \n", arr);

	pr_info("[CXL_XATTR_ARRAY]: layout request: capacity=%u entry_size=%zu "
	"inline_max=%u lock_groups=%u lock_group_size=%zu "
	"array_off=%llu total=%llu total_mb=%llu\n",
	capacity, sizeof(struct cxl_xattr_entry),
	CXL_XATTR_INLINE_MAX, groups,
	sizeof(struct tract_lock_group),
	(unsigned long long)array_off,
	(unsigned long long)total,
	(unsigned long long)(total >> 20));

	pr_info("[CXL_XATTR_ARRAY]: metadata init begin: bytes=%llu (slots not memset)\n",
		(unsigned long long)array_off);
	memset(arr, 0, (size_t)array_off);

	arr->cxc_magic          = CXL_XATTR_CACHE_MAGIC;
	arr->cxc_version        = CXL_XATTR_ARRAY_VERSION;
	arr->cxc_total_size     = total;
	arr->cxc_entry_size     = sizeof(struct cxl_xattr_entry);
	arr->cxc_array_capacity = capacity;
	arr->cxc_array_offset   = array_off;
	arr->cxc_epoch          = 0;
	arr->cxc_num_lock_groups = groups;

	cxl_xattr_clflush_write(arr, (size_t)array_off);
	pr_info("[CXL_XATTR_ARRAY]: metadata init done \n");
	cxl_xattr_array_clear_slot_headers(arr);

	off = fid_cxl_ptr_to_offset(arr);

	if (!off) {

        WRITE_ONCE(cxl_xattr_array_ptr, NULL);
        cxl_seq_unlock(hdr);
        return 0;
    }
	pr_info("[CXL_XATTR_ARRAY]: created: root_off=%zu arr=%p "
	"capacity=%u entry_size=%u total=%llu total_mb=%llu "
	"lock_groups=%u array_off=%llu slots_off=%llu slots_end=%llu "
	"pool_size=%zu next_free=%zu\n",
	off, arr,
	arr->cxc_array_capacity, arr->cxc_entry_size,
	(unsigned long long)arr->cxc_total_size,
	(unsigned long long)(arr->cxc_total_size >> 20),
	arr->cxc_num_lock_groups,
	(unsigned long long)arr->cxc_array_offset,
	(unsigned long long)(off + arr->cxc_array_offset),
	(unsigned long long)(off + arr->cxc_total_size),
	hdr->pool_size, hdr->next_free_offset);

	pr_info("[CXL_XATTR_ARRAY]: publishing root: off=%zu\n", off);

	WRITE_ONCE(hdr->xattr_table_root, off);
	cxl_xattr_clflush_write(&hdr->xattr_table_root,
				sizeof(hdr->xattr_table_root));

	WRITE_ONCE(cxl_xattr_array_ptr, arr);

	cxl_seq_unlock(hdr);
	return 0;
}
EXPORT_SYMBOL(cxl_xattr_array_init);

int cxl_xattr_table_init(void)
{
	int rc;

	rc = cxl_xattr_local_locks_init();
	if (rc)
		return rc;

	rc = cxl_xattr_array_init();
	if (rc) {
		cxl_xattr_local_locks_fini();
		return rc;
	}
	return 0;
}
EXPORT_SYMBOL(cxl_xattr_table_init);

/*
 * cxl_xattr_array_fini - detach this module instance from the runtime
 * pointer. The CXL-resident array is intentionally preserved (recoverable
 * via hdr->xattr_table_root on the next init).
 */
void cxl_xattr_array_fini(void)
{

	rcu_assign_pointer(cxl_xattr_array_ptr, NULL);
	synchronize_srcu(&cxl_xattr_array_srcu);
	pr_info("[CXL_XATTR_ARRAY]: fini: clearing runtime pointer only, "
	"CXL-resident array preserved for recovery\n");
}
EXPORT_SYMBOL(cxl_xattr_array_fini);

void cxl_xattr_table_fini(void)
{
	cxl_xattr_array_fini();
	cxl_xattr_local_locks_fini();
}
EXPORT_SYMBOL(cxl_xattr_table_fini);

/*
Validation notes
----------------
1. Validation should happen on both get() and populate()
2. Fo any validation of the xattr payload, we must ensure:
    if (len > CXL_XATTR_INLINE_MAX)
        return    --> skip CXL cache, use backend
    Do not partially cache large LOV/LMV payloads. That is how malformed layouts reach the client.
3. Per-kind validation:
    LOV:
        validate magic
        validate minimum length
        validate stripe_size != 0
        validate stripe_count > 0 and <= LOV_MAX_STRIPE_COUNT
        validate len is large enough for declared stripes
        validate first OST object id is not zero for normal V1/V3

    LMA:
        validate len >= sizeof(struct lustre_mdt_attrs)
        validate lma_self_fid == cache key FID

    LMV:
        validate magic
        validate minimum header length
        validate stripe_count is sane
        validate len >= header + stripe_count * sizeof(struct lu_fid)
*/

/* -----------------------------------------------------------------------
 * CXL xattr payload validator helpers
 * --------------------------------------------------------------------- */
/*
* cxl_xattr_fid_is_zero - helper to check if a lu_fid is all zeros (empty/invalid)
*/
static inline bool cxl_xattr_fid_is_zero(const struct lu_fid *fid)
{
	if (!fid)
		return true;

	return fid->f_seq == 0 && fid->f_oid == 0 && fid->f_ver == 0;
}

/*
* cxl_xattr_fid_equals - helper to compare two lu_fids for equality
*/
static inline bool cxl_xattr_fid_equals(const struct lu_fid *fid1, const struct lu_fid *fid2)
{
    if (!fid1 || !fid2)
        return false;

    return fid1->f_seq == fid2->f_seq &&
           fid1->f_oid == fid2->f_oid &&
           fid1->f_ver == fid2->f_ver;
}

/* -----------------------------------------------------------------------
* cxl_xattr_validate_lov_payload
* --------------------------------------------------------------------- */
/*
 * cxl_xattr_validate_lov_payload — TraCT §4.3 "do not return malformed
 * payload" gate for trusted.lov.  Called on every LOV payload that the
 * CXL cache would otherwise hand to the caller and on every LOV input
 * the cache would otherwise accept into a publish.
 *
 * Conservative on purpose: an unknown magic, sub-minimum length, zero
 * stripe size, or zero stripe count all force the caller (cxl_xattr_get
 * or cxl_xattr_populate) onto the safe-fallback path.  We deliberately
 * accept LOV_MAGIC_COMP_V1 / LOV_MAGIC_FOREIGN / LOV_MAGIC_SEL by magic
 * only — those carry their own internal headers that the backend
 * validates; we do not reproduce their full schema here, but we do
 * insist on a minimum payload length so a torn write cannot pass.
 *
 * Returns true if the payload is acceptable, false otherwise.
 */
static bool cxl_xattr_validate_lov_payload(const void *buf, size_t len)
{
	const struct lov_mds_md_v1 *lmm = buf;
	__u32 magic;

	if (!buf || len < sizeof(__u32))
		return false;

	magic = lmm->lmm_magic;
	switch (magic) {
	case LOV_MAGIC_V1:
	case LOV_MAGIC_V3: {
		const struct lov_ost_data_v1 *objs;
		__u32 hdr_sz;
		__u32 stripe_count;
		__u32 stripe_size;

		if (magic == LOV_MAGIC_V1) {
			hdr_sz = (__u32)sizeof(struct lov_mds_md_v1);
			if (len < hdr_sz)
				return false;
			objs = ((const struct lov_mds_md_v1 *)buf)->lmm_objects;
			stripe_count =
				((const struct lov_mds_md_v1 *)buf)->lmm_stripe_count;
			stripe_size  =
				((const struct lov_mds_md_v1 *)buf)->lmm_stripe_size;
		} else {
			hdr_sz = (__u32)sizeof(struct lov_mds_md_v3);
			if (len < hdr_sz)
				return false;
			objs = ((const struct lov_mds_md_v3 *)buf)->lmm_objects;
			stripe_count =
				((const struct lov_mds_md_v3 *)buf)->lmm_stripe_count;
			stripe_size  =
				((const struct lov_mds_md_v3 *)buf)->lmm_stripe_size;
		}
		if (stripe_size == 0)
			return false;
		if (stripe_count == 0 || stripe_count > LOV_MAX_STRIPE_COUNT)
			return false;
		/*
		 * Total payload must be large enough for the declared stripe
		 * vector.  This is the cheapest way to detect a truncated
		 * payload that was reused from a freed slot.
		 */
		if (len < (size_t)hdr_sz +
			    (size_t)stripe_count *
			    sizeof(struct lov_ost_data_v1))
			return false;
		/* First object id must be nonzero when stripes are present. */
		if (objs[0].l_ost_oi.oi.oi_id == 0 &&
		    objs[0].l_ost_oi.oi.oi_seq == 0)
			return false;
		return true;
	}
	case LOV_MAGIC_COMP_V1:
	case LOV_MAGIC_FOREIGN:
	case LOV_MAGIC_SEL:
		/*
		 * Composite / foreign / SEL layouts have their own internal
		 * schemas.  We only confirm the magic and a minimum length
		 * sufficient to hold the outer header word; deeper validation
		 * is performed by the backend (lod_verify_striping etc.) on
		 * the path that consumes the buffer.
		 */
		if (len < 2 * sizeof(__u32))
			return false;
		return true;
	default:
		return false;
	}
}

/* -----------------------------------------------------------------------
 * cxl_xattr_validate_lmv_payload
* --------------------------------------------------------------------- */
/*
* Accepted shapes:
 *   LMV_MAGIC_V1, LMV_MAGIC_STRIPE
 *       - len >= sizeof(struct lmv_mds_md_v1)
 *       - lmv_stripe_count > 0
 *       - len >= header + stripe_count * sizeof(struct lu_fid)
 *         (computed in size_t, with explicit overflow guard so a
 *          hostile/torn stripe_count cannot wrap and pass the bound)
 *       - every stripe FID is non-zero
 *
 *   LMV_MAGIC_FOREIGN
 *       - len >= sizeof(struct lmv_foreign_md)
 *       - lfm_length fits inside the supplied buffer
 *         (header + lfm_length must not exceed len, again checked in
 *          a way that cannot wrap)
 *
 * Anything else -> false (unknown magic / truncated payload / torn
 * write reused from a freed slot).
 *
 * Returns true if the payload is acceptable, false otherwise.
 * --------------------------------------------------------------------- */
/*
 * Report LMV validation failures when cxl_xattr_perf_debug is enabled.
 * The reason and value identify the failed length, magic or stripe check.
 */
static inline void cxl_lmv_reject(const char *why, __u32 magic, size_t len,
				  size_t val, __u32 stripe_count)
{
	if (static_branch_unlikely(&cxl_xattr_perf_key))
		pr_info("[CXL_LMV_VALIDATE] reject (%s) magic=0x%x len=%zu val=%zu stripe_count=%u\n",
			why, magic, len, val, stripe_count);
}

static bool cxl_xattr_validate_lmv_payload(const void *buf, size_t len)
{
    const struct lmv_mds_md_v1 *lmv = buf;
    __u32 magic;

    if (!buf || len < sizeof(__u32))
        return false;

    magic = lmv->lmv_magic;
    switch (magic) {
    case LMV_MAGIC_V1:
    case LMV_MAGIC_STRIPE: {

        const size_t hdr_sz = sizeof(struct lmv_mds_md_v1);
        const size_t fid_sz = sizeof(struct lu_fid);
        __u32 stripe_count;
        size_t need;
        __u32 i;

        if (len < hdr_sz) {
			cxl_lmv_reject("truncated header", magic, len, hdr_sz, 0);
			return false;
		}

        stripe_count = lmv->lmv_stripe_count;
        if (stripe_count == 0) {
            cxl_lmv_reject("stripe_count==0", magic, len, hdr_sz, 0);
            return false;
        }

        if ((size_t)stripe_count > (SIZE_MAX - hdr_sz) / fid_sz)
			return false;

        need = hdr_sz + (size_t)stripe_count * fid_sz;
        if (len < need) {
            cxl_lmv_reject("truncated fid array", magic, len, need, stripe_count);
            return false;
        }

        for (i = 0; i < stripe_count; i++) {
            if (cxl_xattr_fid_is_zero(&lmv->lmv_stripe_fids[i])) {
				cxl_lmv_reject("zero stripe fid", magic, len, i, stripe_count);
				return false;
            }
        }
        return true;
    }
    case LMV_MAGIC_FOREIGN: {
        const struct lmv_foreign_md *lfm = buf;
		const size_t hdr_sz = sizeof(struct lmv_foreign_md);

        if (len < hdr_sz) {
            cxl_lmv_reject("foreign: truncated header", magic, len, hdr_sz, 0);
            return false;
        }

        if ((size_t)lfm->lfm_length > len - hdr_sz) {
            cxl_lmv_reject("foreign: bad lfm_length", magic, len, lfm->lfm_length, 0);
            return false;
        }
        return true;
    }
    default:
        cxl_lmv_reject("unknown magic", magic, len, 0, 0);
        return false;
    }
}

/* -----------------------------------------------------------------------
* cxl_xattr_validate_lma_payload
* --------------------------------------------------------------------- */
/*
 * Validate the LMA payload against its cache key. The buffer must contain
 * a complete struct lustre_mdt_attrs. The key must exist, and lma_self_fid
 * must be nonzero and equal to key_fid.
 */
static bool cxl_xattr_validate_lma_payload(const void *buf, size_t len, const struct lu_fid *key_fid)
{
    const struct lustre_mdt_attrs *lma = buf;

    if (!buf || !key_fid)
        return false;

    if (len < sizeof(struct lustre_mdt_attrs))
        return false;

    if (cxl_xattr_fid_is_zero(&lma->lma_self_fid))
        return false;

    if (!cxl_xattr_fid_equals(&lma->lma_self_fid, key_fid))
        return false;

    return true;
}

/*
 * Validate a getattr record: exact size + magic + self-FID match.
 * The FID check guards against a slot collision returning another object's
 * record (the read path also checks cxe_fid, this is defence in depth).
 */
static bool cxl_xattr_validate_getattr_payload(const void *buf, size_t len,
					       const struct lu_fid *key_fid)
{
	const struct cxl_meta_rec *r = buf;

	if (len != sizeof(*r))
		return false;
	if (r->cmr_magic != CXL_META_REC_MAGIC)
		return false;
	if (key_fid && !cxl_xattr_fid_equals(&r->cmr_fid, key_fid))
		return false;
	return true;
}

/*
 * Validate a directory-entry record (kind CXL_XATTR_DIRENT):
 * exact fixed-size payload, expected magic, bounded component name, non-zero
 * parent/child FIDs, and no slash in the length-delimited name. cxl_dirent_get
 * re-verifies (dir_fid, name) on read so a bad or colliding record degrades to
 * a clean miss, never a wrong FID.
 */
static bool cxl_xattr_validate_dirent_payload(const void *buf, size_t len)
{
	const struct cxl_dirent_rec *dirent_rec = buf;
	unsigned int i;

	if (!buf || len != sizeof(*dirent_rec))
		return false;
	if (dirent_rec->cdr_magic != CXL_DIRENT_REC_MAGIC)
		return false;
	if (dirent_rec->cdr_namelen == 0 ||
	    dirent_rec->cdr_namelen > CXL_DIRENT_NAME_MAX)
		return false;
	if (cxl_xattr_fid_is_zero(&dirent_rec->cdr_dir_fid) ||
	    cxl_xattr_fid_is_zero(&dirent_rec->cdr_child_fid))
		return false;

	for (i = 0; i < dirent_rec->cdr_namelen; i++) {
		if (dirent_rec->cdr_name[i] == '/')
			return false;
	}

	return true;
}

static bool cxl_xattr_validate_payload(enum cxl_xattr_kind kind, const struct lu_fid *key_fid, const void *buf, size_t len)
{
    if (!buf || len == 0)
		return false;

    if (len > CXL_XATTR_INLINE_MAX)
		return false;

	switch (kind) {
	case CXL_XATTR_LOV:
		return cxl_xattr_validate_lov_payload(buf, len);
	case CXL_XATTR_LMV:
		return cxl_xattr_validate_lmv_payload(buf, len);
	case CXL_XATTR_LMA:
		return cxl_xattr_validate_lma_payload(buf, len, key_fid);
	case CXL_XATTR_GETATTR:
		return cxl_xattr_validate_getattr_payload(buf, len, key_fid);
	case CXL_XATTR_DIRENT:
		return cxl_xattr_validate_dirent_payload(buf, len);
	default:
		return false;
	}
}

/*
 * cxl_xattr_array_slot - return the address of the i-th cxl_xattr_entry.
 * CRITICAL: We need to easily get the address of any slot in the array based
 * on its index, so we can read/write entries and their payloads.
 *
 * Slots live at arr + cxc_array_offset, each cxc_entry_size bytes wide.
 * The caller must validate:
 *
 *   arr != NULL
 *   i < arr->cxc_array_capacity
 *   arr->cxc_entry_size == sizeof(struct cxl_xattr_entry)
 *   arr->cxc_array_offset is valid/aligned
 *
 * According to my logic every entry (slot) in the array should be 512 bytes
 *  (1 cache line for metadata + 7 cache lines for payload),
 *  so cxc_entry_size should be sizeof(struct cxl_xattr_entry) which is 512 bytes.
 *  The offset should be aligned to 512 bytes as well, so that each entry starts
 *  at a cache line limit.
 */
static inline struct cxl_xattr_entry *
cxl_xattr_array_slot(struct cxl_xattr_array *arr, u32 i)
{
    char *base = (char *)arr;

    return (struct cxl_xattr_entry *)(base + arr->cxc_array_offset + (size_t)i * arr->cxc_entry_size);
}
/*
* cxl_xattr_array_layout_ok - sanity check for the array layout parameters.
*/
static inline bool cxl_xattr_array_layout_ok(struct cxl_xattr_array *arr)
{
	u64 end;

	if (!arr)
		return false;
	if (arr->cxc_magic != CXL_XATTR_CACHE_MAGIC)
		return false;
	if (arr->cxc_version != CXL_XATTR_ARRAY_VERSION)
		return false;
	if (arr->cxc_entry_size != sizeof(struct cxl_xattr_entry) ||
	    arr->cxc_entry_size != 512)
		return false;
	if (arr->cxc_array_capacity == 0)
		return false;
	if (!IS_ALIGNED(arr->cxc_array_offset, 64))
		return false;
	if (arr->cxc_num_lock_groups !=
	    DIV_ROUND_UP(arr->cxc_array_capacity, CXL_XATTR_LOCKS_PER_GROUP))
		return false;

	end = arr->cxc_array_offset +
	      (u64)arr->cxc_array_capacity * arr->cxc_entry_size;
	if (end > arr->cxc_total_size)
		return false;

	return true;
}

/*
 * Monotonic reset generation, bumped once per *successful* array clear. The
 * cxl_xattr_array_reset knob's .get returns it so a test can confirm a write
 * actually took effect (read gen, write 1, re-read -- it must increment)
 * WITHOUT grepping dmesg (which can return a stale prior-run line). A skipped
 * clear (cache disabled / invalid array) does NOT bump it, so the test detects
 * the no-op. Module-global, not CXL-resident: it only needs to be monotonic
 * within one module load, which is all the confirm requires.
 */
static atomic_t cxl_xattr_array_reset_gen = ATOMIC_INIT(0);

/* -----------------------------------------------------------------------
 * cxl_xattr_array_clear - TEST/DEBUG: logically empty the whole array.
 *
 * Marks every slot empty (cxe_valid = 0, cxe_version = 0) and flushes
 * cacheline 0 of each slot. The persistent payload bytes are left as-is;
 * cxe_valid = 0 is what makes a slot "empty" to every reader, so this is a
 * fast logical wipe (touches 64 B/slot, not the full 512 B).
 *
 * Why this exists: the array lives in CXL and is *persisted* across module
 * reloads (cxl_xattr_array_init() re-attaches a valid array, it does not
 * wipe it). Entries from prior benchmark runs therefore accumulate and,
 * because the slot index is direct-mapped (collision -> eviction), they can
 * evict the entries the current run publishes. Clearing between runs keeps
 * each measurement on a clean array.
 *
 * Caveats: this does NOT take the per-slot write locks, so it must only be
 * run while the filesystem is quiescent (between runs). It flushes one
 * cacheline per slot (capacity flushes), which is cheap but not free.
 * --------------------------------------------------------------------- */
static void cxl_xattr_array_clear(void)
{
	struct cxl_xattr_array *arr;
	struct cxl_xattr_entry *e = NULL;
	u32 i, capacity;
	int sidx;

	sidx = srcu_read_lock(&cxl_xattr_array_srcu);
	arr = cxl_xattr_array_current();
	if (!arr || !cxl_xattr_array_layout_ok(arr)) {
		srcu_read_unlock(&cxl_xattr_array_srcu, sidx);
		pr_info("[CXL_XATTR_ARRAY] reset skipped: cache disabled or array absent/invalid\n");
		return;
	}

	capacity = arr->cxc_array_capacity;
	for (i = 0; i < capacity; i++) {
		e = cxl_xattr_array_slot(arr, i);
		WRITE_ONCE(e->cxe_valid, 0);
		WRITE_ONCE(e->cxe_version, 0);
		/* flush line 0 only (holds cxe_valid/version); fence once below. */
		cxl_xattr_clflush_write_nofence(e, 64);
		/* capacity is ~1M; yield periodically (safe under SRCU read
		 * section + process context) to avoid hogging the CPU. */
		if ((i & 0xFFFU) == 0)
			cond_resched();
	}
	if (e)
		cxl_xattr_clflush_write(e, 64); /* trailing sfence for the batch */

	srcu_read_unlock(&cxl_xattr_array_srcu, sidx);
	/* bump only on a real clear, so a test reading the gen can tell a wipe
	 * that took from one that silently skipped/never reached the node. */
	atomic_inc(&cxl_xattr_array_reset_gen);
	pr_info("[CXL_XATTR_ARRAY] reset: cleared %u slots (cxe_valid=0) gen=%u\n",
		capacity, atomic_read(&cxl_xattr_array_reset_gen));
}

/*
 * Module-param trigger: write '1' to the cxl_xattr_array_reset knob to empty
 * the array (test/debug). Reads return the reset generation (bumped per
 * successful clear) so a test can confirm a write took effect; reading never
 * triggers a wipe.
 */
static int cxl_xattr_array_reset_set(const char *val, const struct kernel_param *kp)
{
	unsigned int v;
	int rc = kstrtouint(val, 0, &v);

	if (rc)
		return rc;
	if (v == 0)
		return 0;

	cxl_xattr_array_clear();
	return 0;
}

static int cxl_xattr_array_reset_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n",
			 atomic_read(&cxl_xattr_array_reset_gen));
}

static const struct kernel_param_ops cxl_xattr_array_reset_ops = {
	.set = cxl_xattr_array_reset_set,
	.get = cxl_xattr_array_reset_get,
};
module_param_cb(cxl_xattr_array_reset, &cxl_xattr_array_reset_ops, NULL, 0644);
MODULE_PARM_DESC(cxl_xattr_array_reset,
		 "[CXL_XATTR_ARRAY] Write 1 to empty every slot (test/debug; run while FS quiescent); read returns the reset generation");

/* -----------------------------------------------------------------------
 * cxl_xattr_get
* --------------------------------------------------------------------- */
/*
 * Look up the slot selected by the FID/kind hash and validate its key,
 * validity, length and payload. Return the payload length on a hit,
 * -EINVAL for invalid arguments, -ENOENT for a miss or unusable entry,
 * or -ERANGE when the supplied output buffer is too small.
 */
/*
 * Shared get worker.
 *
 * @owned: true when the caller is the owning MDT reading its own object
 * (the local mdd/mdt path). Only the owner ever writes an object's slot
 * (owner-partitioned writes), so the owner's CPU cache is always coherent
 * with that object's latest value -- we can skip the cross-host invalidate
 * (clflush_read) and serve the read at CPU-cache speed.
 *
 * @owned == false is the cross-host (OSP) path: another MDT may have just
 * published this slot, so we must invalidate local lines before reading.
 */
static int __cxl_xattr_get(const struct lu_fid *fid, enum cxl_xattr_kind kind,
			   void *buf, size_t buflen, bool owned)
{
	struct cxl_xattr_array *arr;
	struct cxl_xattr_entry *e;
	int srcu_idx;

	u64 t0, t1;
	u32 idx, len;
	int rc;
	const void *src;	/* payload source (inline or cxe_payload) */

	if (!fid || kind >= CXL_XATTR_MAX || cxl_xattr_fid_is_zero(fid))
		return -EINVAL;

	cxl_xattr_perf_inc(&cxl_xattr_perf_get_calls);
	cxl_xattr_perf_inc(&cxl_xattr_perf_get_by_kind[kind]);
	if (!owned)
		cxl_xattr_perf_inc(&cxl_xattr_perf_remote_get_calls);

	srcu_idx = srcu_read_lock(&cxl_xattr_array_srcu);

    arr = cxl_xattr_array_current();
    if (!arr || !cxl_xattr_array_layout_ok(arr)) {
		cxl_xattr_perf_inc(&cxl_xattr_perf_fallbacks);
        cxl_xattr_perf_inc(&cxl_xattr_perf_misses);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
        return -ENOENT;
    }

	idx = cxl_xattr_slot_index(fid, kind, arr->cxc_array_capacity);
   	e = cxl_xattr_array_slot(arr, idx);

	/*
	 * Small payloads and their validation fields fit in cacheline zero.
	 * Try a bounded version-checked snapshot without the slot read lock.
	 * Large payloads and exhausted retries use the locked path. Writers
	 * maintain the version counter whether or not this read path is enabled.
	 */
	if (READ_ONCE(cxl_xattr_lockfree_enable)) {
		u8 snap[CXL_XATTR_SINGLELINE_MAX] __aligned(8);
		struct lu_fid sfid;
		u32 v1, v2, skind, slen, svalid;
		int tries = 0;

retry_lockfree:
		if (!owned)
			cxl_xattr_clflush_read(e, CACHELINE_BYTES);
		v1 = READ_ONCE(e->cxe_version);
		if (v1 & 1u) {				/* writer mid-update */
			if (++tries < CXL_XATTR_LOCKFREE_MAX_TRIES) {
				cpu_relax();
				goto retry_lockfree;
			}
			cxl_xattr_perf_inc(&cxl_xattr_perf_lockfree_giveup);
			goto locked_read;		/* let the locked path serve it */
		}
		if (v1 == 0) {				/* never written -> empty */
			cxl_xattr_perf_inc(&cxl_xattr_perf_get_miss_empty);
			srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
			return -ENOENT;
		}

		/*
		 * seqcount discipline: the version load must be ordered before
		 * the snapshot loads, and the snapshot loads before the re-load
		 * of the version, or the compiler/CPU could pull a field from
		 * outside the [v1, v2] window.  smp_rmb() is the read-barrier the
		 * kernel seqlock uses here (a compiler barrier on x86).
		 */
		smp_rmb();
		sfid   = e->cxe_fid;
		skind  = e->cxe_kind;
		slen   = e->cxe_len;
		svalid = e->cxe_valid;
		memcpy(snap, e->cxe_inline, sizeof(snap));
		smp_rmb();

		if (!owned)
			cxl_xattr_clflush_read(e, CACHELINE_BYTES);
		v2 = READ_ONCE(e->cxe_version);
		if (v2 != v1) {				/* generation moved during read */
			if (++tries < CXL_XATTR_LOCKFREE_MAX_TRIES) {
				cpu_relax();
				goto retry_lockfree;
			}
			cxl_xattr_perf_inc(&cxl_xattr_perf_lockfree_giveup);
			goto locked_read;
		}

		/* stable snapshot from a single generation */
		if (svalid != 1 || skind != (u32)kind ||
		    !cxl_xattr_fid_equals(&sfid, fid)) {
			cxl_xattr_perf_inc(svalid != 1 ?
				&cxl_xattr_perf_get_miss_empty :
				&cxl_xattr_perf_get_miss_collision);
			srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
			return -ENOENT;
		}
		if (slen == 0) {
			cxl_xattr_perf_inc(&cxl_xattr_perf_get_miss_bad_len);
			srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
			return -ENOENT;
		}
		if (slen > CXL_XATTR_SINGLELINE_MAX) {
			/* large entry: payload is in lines 1..7, not in the
			 * single-line snapshot -> serve via the locked path. */
			cxl_xattr_perf_inc(&cxl_xattr_perf_lockfree_large);
			goto locked_read;
		}
		if (!cxl_xattr_validate_payload(kind, fid, snap, slen)) {
			cxl_xattr_perf_inc(&cxl_xattr_perf_get_miss_bad_payload);
			srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
			return -ENOENT;
		}

		/* hit, served lock-free from the single-line snapshot */
		cxl_xattr_perf_inc(&cxl_xattr_perf_get_hit);
		cxl_xattr_perf_inc(&cxl_xattr_perf_lockfree_hit);
		if (!owned) {
			cxl_xattr_perf_inc(&cxl_xattr_perf_remote_get_hit);
			cxl_xattr_perf_inc(&cxl_xattr_perf_remote_get_hit_by_kind[kind]);
		}
		if (!buf) {
			atomic64_add(slen, &cxl_xattr_perf_get_bytes_returned);
			srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
			return (int)slen;
		}
		if (buflen < slen) {
			srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
			return -ERANGE;
		}
		memcpy(buf, snap, slen);
		atomic64_add(slen, &cxl_xattr_perf_get_bytes_returned);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
		return (int)slen;
	}

locked_read:
	t0 = cxl_xattr_perf_ts();
	rc = cxl_xattr_read_lock(arr, idx);
	t1 = cxl_xattr_perf_ts();
	cxl_xattr_perf_acc_ns_gated(&cxl_xattr_perf_read_lock_wait_ns, t0, t1);
	if (rc) {
		cxl_xattr_perf_inc(&cxl_xattr_perf_get_lock_fail);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
		return -ENOENT;
	}
	if (!owned) {
		t0 = cxl_xattr_perf_ts();
		cxl_xattr_clflush_read(e, CACHELINE_BYTES);
		t1 = cxl_xattr_perf_ts();
		cxl_xattr_perf_acc_ns_gated(&cxl_xattr_perf_flush_read_ns, t0, t1);
	}

	 /* Different FID hashed here -> cache miss (LRU collision policy). */
	if (e->cxe_valid != 1 ||
		e->cxe_kind  != (u32)kind ||
		!cxl_xattr_fid_equals(&e->cxe_fid, fid)) {
			if (e->cxe_valid != 1)
			cxl_xattr_perf_inc(&cxl_xattr_perf_get_miss_empty);
		else
			cxl_xattr_perf_inc(&cxl_xattr_perf_get_miss_collision);
		cxl_xattr_read_unlock(arr, idx);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
		return -ENOENT;
	}

	len = e->cxe_len;
	if (len == 0 || len > CXL_XATTR_INLINE_MAX) {
		cxl_xattr_perf_inc(&cxl_xattr_perf_get_miss_bad_len);
		cxl_xattr_read_unlock(arr, idx);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
		return -ENOENT;
	}

	/* payload source: inline (line 0) for small entries,
	 * cxe_payload (lines 1..7) for large ones. */
	src = (len <= CXL_XATTR_SINGLELINE_MAX) ?
		(const void *)e->cxe_inline : (const void *)e->cxe_payload;

	/* Large entries: the header flush above did not cover lines 1..7, so
	 * invalidate the payload lines before reading them (cross-host case).
	 * Small entries are already fresh from the line-0 flush. */
	if (!owned && len > CXL_XATTR_SINGLELINE_MAX) {
		t0 = cxl_xattr_perf_ts();
		cxl_xattr_clflush_read(e->cxe_payload, len);
		t1 = cxl_xattr_perf_ts();
		cxl_xattr_perf_acc_ns_gated(&cxl_xattr_perf_flush_read_ns, t0, t1);
	}
	t0 = cxl_xattr_perf_ts();
	rc = cxl_xattr_validate_payload(kind, fid, src, len);
	t1 = cxl_xattr_perf_ts();
	cxl_xattr_perf_acc_ns_gated(&cxl_xattr_perf_payload_validate_ns, t0, t1);
	if (!rc) {
		cxl_xattr_perf_inc(&cxl_xattr_perf_get_miss_bad_payload);
		cxl_xattr_read_unlock(arr, idx);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
		return -ENOENT;
	}

	cxl_xattr_perf_inc(&cxl_xattr_perf_get_hit);
	if (!owned) {
		cxl_xattr_perf_inc(&cxl_xattr_perf_remote_get_hit);
		cxl_xattr_perf_inc(&cxl_xattr_perf_remote_get_hit_by_kind[kind]);
	}

	if (!buf){
		atomic64_add(len, &cxl_xattr_perf_get_bytes_returned);
		cxl_xattr_read_unlock(arr, idx);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
		return (int)len;
	}
	if (buflen < len) {
		cxl_xattr_read_unlock(arr, idx);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
		return -ERANGE;
	}

	memcpy(buf, src, len);
	atomic64_add(len, &cxl_xattr_perf_get_bytes_returned);
	cxl_xattr_read_unlock(arr, idx);
	srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
	return (int)len;

}

/*
 * Local read: the owning MDT reading its own object. Skips the cross-host
 * invalidate (owner-partitioned writes => the owner's cache is authoritative).
 */
int cxl_xattr_get(const struct lu_fid *fid, enum cxl_xattr_kind kind,
		  void *buf, size_t buflen)
{
	return __cxl_xattr_get(fid, kind, buf, buflen, true);
}
EXPORT_SYMBOL(cxl_xattr_get);

/*
 * Cross-host read for the OSP cross-MDT path: the value was
 * published by another MDT, so invalidate local lines before reading. Lets a
 * remote xattr be served from the shared pool instead of an OUT_XATTR_GET RPC.
 */
int cxl_xattr_get_remote(const struct lu_fid *fid, enum cxl_xattr_kind kind,
			 void *buf, size_t buflen)
{
	return __cxl_xattr_get(fid, kind, buf, buflen, false);
}
EXPORT_SYMBOL(cxl_xattr_get_remote);

/*
 * Read-offload record wrappers.
 *
 * cxl_meta_populate(): owner publish. Reuses cxl_xattr_populate() with kind
 *   CXL_XATTR_GETATTR, so the existing seqlock write protocol and the per-kind
 *   counters (populate_by_kind[GETATTR], populate_published_by_kind[GETATTR])
 *   apply unchanged. Returns whatever cxl_xattr_populate() returns (0 on
 *   success or safe-skip).
 * cxl_meta_get(): non-owner read. Reuses the cross-host read path (owned=false:
 *   invalidate-then-read) so a record published by the owner MDT is seen. The
 *   ~112 B record exceeds the single-cacheline lock-free threshold, so this
 *   takes the locked read path -- still far cheaper than the owner RPC it
 *   replaces. Returns 0 on a validated hit, -ENOENT on miss, <0 on error.
 *   Counters get_by_kind[GETATTR] / remote_get_hit_by_kind[GETATTR] track it.
 */
int cxl_meta_populate(const struct lu_fid *fid, const struct cxl_meta_rec *rec)
{
	if (!fid || !rec)
		return -EINVAL;
	return cxl_xattr_populate(fid, CXL_XATTR_GETATTR, rec, sizeof(*rec), 0);
}
EXPORT_SYMBOL(cxl_meta_populate);

int cxl_meta_get(const struct lu_fid *fid, struct cxl_meta_rec *rec)
{
	int rc;

	if (!fid || !rec)
		return -EINVAL;
	rc = __cxl_xattr_get(fid, CXL_XATTR_GETATTR, rec, sizeof(*rec), false);
	if (rc == (int)sizeof(*rec))
		return 0;
	return rc < 0 ? rc : -ENOENT;
}

/*
 * -------- directory-entry resolution records ------------------
 *
 * (dir_FID, name) -> child_FID, keyed under a pseudo-FID hashed from the pair
 * with kind CXL_XATTR_DIRENT, reusing the flat-array populate/get/invalidate.
 * The record re-stores (dir_FID, name) so a pseudo-FID hash collision is caught
 * on read -> a clean miss (RPC fallback), never a wrong FID.
 */
static void cxl_dirent_pseudo_fid(const struct lu_fid *dir_fid,
				  const char *name, unsigned int namelen,
				  struct lu_fid *out)
{
	u64 h = dir_fid->f_seq * GOLDEN_RATIO_64;
	unsigned int i;

	h ^= ((u64)dir_fid->f_oid << 32) | dir_fid->f_ver;
	for (i = 0; i < namelen; i++)
		h = (h ^ (unsigned char)name[i]) * GOLDEN_RATIO_64;
	/* populate both f_seq and f_oid -- the array hash mixes both */
	out->f_seq = h;
	out->f_oid = (__u32)(h >> 32) ^ (namelen * 2654435761u);
	out->f_ver = 0;
}

int cxl_dirent_populate(const struct lu_fid *dir_fid, const char *name,
			unsigned int namelen, const struct lu_fid *child_fid)
{
	struct cxl_dirent_rec rec;
	struct lu_fid pfid;
	int rc;

	if (!dir_fid || !name || !child_fid ||
	    namelen == 0 || namelen > CXL_DIRENT_NAME_MAX)
		return -EINVAL;

	memset(&rec, 0, sizeof(rec));
	rec.cdr_magic     = CXL_DIRENT_REC_MAGIC;
	rec.cdr_namelen   = namelen;
	rec.cdr_dir_fid   = *dir_fid;
	rec.cdr_child_fid = *child_fid;
	memcpy(rec.cdr_name, name, namelen);

	cxl_dirent_pseudo_fid(dir_fid, name, namelen, &pfid);

	rc = cxl_xattr_populate(&pfid, CXL_XATTR_DIRENT, &rec, sizeof(rec), 0);
	return rc;
}
EXPORT_SYMBOL(cxl_dirent_populate);

int cxl_dirent_get(const struct lu_fid *dir_fid, const char *name,
		   unsigned int namelen, struct lu_fid *child_fid)
{
	struct cxl_dirent_rec rec;
	struct lu_fid pfid;
	int rc;

	if (!dir_fid || !name || !child_fid ||
	    namelen == 0 || namelen > CXL_DIRENT_NAME_MAX)
		return -EINVAL;

	cxl_dirent_pseudo_fid(dir_fid, name, namelen, &pfid);
	/* non-owner cross-host read (invalidate-first), like cxl_meta_get */
	rc = __cxl_xattr_get(&pfid, CXL_XATTR_DIRENT, &rec, sizeof(rec), false);
	if (rc != (int)sizeof(rec))
		return rc < 0 ? rc : -ENOENT;

	/* defend against a pseudo-FID hash collision */
	if (rec.cdr_magic != CXL_DIRENT_REC_MAGIC ||
	    rec.cdr_namelen != namelen ||
	    !lu_fid_eq(&rec.cdr_dir_fid, dir_fid) ||
	    memcmp(rec.cdr_name, name, namelen) != 0)
		return -ENOENT;

	*child_fid = rec.cdr_child_fid;
	return 0;
}
EXPORT_SYMBOL(cxl_dirent_get);

void cxl_dirent_invalidate(const struct lu_fid *dir_fid, const char *name,
			   unsigned int namelen)
{
	struct lu_fid pfid;

	if (!dir_fid || !name || namelen == 0 || namelen > CXL_DIRENT_NAME_MAX)
		return;
	cxl_dirent_pseudo_fid(dir_fid, name, namelen, &pfid);
	cxl_xattr_invalidate(&pfid, CXL_XATTR_DIRENT);
}
EXPORT_SYMBOL(cxl_dirent_invalidate);

/*
 * Resolve ONE path component through a possibly-striped dir.
 * If dir_fid is a DNE2 striped directory (its LMV is published in CXL), hash the
 * name to a stripe and look the entry up under that stripe's FID; otherwise look
 * it up under dir_fid directly (the unstriped-directory path). Mirrors the
 * client's stripe routing (lsm_name_to_stripe_info -> lmv_name_to_stripe_index).
 */
static int cxl_dirent_walk_one(const struct lu_fid *dir_fid,
			       const char *name, unsigned int namelen,
			       struct lu_fid *child_fid)
{
	char lmvbuf[CXL_XATTR_INLINE_MAX] __aligned(8);
	struct lmv_mds_md_v1 *lmv = (struct lmv_mds_md_v1 *)lmvbuf;
	struct lu_fid lookup_fid = *dir_fid;	/* default: not striped */
	int stripe_idx = -1;
	int lmv_rc;
	int rc;

	/*
	 * Validate the LMV payload before using its stripe FIDs. A striped
	 * directory stores entries in its stripe objects, including when it has
	 * only one stripe; route the lookup through the selected stripe.
	 */

	lmv_rc = __cxl_xattr_get(dir_fid, CXL_XATTR_LMV, lmvbuf,
				 sizeof(lmvbuf), false);
	if (lmv_rc > 0 &&
	    cxl_xattr_validate_lmv_payload(lmvbuf, (size_t)lmv_rc)) {
		stripe_idx = lmv_name_to_stripe_index(lmv, name, (int)namelen);
		if (stripe_idx >= 0 &&
		    (__u32)stripe_idx < lmv->lmv_stripe_count) {
			lookup_fid = lmv->lmv_stripe_fids[stripe_idx];
		}
	}

	fid_zero(child_fid);
	rc = cxl_dirent_get(&lookup_fid, name, namelen, child_fid);
	return rc;
}

/*
 * Walk a slash-separated PATH from a start dir FID entirely out
 * of CXL (per component: cxl_dirent_walk_one, which handles placed + striped),
 * writing the final FID to *out. Length-bounded (does NOT rely on a NUL in
 * @path) and non-destructive, so it is safe to call directly on an MDS lu_name
 * buffer. Skips leading/duplicate/trailing slashes. Returns the number of
 * components resolved (>= 0) on full success, or the negative errno from the
 * first component that misses (*out then holds the partial FID). This is the
 * shared resolver: the debug trigger below and the MDS getattr-by-name handler
 * (cxl_resolve_enable + a '/'-carrying name) both call it.
 */
/*
 * Optional counters track resolution calls, hits and components resolved.
 * Enable cxl_resolve_stats_enable to collect them; enabling resets them.
 * They default to off to avoid shared-atomic overhead during normal use.
 * Read the results through cxl_resolve_stats.
 */
static bool cxl_resolve_stats_enable;	/* gate -- default 0 (no perf impact) */
static atomic_long_t cxl_resolve_calls      = ATOMIC_LONG_INIT(0);
static atomic_long_t cxl_resolve_full_hits  = ATOMIC_LONG_INIT(0);
static atomic_long_t cxl_resolve_misses     = ATOMIC_LONG_INIT(0);
static atomic_long_t cxl_resolve_components = ATOMIC_LONG_INIT(0);

int cxl_resolve_path(const struct lu_fid *start, const char *path,
		     size_t pathlen, struct lu_fid *out)
{
	char namebuf[CXL_DIRENT_NAME_MAX + 1];
	struct lu_fid fid;
	size_t i = 0;
	unsigned int n = 0;
	int rc = 0;

	if (!start || !path || !out)
		return -EINVAL;
	fid = *start;

	while (i < pathlen) {
		struct lu_fid child;
		size_t s, len;

		/* separator run: '/' (debug trigger) or CXL_PATH_SEP (client
		 * tool / mdt hook, since a real name cannot carry '/'). */
		while (i < pathlen &&
		       (path[i] == '/' || path[i] == CXL_PATH_SEP))
			i++;
		s = i;
		while (i < pathlen &&
		       path[i] != '/' && path[i] != CXL_PATH_SEP)	/* one component */
			i++;
		len = i - s;
		if (len == 0)				/* trailing slashes */
			continue;
		if (len > CXL_DIRENT_NAME_MAX) {
			rc = -ENAMETOOLONG;
			break;
		}
		memcpy(namebuf, path + s, len);
		namebuf[len] = '\0';

		rc = cxl_dirent_walk_one(&fid, namebuf, len, &child);
		if (rc)
			break;
		fid = child;
		n++;
	}
	*out = fid;
	{
		int ret = rc ? rc : (int)n;	/* mechanism counters */

		if (cxl_resolve_stats_enable) {	/* gated -- default off, no perf cost */
			atomic_long_inc(&cxl_resolve_calls);
			if (ret > 0) {
				atomic_long_inc(&cxl_resolve_full_hits);
				atomic_long_add(ret, &cxl_resolve_components);
			} else {
				atomic_long_inc(&cxl_resolve_misses);
			}
		}
		return ret;
	}
}
EXPORT_SYMBOL(cxl_resolve_path);

/* Runtime gate for the resolve mechanism counters above. Default 0
 * so throughput runs pay nothing; set to 1 only for a mechanism-collection pass.
 * The 0->1 transition ZEROES the counters, so "enable -> run -> read" yields that
 * run's totals directly (no before/after subtraction). */
static int cxl_resolve_stats_enable_set(const char *val,
					const struct kernel_param *kp)
{
	bool was = cxl_resolve_stats_enable;
	int rc = param_set_bool(val, kp);

	if (rc == 0 && cxl_resolve_stats_enable && !was) {
		atomic_long_set(&cxl_resolve_calls, 0);
		atomic_long_set(&cxl_resolve_full_hits, 0);
		atomic_long_set(&cxl_resolve_misses, 0);
		atomic_long_set(&cxl_resolve_components, 0);
	}
	return rc;
}
static const struct kernel_param_ops cxl_resolve_stats_enable_ops = {
	.set = cxl_resolve_stats_enable_set,
	.get = param_get_bool,
};
module_param_cb(cxl_resolve_stats_enable, &cxl_resolve_stats_enable_ops,
		&cxl_resolve_stats_enable, 0644);
MODULE_PARM_DESC(cxl_resolve_stats_enable,
	"[cxl-eval] Enable the cxl_resolve_stats counters (default 0; the shared "
	"atomics perturb np-wide stat throughput, so leave off during Fig 1 runs). "
	"Setting 0->1 resets the counters for a clean measurement window.");

/* Read-only dump of the resolution counters.
 * components_resolved == total cross-MDT lookup RPCs eliminated; avg_components =
 * components_resolved / full_hits ~= effective path depth served per resolve. */
static int cxl_resolve_stats_show(char *buf, const struct kernel_param *kp)
{
	long calls = atomic_long_read(&cxl_resolve_calls);
	long hits  = atomic_long_read(&cxl_resolve_full_hits);
	long miss  = atomic_long_read(&cxl_resolve_misses);
	long comp  = atomic_long_read(&cxl_resolve_components);

	return scnprintf(buf, PAGE_SIZE,
		"resolve_calls=%ld\n"
		"full_hits=%ld\n"
		"misses=%ld\n"
		"components_resolved=%ld\n"
		"hit_pct=%ld\n"
		"avg_components=%ld\n",
		calls, hits, miss, comp,
		calls ? (hits * 100 / calls) : 0,
		hits  ? (comp / hits)        : 0);
}
static const struct kernel_param_ops cxl_resolve_stats_ops = {
	.get = cxl_resolve_stats_show,
};
module_param_cb(cxl_resolve_stats, &cxl_resolve_stats_ops, NULL, 0444);
MODULE_PARM_DESC(cxl_resolve_stats,
	"[cxl-eval] Read-only resolve mechanism counters: resolve_calls, "
	"full_hits, misses, components_resolved (== lookup RPCs eliminated), "
	"hit_pct, avg_components (effective depth per resolve).");

/*
 * Path-resolution measurement trigger. Write "<seq> <oid> a/b/c/file"
 * (seq,oid in hex = the START dir's FID from `lfs path2fid`, then the path) to
 * walk it out of CXL via cxl_resolve_path and log the elapsed ns + resolved FID
 * -- i.e. N CXL reads vs the client's N lookup RPCs. Debug.
 */
static int cxl_resolve_test_set(const char *val, const struct kernel_param *kp)
{
	char buf[512];
	char *p;
	struct lu_fid fid, out;
	unsigned long long seq;	/* %llx target */
	u64 t0, t1;
	unsigned int oid;
	int consumed = 0, rc;

	if (!val)
		return -EINVAL;
	strscpy(buf, val, sizeof(buf));
	if (sscanf(buf, "%llx %x %n", &seq, &oid, &consumed) < 2)
		return -EINVAL;
	fid.f_seq = seq;
	fid.f_oid = oid;
	fid.f_ver = 0;
	p = buf + consumed;

	t0 = ktime_get_ns();
	rc = cxl_resolve_path(&fid, p, strlen(p), &out);
	t1 = ktime_get_ns();

	if (rc < 0)
		pr_info("[CXL_RESOLVE] MISS rc=%d (partial -> "DFID") in %llu ns\n",
			rc, PFID(&out), (unsigned long long)(t1 - t0));
	else
		pr_info("[CXL_RESOLVE] resolved %d component(s) in %llu ns -> "DFID"\n",
			rc, (unsigned long long)(t1 - t0), PFID(&out));
	return 0;
}
static int cxl_resolve_test_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "0\n");
}
static const struct kernel_param_ops cxl_resolve_test_ops = {
	.set = cxl_resolve_test_set,
	.get = cxl_resolve_test_get,
};
module_param_cb(cxl_resolve_test, &cxl_resolve_test_ops, NULL, 0644);
MODULE_PARM_DESC(cxl_resolve_test,
		 "[CXL_RESOLVE] write '<seq> <oid> a/b/c/file' (hex FID + path) to "
		 "walk it via CXL and log time + resolved FID (debug)");
EXPORT_SYMBOL(cxl_meta_get);
/* -----------------------------------------------------------------------
 * cxl_xattr_populate
* --------------------------------------------------------------------- */
/*
 * Publish a FID/kind record in its hashed slot, replacing any colliding
 * record. Hold the slot write lock and bracket publication with an odd/even
 * version update; flush payload and metadata before publishing validity.
 * Return -EINVAL for invalid arguments, otherwise 0 for publication or skip.
 */
int cxl_xattr_populate(const struct lu_fid *fid, enum cxl_xattr_kind kind,
    const void *payload, size_t payload_len, __u32 generation)
{
    struct cxl_xattr_array *arr;
	struct cxl_xattr_entry *e;
	int srcu_idx;

    u32 idx;
	int rc;

	if (!fid || kind >= CXL_XATTR_MAX || cxl_xattr_fid_is_zero(fid) ||
	    !payload || payload_len == 0)
		return -EINVAL;

	cxl_xattr_perf_inc(&cxl_xattr_perf_populate_calls);
	cxl_xattr_perf_inc(&cxl_xattr_perf_populate_by_kind[kind]);

    if (payload_len > CXL_XATTR_INLINE_MAX) {
        cxl_xattr_perf_inc(&cxl_xattr_perf_fallbacks);
        return 0;
    }

    if (!cxl_xattr_validate_payload(kind, fid, payload, payload_len)) {
		cxl_xattr_perf_inc(&cxl_xattr_perf_populate_bad_payload);
		cxl_xattr_perf_inc(&cxl_xattr_perf_populate_bad_payload_by_kind[kind]);
        cxl_xattr_perf_inc(&cxl_xattr_perf_fallbacks);
        return 0;
    }

	if (!READ_ONCE(cxl_xattr_cache_enable)) {
		cxl_xattr_perf_inc(&cxl_xattr_perf_populate_cache_disabled_by_kind[kind]);
		cxl_xattr_perf_inc(&cxl_xattr_perf_fallbacks);
		return 0;
	}

	srcu_idx = srcu_read_lock(&cxl_xattr_array_srcu);
	arr = cxl_xattr_array_current();
    if (!arr || !cxl_xattr_array_layout_ok(arr)) {
        cxl_xattr_perf_inc(&cxl_xattr_perf_fallbacks);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
        return 0;
    }

	idx = cxl_xattr_slot_index(fid, kind, arr->cxc_array_capacity);
	e = cxl_xattr_array_slot(arr, idx);

	rc = cxl_xattr_write_lock(arr, idx);
	if (rc) {
		cxl_xattr_perf_inc(&cxl_xattr_perf_populate_lock_fail);
		cxl_xattr_perf_inc(&cxl_xattr_perf_populate_lock_fail_by_kind[kind]);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
		return 0;                                /* contended -> safe skip */
	}

	cxl_xattr_clflush_read(e, CACHELINE_BYTES);

	if (e->cxe_valid == 1) {
		if (cxl_xattr_fid_equals(&e->cxe_fid, fid))
			atomic64_inc(&cxl_xattr_perf_slot_reuse_same_fid);
		else
			atomic64_inc(&cxl_xattr_perf_slot_reuse_different_fid);
		if (e->cxe_kind != (u32)kind ||
		    !cxl_xattr_fid_equals(&e->cxe_fid, fid)) {
			atomic64_inc(&cxl_xattr_perf_populate_collision_evict);
			atomic64_inc(&cxl_xattr_perf_slot_collision_valid_occupied);
			atomic64_inc(&cxl_xattr_perf_slot_evictions);
		}
	}

	/* No need to check old contents; the slot is ours.
	*
	* The per-slot write lock excludes other WRITERS, but * lock-free readers may run concurrently, so publication is bracketed by
	* the cxe_version seqcount (odd while in progress) rather than relying on
	* reader exclusion.  All modified cachelines are flushed and a final
	* sfence is issued before releasing the write lock.
	*/
	/*
	 * Publish under the write lock, bracketed by the
	 * cxe_version seqcount so lock-free readers see a consistent cacheline-0
	 * snapshot: odd = write in progress, even = published.  Small payloads go
	 * inline in line 0 (served lock-free); large ones to cxe_payload (lines
	 * 1..7, served under the read lock).
	 */
	{
		u32 ver = e->cxe_version & ~1u;	/* current even (0 if empty) */
		void *dst = (payload_len <= CXL_XATTR_SINGLELINE_MAX) ?
			(void *)e->cxe_inline : (void *)e->cxe_payload;

		/* begin: mark line 0 in-progress */
		WRITE_ONCE(e->cxe_version, ver | 1u);
		WRITE_ONCE(e->cxe_valid, 0);
		cxl_xattr_clflush_write_nofence(e, CACHELINE_BYTES);
		/*
		 * The _nofence flush is NOT a compiler barrier (no "memory"
		 * clobber), so order the odd-publish before the body writes
		 * explicitly: a lock-free reader must never see the new payload
		 * under an even version.  smp_wmb() is the seqlock write barrier
		 * (a compiler barrier on x86; cross-host order comes from the
		 * fully-ordered clflush + the final sfence).
		 */
		smp_wmb();

		/* body */
		e->cxe_fid = *fid;
		WRITE_ONCE(e->cxe_kind, (u32)kind);
		WRITE_ONCE(e->cxe_len, (u32)payload_len);
		memcpy(dst, payload, payload_len);

		/* flush the whole entry so payload lines (inline in line 0, or
		 * lines 1..7) reach the CXL substrate before publication. */
		cxl_xattr_clflush_write_nofence(e, sizeof(*e));
		smp_wmb();		/* body before the even-version publish */

		/* end: publish valid + even version, both in line 0 and flushed
		 * together with the inline payload so a single-line reader gets a
		 * consistent snapshot from one cacheline. */
		WRITE_ONCE(e->cxe_valid, 1);
		WRITE_ONCE(e->cxe_version, ver + 2u);
		cxl_xattr_clflush_write_nofence(e, CACHELINE_BYTES);

		cxl_xattr_write_fence();
	}

	cxl_xattr_perf_inc(&cxl_xattr_perf_populate_published);
	cxl_xattr_perf_inc(&cxl_xattr_perf_populate_published_by_kind[kind]);
	atomic64_add(payload_len, &cxl_xattr_perf_populate_bytes);

	cxl_xattr_write_unlock(arr, idx);
	srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
	return 0;

}
EXPORT_SYMBOL(cxl_xattr_populate);
/* -----------------------------------------------------------------------
 * cxl_xattr_invalidate
 * --------------------------------------------------------------------- */
 /*
  * Invalidate the hashed slot only if its FID and kind match. Hold the
  * slot write lock and bracket invalidation with an odd/even version update.
  * Invalid arguments, unavailable cache state, a nonmatching key or a lock
  * timeout leave the entry unchanged; this API does not return status.
  */
void cxl_xattr_invalidate(const struct lu_fid *fid, enum cxl_xattr_kind kind)
{
    struct cxl_xattr_array *arr;
	struct cxl_xattr_entry *e;
	int srcu_idx;

	u32 idx;
	int rc;

    if (!fid || kind >= CXL_XATTR_MAX || cxl_xattr_fid_is_zero(fid)) {
        return;
    }

    cxl_xattr_perf_inc(&cxl_xattr_perf_invalidate_calls);
	cxl_xattr_perf_inc(&cxl_xattr_perf_invalidate_by_kind[kind]);

	srcu_idx = srcu_read_lock(&cxl_xattr_array_srcu);

    arr = cxl_xattr_array_current();
    if (!arr) {
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
        return;
    }

    if (!cxl_xattr_array_layout_ok(arr)) {
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
        return;
    }

	idx = cxl_xattr_slot_index(fid, kind, arr->cxc_array_capacity);
	e = cxl_xattr_array_slot(arr, idx);

	rc = cxl_xattr_write_lock(arr, idx);
   	if (rc) {
		cxl_xattr_perf_inc(&cxl_xattr_perf_invalidate_lock_fail);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
		return;
	}

	cxl_xattr_clflush_read(e, CACHELINE_BYTES);

	/* Only invalidate if this slot really holds our (fid, kind).
    * A different FID hashing here means our entry was already
    * evicted -- nothing to do. */
   if (e->cxe_valid == 1 && e->cxe_kind  == (u32)kind && cxl_xattr_fid_equals(&e->cxe_fid, fid)) {
	u32 ver = e->cxe_version & ~1u;

	cxl_xattr_perf_inc(&cxl_xattr_perf_invalidate_found);
	/*
	 * Bump the seqcount across the clear so a lock-free
	 * reader re-samples and observes the cleared valid flag.  valid and
	 * version share cacheline 0 and are flushed together, so a single-line
	 * reader sees the slot as either fully valid or fully invalid.
	 */
	WRITE_ONCE(e->cxe_version, ver | 1u);
	WRITE_ONCE(e->cxe_valid, 0);
	WRITE_ONCE(e->cxe_version, ver + 2u);
	cxl_xattr_clflush_write(e, CACHELINE_BYTES);
   } else if (e->cxe_valid != 1) {
	cxl_xattr_perf_inc(&cxl_xattr_perf_invalidate_not_found);
   } else {
	cxl_xattr_perf_inc(&cxl_xattr_perf_invalidate_collision);
   }

   cxl_xattr_write_unlock(arr, idx);
   srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);

}
EXPORT_SYMBOL(cxl_xattr_invalidate);

 /*
  * Per-slot locks allow concurrent readers and exclude writers.
  * Lock coordinates are derived from the slot index, not stored in the slot.
  * Request and grant bitmaps occupy separate cachelines for each node.
  * Remote reads invalidate local cachelines; publications flush and fence.
  */
/*
 * TraCT-compliance: Local node id used to index read_req[]/read_granted[]/write_req[]/
 * write_granted[]. Operators set this per MDT host:
 *
 *     modprobe obdclass cxl_xattr_node_id=0   # on node 0
 *     modprobe obdclass cxl_xattr_node_id=1   # on node 1
 *
 * Or at runtime:
 *
 *     echo 0 > /sys/module/obdclass/parameters/cxl_xattr_node_id
 *
 * Out-of-range values are rejected at acquire time with a ratelimited
 * warning; the bitmap is never touched, so a misconfiguration cannot
 * corrupt remote nodes' state.

 * This parameter is intended to be set once at module
 * load (or before any lock activity) and left unchanged. Each helper
 * resolves the node id independently; if an operator changes the value
 * between an acquire and the matching release, the release will clear
 * bits in the wrong per-node row. Quiesce all in-flight CXL xattr
 * operations before retuning this parameter.
 */

static unsigned int cxl_xattr_node_id;
module_param(cxl_xattr_node_id, uint, 0644);
MODULE_PARM_DESC(cxl_xattr_node_id,
		 "[CXL_XATTR_ARRAY] Local CXL node id used to index per-node TraCT lock bitmaps "
		 "(0 <= id < CXL_MAX_NODES)");

/* Bounded retry budget. CXL TraCT locks must NEVER spin forever!
 * a stuck remote node would otherwise wedge the local MDT.
*/

#define CXL_XATTR_LOCK_MAX_RETRIES 256U

/*
    * cxl_xattr_lock_decode - decode a logical lock index into group/word/bit coordinates
    *
    * The logical lock index is a number from 0 to (cxc_array_capacity - 1) that identifies which xattr entry slot we want to lock.
    * This function translates that logical index into the corresponding group index, word index, and bit mask needed to manipulate the TraCT lock bitmaps.
    *
    * For example, if we have an index of 513:
    * - local = 513 % 512 = 1
    * - group_idx = 513 / 512 = 1
    * - word_idx = local / 64 = 1 / 64 = 0
    * - bit = 1ULL << (local % 64) = 1ULL << (1 % 64) = 1ULL << 1 = 0b10
    *
    * This means that for logical lock index 513, we would be looking at group index 1, word index 0, and bit mask 0b10 in the TraCT lock bitmaps.
*/
static inline void cxl_xattr_lock_decode(u32 index,
					 u32 *group_idx,
					 u32 *word_idx,
					 u64 *bit)
{
	u32 local = index % CXL_XATTR_LOCKS_PER_GROUP;
	*group_idx = index / CXL_XATTR_LOCKS_PER_GROUP;
	*word_idx  = local / 64;
	*bit       = 1ULL << (local % 64);
}

/*
    * cxl_xattr_winner - find the lowest node id with a pending write request for a given lock bit
    * lowest node id with a pending write request wins.
    * Returns CXL_MAX_NODES if no writer is currently requesting this bit.
*/

static unsigned int cxl_xattr_winner(struct tract_lock_group *g, u32 word_idx, u64 bit, u64 epoch)
{
	unsigned int start = epoch % CXL_MAX_NODES;
	unsigned int i;

	for (i = 0; i < CXL_MAX_NODES; i++) {
		unsigned int n = (start + i) % CXL_MAX_NODES;

		cxl_xattr_clflush_read(&g->write_req[n][word_idx],
				       sizeof(g->write_req[n][word_idx]));
		if (g->write_req[n][word_idx] & bit)
			return n;
	}
	return CXL_MAX_NODES;
}

/* Return whether any node holds a read grant for this lock bit. */
static bool cxl_xattr_any_reader_granted(struct tract_lock_group *g, u32 word_idx, u64 bit)
{
    u32 n;

    for (n = 0; n < CXL_MAX_NODES; n++) {
        cxl_xattr_clflush_read(&g->read_granted[n][word_idx], sizeof(g->read_granted[n][word_idx]));
        if (g->read_granted[n][word_idx] & bit) {
            return true;
        }
    } return false;
}

static bool cxl_xattr_any_writer_granted(struct tract_lock_group *g, u32 word_idx, u64 bit)
{
    u32 n;

    for (n = 0; n < CXL_MAX_NODES; n++) {
        cxl_xattr_clflush_read(&g->write_granted[n][word_idx], sizeof(g->write_granted[n][word_idx]));
        if (g->write_granted[n][word_idx] & bit) {
            return true;
        }
    } return false;
}

/*
 * Same check as cxl_xattr_any_writer_granted(), but skips this node after
 * the caller has published its own write_granted bit. This prevents write-lock
 * self-conflict while still detecting every other writer.
 */
static bool cxl_xattr_any_writer_granted_except(struct tract_lock_group *g,
						u32 word_idx, u64 bit,
						unsigned int skip_node)
{
	unsigned int n;

	for (n = 0; n < CXL_MAX_NODES; n++) {
		if (n == skip_node)
			continue;
		cxl_xattr_clflush_read(&g->write_granted[n][word_idx],
				       sizeof(g->write_granted[n][word_idx]));
		if (g->write_granted[n][word_idx] & bit)
			return true;
	}

	return false;
}

/*
    * cxl_xattr_any_writer_requested - check if any node has a pending write request for a given lock bit
        * Returns true if at least one node has a pending write request for this bit, false otherwise.
        * This is used by readers to determine if they should wait before acquiring the read lock, since writers require exclusive access.
*/
static bool cxl_xattr_any_writer_requested(struct tract_lock_group *g,
                                           u32 word_idx, u64 bit)
{
    u32 n;

    for (n = 0; n < CXL_MAX_NODES; n++) {
        cxl_xattr_clflush_read(&g->write_req[n][word_idx],
                               sizeof(g->write_req[n][word_idx]));
        if (g->write_req[n][word_idx] & bit)
            return true;
    }
    return false;
}
/*
    * cxl_xattr_node_valid - validate that the local node id is within the acceptable range
    *
    * This function checks if the global variable cxl_xattr_node_id is less than CXL_MAX_NODES.
    * If it is out of range, it logs an error message and returns false, indicating that the node id is invalid.
    * If it is valid, it returns true.
*/
static bool cxl_xattr_node_valid(void) {
    if (cxl_xattr_node_id >= CXL_MAX_NODES) {
        pr_err("[CXL_XATTR_ARRAY]: invalid node id %u (must be < %u)\n", cxl_xattr_node_id, CXL_MAX_NODES);
        return false;
    }
    return true;
}

/*
 * cxl_xattr_lock_ctx_valid - sanity-check the lock invocation context.
 *
 * Returns true iff:
 *   - arr != NULL
 *   - index < arr->cxc_array_capacity
 *   - group_idx < arr->cxc_num_lock_groups
 *   - cxl_xattr_node_id < CXL_MAX_NODES
 *
 * On failure emits a warning and returns false. The caller must
 * NOT touch the bitmaps; a bad ctx must never cause us to set/clear bits in
 * some other node's row, which would corrupt the global lock state.
 *
 * [DONE]: helpers are currently void, so callers can only "fail safe" by
 * returning without granting. Converting to int (-EINVAL/-ETIMEDOUT) would
 * let cxl_xattr_get()/populate()/invalidate() fall back to the backend
 * cleanly, matching the xattr_grant_acquire pattern in cxl_xattr.c.
 */
static bool cxl_xattr_lock_ctx_valid(struct cxl_xattr_array *arr,
                                     u32 index, u32 group_idx)
{
    if (!arr) {
        pr_warn_ratelimited("[CXL_XATTR_ARRAY]: NULL array in lock helper\n");
        return false;
    }
    if (index >= arr->cxc_array_capacity) {
        pr_warn_ratelimited("[CXL_XATTR_ARRAY]: index %u >= capacity %u\n",
                            index, arr->cxc_array_capacity);
        return false;
    }
    if (group_idx >= arr->cxc_num_lock_groups) {
        pr_warn_ratelimited("[CXL_XATTR_ARRAY]: group_idx %u >= num_lock_groups %u\n",
                            group_idx, arr->cxc_num_lock_groups);
        return false;
    }
    if (!cxl_xattr_node_valid())
        return false;
    return true;
}

/*
    * cxl_xattr_read_lock - acquire the read lock for a given xattr entry index
    *
    * This function implements the reader-side lock acquisition protocol for a specific xattr entry identified by its logical index in the array.
    * It sets the appropriate request bit for this node and then waits until the lock manager grants the read lock by setting the corresponding granted bit.
    *
    * The function includes a bounded retry loop to prevent infinite spinning in case of a stuck remote node. If the lock cannot be acquired within the retry limit, it logs an error message.
    *
    * Note: This function assumes that the caller has already validated the index and that the corresponding lock group exists. It also relies on the global variable cxl_xattr_node_id to identify which row of the TraCT lock bitmaps to manipulate.
*/
static int cxl_xattr_global_read_lock(struct cxl_xattr_array *array, u32 index)
{
    u32 group_idx, word_idx, retries;
	u64 bit;
	struct tract_lock_group *g;
	u32 me = cxl_xattr_node_id;

    cxl_xattr_lock_decode(index, &group_idx, &word_idx, &bit);

    if (!cxl_xattr_lock_ctx_valid(array, index, group_idx)) {
        return -EINVAL;
    }

    g = &array->cxc_lock_groups[group_idx];

    /* Step 1: Request the read lock by setting the read_req bit for this node */
    g->read_req[me][word_idx] |= bit;
    cxl_xattr_clflush_write(&g->read_req[me][word_idx], sizeof(g->read_req[me][word_idx]));

    /* Step 2: Wait until the lock manager grants the read lock by setting the read_granted bit for this node */
    for (retries = 0; retries < CXL_XATTR_LOCK_MAX_RETRIES; retries++) {
        if (cxl_xattr_any_writer_granted(g, word_idx, bit) || cxl_xattr_any_writer_requested(g, word_idx, bit))
        {
            cpu_relax();
            continue;
        }
        /* 3. Publish grant */
		g->read_granted[me][word_idx] |= bit;
		cxl_xattr_clflush_write(&g->read_granted[me][word_idx],
					sizeof(g->read_granted[me][word_idx]));

        /* 4. Yield if any writer appeared while publishing our grant. */
		/* recheck: yield to any writer that appeared during our grant publish */
        if (!cxl_xattr_any_writer_granted(g, word_idx, bit) &&
            !cxl_xattr_any_writer_requested(g, word_idx, bit)) {
            return 0;
        }

         /* Writer in flight. Undo and retry. */
        g->read_granted[me][word_idx] &= ~bit;
        cxl_xattr_clflush_write(&g->read_granted[me][word_idx],
                    sizeof(g->read_granted[me][word_idx]));

        cpu_relax();
		continue;
    }

    g->read_granted[me][word_idx] &= ~bit;
	cxl_xattr_clflush_write(&g->read_granted[me][word_idx],
				sizeof(g->read_granted[me][word_idx]));
	g->read_req[me][word_idx] &= ~bit;
	cxl_xattr_clflush_write(&g->read_req[me][word_idx],
				sizeof(g->read_req[me][word_idx]));

    pr_err_ratelimited("[CXL_XATTR_ARRAY]: read lock acquire timed out for index %u (group %u, bit 0x%llx)\n",
           index, group_idx, bit);
    return -ETIMEDOUT;
}

/*
    * cxl_xattr_read_unlock - release the read lock for a given xattr entry index
    *
    * This function implements the reader-side lock release protocol for a specific xattr entry identified by its logical index in the array.
    * It clears the appropriate granted and request bits for this node to indicate that it no longer holds or requests the read lock.
    *
    * Note: This function assumes that the caller has already validated the index and that the corresponding lock group exists. It also relies on the global variable cxl_xattr_node_id to identify which row of the TraCT lock bitmaps to manipulate.
*/
static void cxl_xattr_global_read_unlock(struct cxl_xattr_array *arr, u32 index)
{
	u32 group_idx, word_idx;
	u64 bit;
	struct tract_lock_group *g;
	u32 me = cxl_xattr_node_id;

    cxl_xattr_lock_decode(index, &group_idx, &word_idx, &bit);
    if (!cxl_xattr_lock_ctx_valid(arr, index, group_idx))
        return;

    g = &arr->cxc_lock_groups[group_idx];

    g->read_granted[me][word_idx] &= ~bit;
	cxl_xattr_clflush_write(&g->read_granted[me][word_idx],
				sizeof(g->read_granted[me][word_idx]));

    g->read_req[me][word_idx] &= ~bit;
	cxl_xattr_clflush_write(&g->read_req[me][word_idx],
				sizeof(g->read_req[me][word_idx]));
}

/*
    * cxl_xattr_write_lock - acquire the write lock for a given xattr entry index
    *
    * This function implements the writer-side lock acquisition protocol for a specific xattr entry identified by its logical index in the array.
    * It sets the appropriate request bit for this node and then waits until the lock manager grants the write lock by setting the corresponding granted bit.
    *
    * The function includes a bounded retry loop to prevent infinite spinning in case of a stuck remote node. If the lock cannot be acquired within the retry limit, it logs an error message.
    *
    * Note: This function assumes that the caller has already validated the index and that the corresponding lock group exists. It also relies on the global variable cxl_xattr_node_id to identify which row of the TraCT lock bitmaps to manipulate.
*/
static int cxl_xattr_global_write_lock(struct cxl_xattr_array *arr, u32 index)
{
	u32 group_idx, word_idx, retries;
	u64 bit;
	struct tract_lock_group *g;
	u32 me = cxl_xattr_node_id;

	cxl_xattr_lock_decode(index, &group_idx, &word_idx, &bit);
	if (!cxl_xattr_lock_ctx_valid(arr, index, group_idx))
		return -EINVAL;

	g = &arr->cxc_lock_groups[group_idx];

	/* 1. Publish our write request. */
	g->write_req[me][word_idx] |= bit;
	cxl_xattr_clflush_write(&g->write_req[me][word_idx],
				sizeof(g->write_req[me][word_idx]));

	/* 2. Wait for the lock manager to grant our write request. */
	for (retries = 0; retries < CXL_XATTR_LOCK_MAX_RETRIES; retries++) {
		unsigned int selected_node;

		/* Select a requester using the locally observed epoch.
		 * The epoch access has no explicit cross-host cache flush.
		 */

		selected_node = cxl_xattr_winner(g, word_idx, bit, READ_ONCE(arr->cxc_epoch));

		if (selected_node != me) {
			/* Either someone else won, or our own request hasn't
			 * become visible to the load yet. cpu_relax and retry. */
			cpu_relax();
			continue;
		}

		/* 2b. Wait until no reader and no writer is currently
		 * granted on this bit. */
		if (cxl_xattr_any_reader_granted(g, word_idx, bit) ||
		    cxl_xattr_any_writer_granted(g, word_idx, bit)) {
			cpu_relax();
			continue;
		}

		/* 3. Now, publish it */
		g->write_granted[me][word_idx] |= bit;
		cxl_xattr_clflush_write(&g->write_granted[me][word_idx],
					sizeof(g->write_granted[me][word_idx]));

		/* 4. To avoid racing, confirm no reader/writer sneaked in
		 * after we published our grant. We must check that no OTHER
		 * node became writer-granted; our own write_granted bit is
		 * set here. */
		if (!cxl_xattr_any_reader_granted(g, word_idx, bit) &&
		    !cxl_xattr_any_writer_granted_except(g, word_idx, bit, me))
			{

			/* Advance the epoch without a cross-host atomic or flush. */
			WRITE_ONCE(arr->cxc_epoch, READ_ONCE(arr->cxc_epoch) + 1);

			return 0;
		}

		/* Conflict: reader/writer sneaked in after we published our
		 * grant. Undo and retry. */
		g->write_granted[me][word_idx] &= ~bit;
		cxl_xattr_clflush_write(&g->write_granted[me][word_idx],
					sizeof(g->write_granted[me][word_idx]));
		cpu_relax();
	}

	g->write_granted[me][word_idx] &= ~bit;
	cxl_xattr_clflush_write(&g->write_granted[me][word_idx],
				sizeof(g->write_granted[me][word_idx]));

	g->write_req[me][word_idx] &= ~bit;
	cxl_xattr_clflush_write(&g->write_req[me][word_idx],
				sizeof(g->write_req[me][word_idx]));

	pr_err_ratelimited("[CXL_XATTR_ARRAY]: write lock acquire timed out for index %u (group %u, bit 0x%llx)\n",
			   index, group_idx, bit);
	return -ETIMEDOUT;
}

/*
    * cxl_xattr_write_unlock - release the write lock for a given xattr entry index
    *
    * This function implements the writer-side lock release protocol for a specific xattr entry identified by its logical index in the array.
    * It clears the appropriate granted and request bits for this node to indicate that it no longer holds or requests the write lock.
    *
    * Note: This function assumes that the caller has already validated the index and that the corresponding lock group exists. It also relies on the global variable cxl_xattr_node_id to identify which row of the TraCT lock bitmaps to manipulate.
*/
static void cxl_xattr_global_write_unlock(struct cxl_xattr_array *arr, u32 index)
{
    struct tract_lock_group *g;
	u32 group_idx, word_idx;
	u64 bit;
	u32 me = cxl_xattr_node_id;

    cxl_xattr_lock_decode(index, &group_idx, &word_idx, &bit);
    if (!cxl_xattr_lock_ctx_valid(arr, index, group_idx))
        return;

    g = &arr->cxc_lock_groups[group_idx];

    g->write_granted[me][word_idx] &= ~bit;
    cxl_xattr_clflush_write(&g->write_granted[me][word_idx],
                sizeof(g->write_granted[me][word_idx]));

    g->write_req[me][word_idx] &= ~bit;
    cxl_xattr_clflush_write(&g->write_req[me][word_idx],
                sizeof(g->write_req[me][word_idx]));
}

struct cxl_xattr_local_lock {
	spinlock_t lock;
	u32 readers;
	bool writer;
	bool acquiring;
};

static struct cxl_xattr_local_lock *cxl_xattr_local_locks;
#define CXL_XATTR_LOCAL_LOCK_STRIPES 8192

static inline struct cxl_xattr_local_lock *
cxl_xattr_local_lock_for(u32 index)
{
	if (!cxl_xattr_local_locks)
		return NULL;
	return &cxl_xattr_local_locks[index % CXL_XATTR_LOCAL_LOCK_STRIPES];
}

static int cxl_xattr_local_locks_init(void) {

	u32 i;

	if (cxl_xattr_local_locks)
		return 0;

	cxl_xattr_local_locks = kvmalloc_array(CXL_XATTR_LOCAL_LOCK_STRIPES, sizeof(*cxl_xattr_local_locks), GFP_KERNEL);

	if (!cxl_xattr_local_locks) {
		pr_err("[CXL_XATTR_ARRAY]: failed to allocate %u local lock stripes\n", CXL_XATTR_LOCAL_LOCK_STRIPES);
		return -ENOMEM;
	}

	for (i = 0; i < CXL_XATTR_LOCAL_LOCK_STRIPES; i++) {
		spin_lock_init(&cxl_xattr_local_locks[i].lock);

		cxl_xattr_local_locks[i].readers = 0;
		cxl_xattr_local_locks[i].writer = false;
		cxl_xattr_local_locks[i].acquiring = false;
	}

	pr_info("[CXL_XATTR_ARRAY]: local lock table ready: %u stripes (%zu bytes)\n", CXL_XATTR_LOCAL_LOCK_STRIPES, (size_t)CXL_XATTR_LOCAL_LOCK_STRIPES * sizeof(*cxl_xattr_local_locks));

	return 0;
}

/*
 * cxl_xattr_local_locks_fini - release the DRAM-resident local lock table.
 *
 * Safe to call multiple times. Must only run after cxl_xattr_array_fini()
 * has published a NULL array pointer and waited (synchronize_srcu) for any
 * in-flight get/populate/invalidate to drain, so no thread can still be
 * holding one of these spinlocks.
 */
static void cxl_xattr_local_locks_fini(void)
{
	if (!cxl_xattr_local_locks)
		return;
	kvfree(cxl_xattr_local_locks);
	cxl_xattr_local_locks = NULL;
}

/* -----------------------------------------------------------------------
 * DRAM-accounted read/write lock wrappers.
 *
 * These keep the same external API as the original CXL bitmap helpers
 * (which were renamed to the cxl_xattr_global_* variants above). All
 * existing get/populate/invalidate call sites continue to use these
 * names.
 *
 * Compatibility rule enforced:
 *     reader + reader -> allowed
 *     reader + writer -> blocked
 *     writer + reader -> blocked
 *     writer + writer -> blocked
 *
 * Only the first local reader acquires the CXL read bit, and only the
 * last local reader clears it. Local writers wait until the local
 * reader count is zero before they touch the CXL write lock (TraCT)
 * --------------------------------------------------------------------- */

static int cxl_xattr_read_lock(struct cxl_xattr_array *arr, u32 index)
{
	struct cxl_xattr_local_lock *l = cxl_xattr_local_lock_for(index);
	unsigned int retries;
	bool first_reader = false;
	int rc;

	/* If the DRAM table is not available yet,
	 * fall back to the CXL bitmap.
	 */
	if (!l)
		return cxl_xattr_global_read_lock(arr, index);

	for (retries = 0; retries < CXL_XATTR_LOCK_MAX_RETRIES; retries++) {
		spin_lock(&l->lock);
		if (!l->writer && !l->acquiring) {
			if (l->readers > 0) {

				l->readers++;
				spin_unlock(&l->lock);
				atomic64_inc(&cxl_xattr_local_read_join);
				return 0;
			}
			/* First local reader on this stripe. Reserve
			 * the slot and publish "transition in progress"
			 * so concurrent readers/writers wait while we
			 * go acquire the CXL bit OUT OF the local
			 * spinlock.
			 */
			l->readers = 1;
			l->acquiring = true;
			first_reader = true;
			spin_unlock(&l->lock);
			break;
		}
		spin_unlock(&l->lock);
		cpu_relax();

	}

	if (!first_reader)
		return -ETIMEDOUT;

	/* NOTE: l->lock is NOT held across this CXL operation. */
	rc = cxl_xattr_global_read_lock(arr, index);

	spin_lock(&l->lock);
	l->acquiring = false;
	if (rc)
		l->readers = 0;
	spin_unlock(&l->lock);

	if (rc == 0)
		atomic64_inc(&cxl_xattr_global_read_acquire);
	return rc;
}

static void cxl_xattr_read_unlock(struct cxl_xattr_array *arr, u32 index)
{
	struct cxl_xattr_local_lock *l = cxl_xattr_local_lock_for(index);
	bool release_global = false;

	if (!l) {
		cxl_xattr_global_read_unlock(arr, index);
		return;
	}

	spin_lock(&l->lock);
	if (WARN_ON_ONCE(l->readers == 0)) {
		spin_unlock(&l->lock);
		return;
	}
	l->readers--;
	if (l->readers == 0) {
		/* Last local reader. Publish "transition in progress" so
		 * new readers/writers wait while we drop the CXL bit
		 * OUT OF the local spinlock.
		 */
		l->acquiring = true;
		release_global = true;
	}
	spin_unlock(&l->lock);

	if (release_global) {
		/* NOTE: l->lock is NOT held across this CXL operation. */
		cxl_xattr_global_read_unlock(arr, index);

		spin_lock(&l->lock);
		l->acquiring = false;
		spin_unlock(&l->lock);
	}
}

static int cxl_xattr_write_lock(struct cxl_xattr_array *arr, u32 index)
{
	struct cxl_xattr_local_lock *l = cxl_xattr_local_lock_for(index);
	unsigned int retries;
	bool reserved = false;
	bool waited = false;
	int rc;

	if (!l)
		return cxl_xattr_global_write_lock(arr, index);

	for (retries = 0; retries < CXL_XATTR_LOCK_MAX_RETRIES; retries++) {
		spin_lock(&l->lock);
		if (!l->writer && l->readers == 0 && !l->acquiring) {
			/* Reserve the slot locally so new local readers
			 * and writers wait while we acquire the CXL
			 * write bit OUT OF the local spinlock.
			 */
			l->writer = true;
			reserved = true;
			spin_unlock(&l->lock);
			break;
		}
		spin_unlock(&l->lock);
		waited = true;
		cpu_relax();
	}

	if (waited)
		atomic64_inc(&cxl_xattr_local_write_wait);

	if (!reserved)
		return -ETIMEDOUT;

	/* NOTE: l->lock is NOT held across this CXL operation. */
	rc = cxl_xattr_global_write_lock(arr, index);
	if (rc) {
		spin_lock(&l->lock);
		l->writer = false;
		spin_unlock(&l->lock);
		return rc;
	}
	return 0;
}

static void cxl_xattr_write_unlock(struct cxl_xattr_array *arr, u32 index)
{
	struct cxl_xattr_local_lock *l = cxl_xattr_local_lock_for(index);

	if (!l) {
		cxl_xattr_global_write_unlock(arr, index);
		return;
	}

	/* Release the CXL global write bit BEFORE clearing the local
	 * `writer` flag so other local threads on this stripe stay
	 * parked until the CXL bitmap is consistent. The local
	 * spinlock is NOT held across the CXL operation.
	 */
	cxl_xattr_global_write_unlock(arr, index);

	spin_lock(&l->lock);
	l->writer = false;
	spin_unlock(&l->lock);
}

/* Map (fid, kind) directly to a slot index. */
static inline u32 cxl_xattr_slot_index(const struct lu_fid *fid,
                                      enum cxl_xattr_kind kind,
                                      u32 capacity)
{
   u64 mix = fid->f_seq;
   mix ^= ((u64)fid->f_oid << 32) | fid->f_ver;
   mix ^= (u64)kind * GOLDEN_RATIO_64;   /* keep kinds on different slots */

   /*
    * Use the high hash bits to select a slot from the power-of-two capacity.
    */

   return hash_64(mix, ilog2(capacity));

}
