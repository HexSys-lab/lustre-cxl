#ifndef FID_CXL_ALLOC_H
#define FID_CXL_ALLOC_H

#include <linux/atomic.h>
#include <linux/types.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/processor.h>
#include <cacheline.h>

/*
 * CXL FID Allocator
 * 
 * Manages a shared memory region on a CXL device for FID allocation.
 * Replaces standard OBD_ALLOC/OBD_FREE for cl_seq and dt_find_or_create for seq_store.
 */

/*
 * Size-class free-list configuration.
 *
 * The v1 allocator used a single LIFO free list anchored by
 * cxl_alloc_header.free_list_head, protected by the global TAS
 * cxl_alloc_header.lock.  That made every free() and any free-list pop
 * contend on one cacheline across the whole cluster.
 *
 * In v2 we keep the v1 field untouched (so that a v1 -> v2 in-place
 * upgrade is byte-compatible) and add an array of per-size-class head
 * words appended to the header (see free_list_heads[]).  Each head word
 * is a 64-bit value encoded as
 *
 *   bits [63:48]  – 16-bit generation tag (ABA protection)
 *   bits [47:0]   – CXL offset of the head cxl_free_block, or 0 if empty
 *
 * Push/pop is implemented as a CMPXCHG loop over this word (see the
 * helpers in fid_cxl_alloc.c), with no header-level lock acquired on
 * either push or pop.  Requests larger than the largest class fall
 * through to the bump allocator directly.
 *
 * Classes are tuned to the dominant allocation sites (fld_cache_entry,
 * lu_seq_range, cxl_xattr_entry, CXL_XATTR_SMALL_PAYLOAD, fld_cache,
 * plus a few power-of-two catch-alls).  Keep NR_SIZE_CLASSES a small
 * constant so the header growth stays bounded.
 */
#define CXL_NR_SIZE_CLASSES 8

/*
 * Version-tagged head word helpers (packed <tag:16, offset:48>).
 * Used from the allocator fast path — keep them header-inline so the
 * compiler can fold them into a cmpxchg loop.
 */
#define CXL_HEAD_OFFSET_MASK  0x0000FFFFFFFFFFFFULL   /* 48-bit offset   */
#define CXL_HEAD_TAG_SHIFT    48

static inline __u64 cxl_head_make(__u64 offset, __u16 tag)
{
	return ((__u64)tag << CXL_HEAD_TAG_SHIFT) |
	       (offset & CXL_HEAD_OFFSET_MASK);
}

static inline __u64 cxl_head_offset(__u64 head)
{
	return head & CXL_HEAD_OFFSET_MASK;
}

static inline __u16 cxl_head_tag(__u64 head)
{
	return (__u16)(head >> CXL_HEAD_TAG_SHIFT);
}

/*
 * Allocator metadata stored at the beginning of the CXL region.
 *
 * Layout is persistent across reboots and shared across nodes through
 * the /dev/dax0.0 mapping; any field added here must be appended so
 * that v1 pools upgrade in place (see fid_cxl_init v1->v2 migration).
 *
 * Concurrency (v2):
 *   next_free_offset  – lock-free bump.  Accessed via cmpxchg on its
 *                       64-bit word; monotonic increase, ABA-safe
 *                       (blocks never migrate back into the bump arena,
 *                       they go to free_list_heads[] on free()).
 *   free_list_head    – legacy v1 single-chain head.  Unused on v2
 *                       except during the one-shot v1->v2 upgrade,
 *                       where it is drained under the cold-path
 *                       cxl_lock() into the per-class heads below.
 *   free_list_heads[] – v2 per-size-class LIFO heads, accessed via
 *                       versioned cmpxchg (no allocator lock held).
 *   lock / seq_lock   – legacy TAS words, now used only on cold paths
 *                       (fresh-header init, v1->v2 upgrade, pool
 *                       re-mapping, root publication, xattr recovery
 *                       scan).  Normal-operation fast paths never
 *                       touch them.
 */
struct cxl_alloc_header {
    __u64 magic;             /* Magic number for validation */
    __u32 version;           /* Header version — only v2 is valid on disk;
                              * any other value triggers fresh-init in
                              * fid_cxl_init() (v1 cannot be upgraded in
                              * place because v2 fields overlap bytes
                              * that v1 may have already bump-allocated). */
    __u32 _padding;          /* Padding for alignment */
    size_t next_free_offset; /* Lock-free bump pointer (cmpxchg) */
    size_t free_list_head;   /* v1 legacy; unused on v2 */
    size_t pool_size;        /* Total size of the pool */
    /*
     * v1 TAS words.  Kept in the layout for compatibility and still
     * used on cold paths only — see struct-level comment above.
     */
    volatile int lock;       /* cold-path allocator lock (0 = unlocked) */
    volatile int seq_lock;   /* cold-path seq/metadata lock (0 = unlocked) */

    /* Root of the FLD cache (offset to struct fld_cache in CXL, or 0 if not init) */
    size_t fld_cache_root;

    /* Root of the Sequence Controller state (offset to struct lu_seq_range in CXL) */
    size_t seq_ctrl_root;

    /*
     * xattr_table_root – xattr/metadata domain
     *
     * Offset to the cxl_xattr_table header that anchors the per-object
     * xattr cache (trusted.lma, trusted.lov, trusted.lmv).  0 means the
     * table has not been initialised yet.  Published once under
     * seq_lock (cold path); read thereafter without any CXL lock.
     */
    size_t xattr_table_root;

    /*
     * v2 lock-free per-size-class free lists.  Each entry is a
     * versioned head word (see CXL_HEAD_* helpers above).  Entry 0 is
     * the smallest class, entry CXL_NR_SIZE_CLASSES-1 the largest.
     * Zero-initialised by fresh-header init and by v1->v2 upgrade.
     */
    __u64 free_list_heads[CXL_NR_SIZE_CLASSES];

    /*
     * Reserved for future growth.  Must remain zero on v2 pools.
     * Anything added later should reuse this padding to preserve the
     * published offsets of the fields above.
     */
    __u64 v2_reserved[8];
};

#define CXL_ALLOC_MAGIC 0xC71F1DA110CULL
#define CXL_ALLOC_VERSION_V1 1
#define CXL_ALLOC_VERSION_V2 2
#define CXL_ALLOC_VERSION CXL_ALLOC_VERSION_V2

/*
 * Size classes (bytes).  Each class is a power-of-two multiple of 8.
 * Requests are rounded up to the next class; anything larger than the
 * last class bypasses the free-list fast path and goes straight to the
 * bump allocator.  Exported via fid_cxl_alloc.c.
 */
extern const size_t cxl_size_class_bytes[CXL_NR_SIZE_CLASSES];

/*
 * Node in the free list.
 * Stored within the free memory block itself.
 *
 * Patch 7B: extended with a deterministic guard word (cfb_guard) so that
 * cxl_freelist_pop() can validate a popped block before trusting its
 * next_offset field.  The guard is computed at push time as
 *
 *   cfb_guard = CXL_FREE_BLOCK_MAGIC ^ size ^ offset
 *
 * where @offset is the block's offset inside the CXL pool.  On pop the
 * reader re-derives the expected value from the popped offset and the
 * class size; a mismatch indicates either stale persisted free-list
 * bytes (from a previous mkfs / pool reuse) or torn/concurrent writes
 * on weakly-ordered CXL.  Either way the pop is aborted, the class
 * head is reset, and cxl_freelist_bad_guard is incremented.
 *
 * Size: 24 B with the guard, still fits inside the smallest size class
 * (32 B) so the layout disruption is bounded to one extra 8-byte field
 * and the existing call sites continue to round their minimum
 * allocation up to sizeof(struct cxl_free_block).
 */
struct cxl_free_block {
    size_t next_offset; /* Offset to the next free block         */
    size_t size;        /* Size of this block (class bytes)      */
    __u64  cfb_guard;   /* MAGIC ^ size ^ offset (Patch 7B)      */
};

/*
 * Deterministic guard magic for struct cxl_free_block.  Chosen as a
 * non-zero, non-trivial constant so that uninitialised CXL bytes
 * (typically 0x00…00 or 0xff…ff after mkfs) are extremely unlikely to
 * decode as a valid guard.
 */
#define CXL_FREE_BLOCK_MAGIC 0xCFB1AD7BD5A1E700ULL

/*
 * cxl_fb_guard_calc - compute the expected guard word for a free block.
 *
 * @size:   the size-class bytes the block belongs to (must match the
 *          class that the head word indexes).
 * @offset: the block's offset inside the CXL pool (must be the same
 *          offset that is stored in the head word).
 *
 * Header-inline so the validator in cxl_freelist_pop() folds cleanly.
 */
static inline __u64 cxl_fb_guard_calc(size_t size, __u64 offset)
{
	return CXL_FREE_BLOCK_MAGIC ^ (__u64)size ^ offset;
}

/* Initialize the CXL allocator. Maps the device. */
int fid_cxl_init(void);

/* Finalize the CXL allocator. Unmaps the device. */
void fid_cxl_fini(void);

/**
 * fid_cxl_ensure_pool - Ensure any allocation pool (CXL or DRAM) is ready.
 *
 * Implements three-level fallback:
 *   1. Real CXL DAX hardware
 *   2. DRAM pool aliased as CXL (cxl_fallback_dram=1 or cxl_test_dram=1)
 *   3. Neither – returns -ENODEV; caller must use OBD_ALLOC
 *
 * Returns 0 if a pool is available, -ENODEV otherwise.
 */
int fid_cxl_ensure_pool(void);

// cxl_lock – cold-path allocator domain lock.
//
// In v2 the allocator fast path (bump + per-size-class free list) is
// lock-free; cxl_lock()/cxl_unlock() are retained only for cold paths:
// fresh-header init, pool re-mapping, v1->v2 upgrade, and the clear-
// stale-state path in fid_cxl_init().  Normal operation never takes it.
void cxl_lock(struct cxl_alloc_header *header);

/*
 * cxl_lock_timed - bounded-wait acquisition for the allocator-domain lock.
 *
 * Cold-path only in v2 (see cxl_lock above).  Returns 0 on success,
 * -EBUSY when the per-acquire timeout elapses (see cxl_lock_timeout_ms
 * module parameter; default 50 ms).  Callers must NOT proceed to touch
 * the CXL header on -EBUSY — the lock is not held.
 */
int  cxl_lock_timed(struct cxl_alloc_header *header);

// cxl_unlock – cold-path allocator domain unlock.
void cxl_unlock(struct cxl_alloc_header *header);

/*
 * cxl_hw_present - true when a real CXL/DAX device is in use.
 *
 * Exported from fid_cxl_alloc.c so that inline lock helpers in this header
 * can decide whether to issue serialising x86 fences (only needed for
 * non-cache-coherent CXL memory) or cheap smp barriers (sufficient for DRAM).
 *
 * Set to true by fid_cxl_init() when /dev/dax0.0 is mapped successfully.
 * Remains false in DRAM test/fallback mode.
 */
extern bool cxl_hw_present;

/*
 * Allocator lock contention counters (gated by cxl_alloc_debug module param).
 *
 * cxl_alloc_lock_wait_ns    – cumulative nanoseconds spent spinning inside
 *                             cxl_lock() before the CAS succeeds.  Divide by
 *                             the number of fid_cxl_alloc()/fid_cxl_free()
 *                             calls to get the mean lock-wait per operation.
 *
 * cxl_alloc_contention_count – number of cxl_lock() calls that spun at least
 *                             once (first CAS failed).  Use to compute the
 *                             contention rate: count / total_alloc_calls.
 *
 * Both are reset when cxl_alloc_debug is written as 0.
 */
extern atomic64_t cxl_alloc_lock_wait_ns;
extern atomic64_t cxl_alloc_contention_count;

/*
 * cxl_seq_lock / cxl_seq_unlock – seq/metadata domain
 *
 * Protects fld_cache_root, seq_ctrl_root, and all FLD cache list
 * and sequence-controller R/M/W operations.  Implemented as static
 * inline (same spin pattern as cxl_lock/cxl_unlock) so that fld.ko
 * and fid.ko can use them without additional exported-symbol imports.
 */
static inline void cxl_seq_lock(struct cxl_alloc_header *header)
{
	while (!__sync_bool_compare_and_swap(&header->seq_lock, 0, 1))
		cpu_relax();
	/*
	 * Acquire barrier.
	 * On real CXL hardware: lfence ensures stale cache lines are not used.
	 * On DRAM (cache-coherent): smp_rmb() is a compiler barrier on x86 TSO
	 * and avoids the costly serialising lfence (~50-100 cycles).
	 */
	if (cxl_hw_present)
		memory_lfence();
	else
		smp_rmb();
}

static inline void cxl_seq_unlock(struct cxl_alloc_header *header)
{
	/*
	 * Release barrier.
	 * On real CXL hardware: sfence ensures stores reach persistent memory.
	 * On DRAM: smp_wmb() (compiler barrier on x86 TSO) is sufficient.
	 */
	if (cxl_hw_present)
		memory_sfence();
	else
		smp_wmb();
	WRITE_ONCE(header->seq_lock, 0);
}

// cxl base
void *fid_cxl_base(void);

/* Allocate memory from the CXL pool. 
 * Replaces OBD_ALLOC_PTR. 
 * Returns pointer to allocated memory or NULL on failure.
 */
void *fid_cxl_alloc(size_t size);
void *fid_cxl_alloc_uninit(size_t size, size_t align);

/* Free memory to the CXL pool.
 * Replaces OBD_FREE_PTR.
 */
void fid_cxl_free(void *ptr, size_t size);

/* 
 * Get the base address of the CXL mapping. 
 * Useful for offset calculations if needed.
 */
void *fid_cxl_base(void);

/*
 * Atomic FLD Update Helper
 * 
 * Atomically updates a pointer to a new value in CXL.
 * Used for updating fld_cache_entry->fce_data.
 * 
 * @ptr_addr: Address of the pointer to update (e.g. &entry->fce_data)
 * @new_data: Pointer to the new data (already in CXL and flushed)
 * 
 * Returns 0 on success.
 */
int fid_cxl_atomic_update(void * volatile *ptr_addr, void *new_data);

/*
 * Helper to get/set the FLD cache root in the CXL header.
 */
void *fid_cxl_get_fld_cache(void);
void fid_cxl_set_fld_cache(void *cache);

/*
 * Helper to get/set the Sequence Controller root in the CXL header.
 */
void *fid_cxl_get_seq_ctrl(void);
void fid_cxl_set_seq_ctrl(void *ctrl);

/**
 * Offset validation and conversion helpers
 *
 * These functions handle safe conversion between CXL offsets and kernel pointers
 */

/**
 * Check if a CXL offset is valid
 * Returns true if offset points to valid CXL memory
 */
bool fid_cxl_offset_is_valid(size_t offset);

/**
 * Convert CXL offset to kernel pointer with validation
 * Returns NULL if offset is invalid
 */
void *fid_cxl_offset_to_ptr(size_t offset);

/**
 * Convert kernel pointer to CXL offset
 * Returns 0 if pointer is not in CXL range
 */
size_t fid_cxl_ptr_to_offset(void *ptr);

/**
 * Check if pointer is in CXL memory range
 * Returns true if pointer points to CXL memory
 */
bool fid_cxl_ptr_is_cxl(const void *ptr);

/**
 * Check if a CXL DAX device is present.
 *
 * Returns true if /dev/dax0.0 was detected.
 */
bool fid_cxl_device_present(void);

/**
 * Check if CXL allocator is initialized and ready.
 */
bool fid_cxl_ready(void);

/**
 * Check if strict targeted CXL allocation policy is enabled.
 */
bool fid_cxl_force_alloc_enabled(void);

/**
 * Check if CXL pool is true shared memory (memremap) or fallback (vzalloc)
 *
 * Returns true if using real CXL/DAX device where memory is truly shared
 * across nodes. Returns false if using vzalloc fallback where each kernel
 * instance has private memory.
 *
 * This distinction is critical for deciding whether to use global roots
 * (fld_cache_root, seq_ctrl_root) in the CXL header:
 * - True CXL: Global roots allow cross-node cache sharing
 * - vzalloc: Each server (MDT/OST) needs independent caches
 */
bool fid_cxl_is_shared_memory(void);

/**
 * fid_cxl_alloc_targeted - Targeted metadata allocation policy wrapper
 * @size: size in bytes to allocate
 * @tag: short caller tag for logging
 *
 * Policy:
 * - If CXL device is present and strict mode enabled, allocate from CXL only.
 * - If CXL device is absent, fall back to hybrid allocator behavior.
 */
void *fid_cxl_alloc_targeted(size_t size, const char *tag);

/**
 * fid_cxl_alloc_hybrid - Allocate memory, trying CXL first, OBD fallback
 * @size: Size in bytes to allocate
 *
 * This function attempts CXL allocation first. If CXL is not available
 * or the allocation fails, it falls back to OBD_ALLOC (kernel memory).
 *
 * Returns pointer to allocated memory, or NULL on failure.
 * Caller must use fid_cxl_free_hybrid() to free.
 */
void *fid_cxl_alloc_hybrid(size_t size);

/**
 * fid_cxl_free_hybrid - Free memory allocated by fid_cxl_alloc_hybrid
 * @ptr: Pointer to free
 * @size: Size that was allocated
 *
 * Automatically detects whether memory is CXL or kernel and frees accordingly.
 */
void fid_cxl_free_hybrid(void *ptr, size_t size);

/*
 * ============================================================================
 * DRAM Test Mode API (for testing without CXL hardware)
 * ============================================================================
 *
 * These functions provide a DRAM-backed test allocator that mimics CXL
 * allocation behavior. This is useful for development and testing without
 * requiring actual CXL devices.
 *
 * IMPORTANT: DRAM test mode is NOT a replacement for CXL:
 * - NOT persistent across reboots
 * - NOT shared across nodes
 * - FOR TESTING ONLY
 *
 * Enable via module parameter: modprobe obdclass cxl_test_dram=1
 * Or at runtime: echo 1 > /sys/module/obdclass/parameters/cxl_test_dram
 */

/**
 * fid_cxl_test_mode_enabled - Check if DRAM test mode is active
 *
 * Returns: true if DRAM test mode is enabled and initialized
 */
bool fid_cxl_test_mode_enabled(void);

/**
 * fid_cxl_dram_test_init - Initialize DRAM test mode
 *
 * Explicitly initialize DRAM test mode and run self-check validation.
 * Call this to pre-initialize the test pool before first allocation.
 *
 * Returns: 0 on success, negative error code on failure
 */
int fid_cxl_dram_test_init(void);

/**
 * fid_cxl_dram_test_fini - Finalize DRAM test mode
 *
 * Free the DRAM test pool and clean up resources.
 */
void fid_cxl_dram_test_fini(void);

/**
 * fid_cxl_get_allocator_status - Get current allocator status for debugging
 * @buf: Buffer to write status string
 * @buf_size: Size of buffer
 *
 * Returns: Number of bytes written to buf
 */
int fid_cxl_get_allocator_status(char *buf, size_t buf_size);

/*
 * Instrumentation counters exported from fid_cxl_alloc.c.
 *
 * cxl_pool_exhausted_count - number of times the pool bump pointer hit the
 *   pool limit (no free-list block and no space left).  A non-zero value
 *   means the pool is undersized and cxl_test_dram_size_mb should be raised.
 */
extern atomic64_t cxl_pool_exhausted_count;

/*
 * Patch 7B: free-list/allocator diagnostic counters.
 *
 * cxl_freelist_bad_head           – number of pops that found an
 *                                   out-of-range head offset and reset
 *                                   the class head to 0.
 * cxl_freelist_bad_guard          – number of pops that read a block
 *                                   whose cfb_guard did not match the
 *                                   value derived from MAGIC ^ size ^
 *                                   offset; head reset, block dropped.
 * cxl_freelist_head_changed_retry – number of pops that re-read the
 *                                   class head after refreshing the
 *                                   block and observed a different
 *                                   head value, forcing a retry before
 *                                   the publishing CAS.
 * cxl_alloc_64b_aligned           – number of fid_cxl_alloc() bumps on
 *                                   real CXL that were forced to a
 *                                   64-byte aligned start because the
 *                                   request mapped to size_class >= 1
 *                                   (the 64 B / 128 B / 256 B / … shared
 *                                   metadata classes).
 *
 * These are best-effort transitional diagnostics; see the Patch 7B
 * design note in fid_cxl_alloc.c for why CAS-based push/pop remains a
 * non-TraCT mechanism that a future allocator patch must replace.
 */
extern atomic64_t cxl_freelist_bad_head;
extern atomic64_t cxl_freelist_bad_guard;
extern atomic64_t cxl_freelist_head_changed_retry;
extern atomic64_t cxl_alloc_64b_aligned;

/* =========================================================================
 * Fixed-size object freelist pool
 *
 * fid_cxl_pool provides O(1) alloc/free for a fixed number of fixed-size
 * objects.  At init time the pool allocates @cap objects from the CXL/DRAM
 * arena (via fid_cxl_alloc) and stacks the pointers in a kernel-DRAM array.
 * alloc() pops from the stack; free() pushes back.  No allocator lock
 * contention on the hot path — only the pool's own spinlock is held for the
 * duration of a single pointer push/pop.
 *
 * Typical usage:
 *   struct fid_cxl_pool g_entry_pool;
 *   fid_cxl_pool_init(&g_entry_pool, sizeof(struct cxl_xattr_entry), 1024);
 *   ...
 *   entry = fid_cxl_pool_alloc(&g_entry_pool);     // O(1)
 *   fid_cxl_pool_free(&g_entry_pool, entry);        // O(1)
 *   fid_cxl_pool_fini(&g_entry_pool);
 * =========================================================================
 */

/**
 * struct fid_cxl_pool - fixed-size object freelist (kernel-DRAM state).
 *
 * The pool struct itself lives in kernel DRAM.  The managed objects are
 * allocated from the CXL/DRAM arena (fid_cxl_alloc) at init time and
 * remain there until pool_fini().  Because objects are CXL-resident,
 * all offset-based addressing conventions are preserved.
 *
 * Concurrency: fcp_lock serialises push/pop.  The lock hold time is one
 * pointer load/store — negligible under any contention level.
 */
struct fid_cxl_pool {
	spinlock_t	fcp_lock;	/* protects fcp_stack / fcp_top        */
	void	      **fcp_stack;	/* kernel-DRAM array of free obj ptrs  */
	int		fcp_cap;	/* total capacity (# objects)          */
	int		fcp_top;	/* stack top (# free slots; 0 = empty) */
	size_t		fcp_obj_size;	/* per-object allocation size          */
	atomic64_t	fcp_allocs;	/* lifetime alloc count                */
	atomic64_t	fcp_frees;	/* lifetime free count                 */
	atomic64_t	fcp_exhausted;	/* times alloc found pool empty        */
};

/**
 * fid_cxl_pool_init - initialise a pool and pre-allocate all objects.
 * @pool:     uninitialized pool struct (in kernel DRAM)
 * @obj_size: size of each object (bytes)
 * @cap:      number of objects to pre-allocate
 *
 * Allocates @cap objects via fid_cxl_alloc() (CXL or DRAM fallback).
 * If the CXL arena is unavailable objects are allocated via OBD_ALLOC.
 * Returns 0 on success; -ENOMEM if object allocation partially fails
 * (pool is usable with fewer objects than requested).
 */
int fid_cxl_pool_init(struct fid_cxl_pool *pool, size_t obj_size, int cap);

/**
 * fid_cxl_pool_alloc - pop one object from the pool.
 *
 * Returns a pointer to a pre-allocated object, or NULL if the pool is
 * exhausted (increments fcp_exhausted; caller should fall back to
 * fid_cxl_alloc()).
 */
void *fid_cxl_pool_alloc(struct fid_cxl_pool *pool);

/**
 * fid_cxl_pool_free - push one object back onto the pool stack.
 *
 * @ptr must point to an object that was previously returned by
 * fid_cxl_pool_alloc() from the same pool.  Pushing more objects than
 * the pool's capacity is a bug; a WARN_ON_ONCE fires in that case and
 * the extra object is freed via fid_cxl_free_hybrid().
 */
void fid_cxl_pool_free(struct fid_cxl_pool *pool, void *ptr);

/**
 * fid_cxl_pool_fini - drain the pool and free all remaining objects.
 *
 * Must be called exactly once when the subsystem shuts down.  Pops every
 * entry from the stack and frees it via fid_cxl_free_hybrid().
 */
void fid_cxl_pool_fini(struct fid_cxl_pool *pool);

#endif /* FID_CXL_ALLOC_H */
