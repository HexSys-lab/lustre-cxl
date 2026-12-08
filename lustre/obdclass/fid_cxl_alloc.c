#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/delay.h> /* formerly for udelay; kept for ratelimit deps */
#include <linux/fcntl.h>   // For open() flags
#include <linux/io.h>      // For memremap
#include <linux/vmalloc.h> // For vzalloc/vfree
#include <linux/moduleparam.h> // For module_param
#include <linux/atomic.h>  // For atomic64_t
#include <linux/spinlock.h>
#include <obd_support.h>   // For OBD_ALLOC/OBD_FREE
#include <fid_cxl_alloc.h> // Header file for CXL FID allocation

#define CXL_DEV_PATH "/dev/dax0.0"

/*
 * Default size of the CXL region the allocator manages, in bytes.
 *
 * Historical value was a hard-coded 2 MB.  On a 128 GB DAX device that is
 * not only wasteful but actively harmful: realistic mdtest workloads
 * generate enough (FID × kind) xattr entries (up to 3 kinds/FID) plus
 * FLD cache entries and sequence-controller state to bump the pool
 * pointer past 2 MB once every populate() that outgrows the pre-allocated
 * payload pool falls through to fid_cxl_alloc().  When that happens
 * every subsequent alloc serialises on the single header->lock CAS and
 * emits "[CXL_FID]: CXL lock contention" under concurrency.
 *
 * The default is now 64 MB, overridable at modprobe time with
 * cxl_pool_size_mb=<N>.  Sizing is capped by whatever the DAX device
 * physically exposes; memremap() will fail loudly if the requested
 * mapping exceeds the device size.
 */
#define CXL_POOL_SIZE_DEFAULT_MB 64
#define CXL_POOL_SIZE_MIN_MB      2
#define CXL_POOL_SIZE_MAX_MB   131072 

/*
This is problematic: the pool size won't change, 
even after modprobe with a larger size.  
The pool gets exhausted and the allocation fails.  
Changing from to  

sudo modprobe obdclass cxl_pool_size_mb=4096 cxl_xattr_node_id=0
sudo modprobe fld fld_node_id=0
to
sudo modprobe obdclass cxl_pool_size_mb=12288 cxl_xattr_node_id=0
sudo modprobe fld fld_node_id=0


Still: [ +0.000783] [CXL_FID]: pool exhausted (size=8608809472 exhaustions=1) -- increase cxl_pool_size_mb 
[ +0.000391] [CXL_XATTR_ARRAY]: allocation failed: requested=8608809472 bytes (8210 MiB) capacity=16777216 pool_size=4294967296 next_free=263872

Let's go with 131,072 from here
*/

/*
 * DRAM Test Pool Size - same default as CXL for testing compatibility.
 * The effective size is the module parameter cxl_test_dram_size_mb,
 * not this macro, but the macro remains for symbolic parity.
 */
#define DRAM_TEST_POOL_SIZE (CXL_POOL_SIZE_DEFAULT_MB * 1024 * 1024)

// declare cxl dev phys addr
// sudo cat /sys/bus/dax/devices/dax0.0/mapping0/start
// 0x8080000000
// sudo cat /sys/bus/dax/devices/dax0.0/mapping0/end
// 0xa07fffffff
// sudo cat /sys/bus/dax/devices/dax0.0/mapping0/page_offset
// 0x0

// static struct file *cxl_filp = NULL;
static bool cxl_inited = false;
static bool cxl_init_failed = false;  /* True if init was attempted and failed */
static bool cxl_device_present = false; /* True if /dev/dax0.0 is present */
static void *cxl_addr = NULL;

/*
 * cxl_hw_present - exported mirror of cxl_device_present for use by inline
 * lock helpers in fid_cxl_alloc.h (cxl_seq_lock/cxl_seq_unlock).
 *
 * Set to true only when real CXL/DAX hardware is mapped.  Stays false in
 * DRAM test/fallback mode so the inline helpers can skip expensive x86
 * serialising fences (lfence/sfence) that are unnecessary for DRAM.
 */
bool cxl_hw_present;
EXPORT_SYMBOL(cxl_hw_present);

/*
 * Pool-exhaustion counter.  Incremented every time fid_cxl_alloc() fails
 * because the bump pointer has reached the pool limit.  A non-zero value
 * at test end means the DRAM pool is undersized for the workload and
 * cxl_test_dram_size_mb should be increased.
 *
 * Exported so that debugfs/procfs helpers can surface it to user space.
 */
atomic64_t cxl_pool_exhausted_count = ATOMIC64_INIT(0);
EXPORT_SYMBOL(cxl_pool_exhausted_count);

/*
 * Patch 7B free-list/allocator diagnostic counters.  See header for
 * the per-counter semantics.  Updated unconditionally on the relevant
 * paths (no debug gate); the events are rare enough on a healthy pool
 * that the atomic increments do not show up in profiles.
 */
atomic64_t cxl_freelist_bad_head           = ATOMIC64_INIT(0);
atomic64_t cxl_freelist_bad_guard          = ATOMIC64_INIT(0);
atomic64_t cxl_freelist_head_changed_retry = ATOMIC64_INIT(0);
atomic64_t cxl_alloc_64b_aligned           = ATOMIC64_INIT(0);
EXPORT_SYMBOL(cxl_freelist_bad_head);
EXPORT_SYMBOL(cxl_freelist_bad_guard);
EXPORT_SYMBOL(cxl_freelist_head_changed_retry);
EXPORT_SYMBOL(cxl_alloc_64b_aligned);

/*
 * Allocator lock contention counters.
 *
 * cxl_alloc_lock_wait_ns  – total nanoseconds spent spinning in cxl_lock()
 *                           waiting to acquire the allocator lock.  Divide by
 *                           cxl_pool_alloc_count to get mean lock-wait per call.
 *
 * cxl_alloc_contention_count – number of cxl_lock() calls that had to spin at
 *                           least once (i.e. the first CAS failed).  Useful for
 *                           computing the contention rate:
 *                             contention_rate = contention_count / alloc_count
 *
 * Both counters are updated only when cxl_alloc_debug != 0 to keep the fast
 * path free of ktime_get_ns() calls.  Reset by writing 0 to cxl_alloc_debug.
 */
atomic64_t cxl_alloc_lock_wait_ns    = ATOMIC64_INIT(0);
atomic64_t cxl_alloc_contention_count = ATOMIC64_INIT(0);
EXPORT_SYMBOL(cxl_alloc_lock_wait_ns);
EXPORT_SYMBOL(cxl_alloc_contention_count);

/*
 * ============================================================================
 * DRAM Test Mode Configuration
 * ============================================================================
 *
 * When CXL hardware is not available, this test mode allows exercising the
 * same allocation logic using a DRAM-backed pool (vzalloc). This is useful
 * for development and testing without requiring actual CXL devices.
 *
 * IMPORTANT DIFFERENCES FROM PRODUCTION CXL:
 * - NOT persistent across reboots (DRAM is volatile)
 * - NOT shared across nodes (each kernel instance has its own pool)
 * - Does NOT set fld_cache_root/seq_ctrl_root (avoids multi-MDT corruption)
 * - Explicitly opt-in via module parameter (default: disabled)
 *
 * Usage:
 *   modprobe obdclass cxl_test_dram=1
 *   # or at runtime (before first allocation):
 *   echo 1 > /sys/module/obdclass/parameters/cxl_test_dram
 */

/* Module parameter: Enable DRAM-backed test allocator (default: 0 = disabled) */
static int cxl_test_dram = 0;
module_param(cxl_test_dram, int, 0644);
MODULE_PARM_DESC(cxl_test_dram,
		 "Enable DRAM-backed test allocator when CXL is unavailable "
		 "(0=disabled [default], 1=enabled). For testing only.");

/*
 * Module parameter: Auto-enable DRAM fallback when CXL is unavailable
 * Default: 0 (disabled) - do NOT automatically activate the 32 MB DRAM pool
 * when CXL hardware is absent.  When disabled, nodes without /dev/dax0.0
 * fall back cleanly to OBD_ALLOC for all metadata structures (the correct
 * behavior on OST and client nodes).
 *
 * Set to 1 explicitly in /etc/modprobe.d/lustre.conf on MDT nodes that need
 * DRAM-backed CXL emulation for development or testing without real hardware:
 *   # MDT nodes only:
 *   options obdclass cxl_fallback_dram=1
 */
static int cxl_fallback_dram = 0;
module_param(cxl_fallback_dram, int, 0644);
MODULE_PARM_DESC(cxl_fallback_dram,
		 "Auto-enable DRAM test mode when CXL hardware is unavailable "
		 "(1=enabled, 0=disabled [default]). MDT nodes only.");

/*
 * Module parameter: force targeted metadata allocations to use CXL when CXL
 * hardware is present. If CXL is present and allocation fails, fail loudly
 * instead of falling back to DRAM/OBD.
 */
static int force_cxl_alloc = 1;
module_param(force_cxl_alloc, int, 0644);
MODULE_PARM_DESC(force_cxl_alloc,
		 "Force targeted FLD/seq/FID metadata allocations to use CXL "
		 "when CXL device is present (1=enabled [default], 0=disabled).");

/* Module parameter: DRAM test pool size in MB (default: 32MB)
 *
 * The xattr cache stores one entry struct (~88 bytes) and one payload buffer
 * (~40-200 bytes) per (FID, kind) tuple.  A typical mdtest run with 48K files
 * and LMA+LOV xattrs requires ~48000 * 2 * ~168 bytes ≈ 16 MB minimum.
 * Using 32 MB gives comfortable headroom and avoids pool exhaustion that
 * degrades cache hit rate and causes high variance across iterations.
 */
static int cxl_test_dram_size_mb = 32;
module_param(cxl_test_dram_size_mb, int, 0444);
MODULE_PARM_DESC(cxl_test_dram_size_mb,
		 "DRAM test pool size in MB (default: 32). Read-only after module load.");

/*
 * Module parameter: CXL-device region size in MB.
 *
 * Controls how large a window of the physical DAX device the allocator
 * maps and manages.  Default is CXL_POOL_SIZE_DEFAULT_MB (64 MB).  Set
 * larger (e.g. 512, 1024) for multi-process metadata workloads that
 * produce many LOV/LMA/LMV cache entries; set smaller only if you are
 * deliberately stress-testing pool-exhaustion paths.
 *
 * Clamped to [CXL_POOL_SIZE_MIN_MB, CXL_POOL_SIZE_MAX_MB].  Must be set
 * before the first allocation (typically at modprobe time) because the
 * device mapping is created once in fid_cxl_init().
 */
static unsigned long cxl_phys_addr = 0x8080000000UL;
module_param(cxl_phys_addr, ulong, 0444);
MODULE_PARM_DESC(cxl_phys_addr, "Physical start of the DAX device");

static int cxl_pool_size_mb = CXL_POOL_SIZE_DEFAULT_MB;
module_param(cxl_pool_size_mb, int, 0444);
MODULE_PARM_DESC(cxl_pool_size_mb,
		 "CXL-device region size managed by the allocator, in MB "
		 "(default: 64). Read-only after module load.");

static inline size_t cxl_pool_size_bytes(void)
{
	int mb = cxl_pool_size_mb;

	if (mb < CXL_POOL_SIZE_MIN_MB)
		mb = CXL_POOL_SIZE_MIN_MB;
	if (mb > CXL_POOL_SIZE_MAX_MB)
		mb = CXL_POOL_SIZE_MAX_MB;
	return (size_t)mb * 1024 * 1024;
}

/*
 * Module parameter: enable allocator lock contention timing.
 *
 * When non-zero, cxl_lock() measures the nanoseconds spent spinning before
 * acquiring the allocator lock and adds the result to cxl_alloc_lock_wait_ns.
 * It also increments cxl_alloc_contention_count for every call that had to
 * spin at least once.  Writing 0 resets both counters.
 *
 * Set to 1 before a benchmark, read the counters afterwards:
 *   echo 1 > /sys/module/obdclass/parameters/cxl_alloc_debug
 *   <run workload>
 *   # read cxl_alloc_lock_wait_ns, cxl_alloc_contention_count via debugfs
 *   echo 0 > /sys/module/obdclass/parameters/cxl_alloc_debug
 */
static int cxl_alloc_debug;

static int cxl_alloc_debug_set(const char *val, const struct kernel_param *kp)
{
	int rc = param_set_int(val, kp);

	if (rc)
		return rc;
	/* Writing 0 resets the contention counters. */
	if (!cxl_alloc_debug) {
		atomic64_set(&cxl_alloc_lock_wait_ns, 0);
		atomic64_set(&cxl_alloc_contention_count, 0);
	}
	return 0;
}

static const struct kernel_param_ops cxl_alloc_debug_ops = {
	.set = cxl_alloc_debug_set,
	.get = param_get_int,
};

module_param_cb(cxl_alloc_debug, &cxl_alloc_debug_ops, &cxl_alloc_debug, 0644);
MODULE_PARM_DESC(cxl_alloc_debug,
		 "Enable CXL allocator lock contention timing "
		 "(0=off [default], 1=on). Writing 0 resets counters.");

/*
 * Module parameter: upper bound (in milliseconds) for cxl_lock_timed() spin
 * before it gives up and returns -EBUSY.
 *
 * Set the default aggressively low (50 ms).  The lock protects only the
 * allocator bump pointer / free list, so expected hold time is < 1 µs.
 * A wait of tens of milliseconds therefore means another node is either
 * stuck in a long operation under the same lock or has died while
 * holding it; either way the local thread is better served by failing
 * the allocation and letting fid_cxl_alloc_hybrid() fall back to
 * OBD_ALLOC than by hanging the MDS/OSS connect handler (which
 * surfaces on the client as mds_connect rc=-11 -EAGAIN loops).
 *
 * 0 disables the timeout (unbounded spin, legacy behaviour).
 */
static int cxl_lock_timeout_ms = 50;
module_param(cxl_lock_timeout_ms, int, 0644);
MODULE_PARM_DESC(cxl_lock_timeout_ms,
		 "cxl_lock_timed() per-acquire timeout in milliseconds "
		 "(default: 50; 0 = unbounded). On timeout the caller "
		 "receives -EBUSY and falls back to OBD_ALLOC.");

/*
 * Local (per-node) lock-holder tracking for diagnostics.
 *
 * The CXL header's TAS lock word is a single bit shared across nodes, so
 * there is no cheap way to identify a remote holder.  But the local
 * holder is typically the interesting one: when the test MDT1
 * (S7) goes into mds_connect -EAGAIN, every contention warning today
 * prints "CXL lock contention" with no attribution.  Recording the
 * local pid + acquisition ktime lets us tell whether THIS node is the
 * offender (at which point the stack trace of that pid pinpoints the
 * long-hold site) or whether another node is.
 */
static atomic_t  cxl_lock_holder_pid = ATOMIC_INIT(0);
static u64       cxl_lock_holder_acquired_ns;


/* DRAM test pool state */
static bool dram_test_inited = false;
static void *dram_test_addr = NULL;
static size_t dram_test_pool_size = 0;

/*
 * =====================================================================
 * v2 lock-free allocator support
 * =====================================================================
 *
 * Size classes for the per-class free-list LIFOs.  Each class must be
 * at least sizeof(struct cxl_free_block) (to hold the in-block next_offset
 * + size fields).  Classes are chosen to cover the hot call sites:
 *
 *   32  B  – lu_seq_range (~24 B) with rounding
 *   64  B  – fld_cache_entry-ish headers / small structs
 *  128  B  – cxl_xattr_entry (small xattr metadata)
 *  256  B  – CXL_XATTR_SMALL_PAYLOAD
 *  512  B  – mid-size xattr payloads
 * 1024  B
 * 2048  B
 * 4096  B  – catch-all for one-off table slots
 *
 * Requests larger than the last class skip the free-list fast path.
 */
const size_t cxl_size_class_bytes[CXL_NR_SIZE_CLASSES] = {
	32, 64, 128, 256, 512, 1024, 2048, 4096,
};
EXPORT_SYMBOL(cxl_size_class_bytes);

/*
 * size_class_idx - map a request size to the smallest class index that
 * fits it, or -1 if the request is larger than the biggest class.
 */
static inline int size_class_idx(size_t size)
{
	int i;

	for (i = 0; i < CXL_NR_SIZE_CLASSES; i++) {
		if (size <= cxl_size_class_bytes[i])
			return i;
	}
	return -1;
}

/*
 * Accessors for next_free_offset as a 64-bit atomic word.
 *
 * On all supported architectures for this codebase, size_t is u64 and
 * the field is 8-byte aligned inside the header (magic+version+pad =
 * 16 bytes).  We address it via u64* for cmpxchg; alignment is checked
 * at init.
 */
static inline u64 *cxl_hdr_bump_word(struct cxl_alloc_header *hdr)
{
	return (u64 *)&hdr->next_free_offset;
}

/*
 * cxl_bump_cas - Lock-free bump allocation.
 *
 * Returns the successfully-allocated offset on success, or 0 on
 * exhaustion.  @size must already be aligned to sizeof(void *).
 * @align is the required start-offset alignment in bytes (must be a
 * power of two).  Patch 7B uses @align = 64 for shared CXL metadata
 * size classes (see size_class_align_bytes()) so that __aligned(64)
 * structures handed back by fid_cxl_alloc() actually begin on a
 * cacheline boundary, which is required by the TraCT CICL rule that
 * independent allocator contexts must not share cachelines.
 *
 * The CAS loop is ABA-safe without a tag word: next_free_offset is
 * strictly monotonic — nothing ever reduces it.  Freed blocks are
 * returned to the per-class free-list LIFOs, not to the bump arena.
 */
static size_t cxl_bump_cas_word(u64 *word, size_t pool, size_t size,
				size_t align, bool is_cxl)
{
	u64 old, new_off, start;

	if (align < sizeof(void *))
		align = sizeof(void *);

	for (;;) {
		if (is_cxl)
			invalidate_region((void *)word, sizeof(*word));
		old = READ_ONCE(*word);
		start = ALIGN((size_t)old, align);
		new_off = start + size;
		if (new_off > pool)
			return 0;	/* exhausted */

		if (__sync_bool_compare_and_swap(word, old, (u64)new_off)) {
			if (is_cxl)
				flush_region_and_sfence((void *)word,
							sizeof(*word));
			return (size_t)start;
		}
		cpu_relax();
	}
}

/* Legacy entry point: the single shared bump word, whole pool.  Used by
 * the DRAM test pool only, which is never shared between nodes. */
static size_t cxl_bump_cas(struct cxl_alloc_header *hdr, size_t size,
			   size_t align, bool is_cxl)
{
	return cxl_bump_cas_word(cxl_hdr_bump_word(hdr), hdr->pool_size,
				 size, align, is_cxl);
}

/*
 * Per-node allocation arenas.
 *
 * LOCK CMPXCHG is not reliable between hosts on CXL Type-3 memory, so a
 * bump pointer or free-list head shared by all nodes can hand the same
 * block to two nodes; the second owner's memset then zeroes the first
 * owner's data (seen as an all-zero FLD range and the fld_fix_new_list
 * LBUG when the fourth MDT registers).
 *
 * Each node therefore allocates only from its own slice of the pool and
 * is the only writer of its own bump pointer and free-list heads:
 *
 *   node 0      [header, pool - 7 * S)   legacy header words, as before
 *   node k>=1   [pool - k * S, pool - (k - 1) * S)
 *
 * with S = pool_size / 16 rounded down to 2 MiB.  Node 0 keeps 9/16 of
 * the pool because the node that mounts first creates the big shared
 * tables.  A node's control block is the first 128 bytes of its slice.
 * Every node must load the same cxl_pool_size_mb, and the layout change
 * needs a wiped region.
 */
#define CXL_ARENA_MAX_NODES	8
#define CXL_ARENA_ALIGN		(2UL << 20)
#define CXL_ARENA_MAGIC		0x4c75584152454e41ULL

struct cxl_node_arena {
	__u64 magic;
	__u64 bump;	/* next free pool offset; owner-only writer */
	__u64 reserved[6];
	__u64 free_heads[CXL_NR_SIZE_CLASSES];
};

extern unsigned int cxl_xattr_node_id;	/* cxl_xattr.c, same module */

static DEFINE_SPINLOCK(cxl_arena_init_lock);
static int cxl_arena_ready_node = -1;

static inline size_t cxl_arena_size(const struct cxl_alloc_header *hdr)
{
	return round_down(hdr->pool_size / 16, CXL_ARENA_ALIGN);
}

static inline size_t cxl_arena_base(const struct cxl_alloc_header *hdr,
				    unsigned int node)
{
	return round_down(hdr->pool_size, CXL_ARENA_ALIGN) -
	       (size_t)node * cxl_arena_size(hdr);
}

/* End of the region node 0 may bump-allocate from. */
static inline size_t cxl_node0_limit(const struct cxl_alloc_header *hdr)
{
	if (cxl_arena_size(hdr) < CXL_ARENA_ALIGN)
		return hdr->pool_size;	/* pool too small for arenas */
	return cxl_arena_base(hdr, CXL_ARENA_MAX_NODES - 1);
}

/*
 * Control block of the calling node's arena (node >= 1), initialised on
 * first use.  NULL if the node id or the pool size cannot support one.
 */
static struct cxl_node_arena *cxl_arena_mine(struct cxl_alloc_header *hdr,
					     unsigned int node, bool is_cxl)
{
	struct cxl_node_arena *a;
	size_t base;

	if (node == 0 || node >= CXL_ARENA_MAX_NODES ||
	    cxl_arena_size(hdr) < CXL_ARENA_ALIGN) {
		pr_err_ratelimited("[CXL_FID]: no allocation arena for node id %u (pool %zu bytes)\n",
				   node, (size_t)hdr->pool_size);
		return NULL;
	}

	base = cxl_arena_base(hdr, node);
	a = (struct cxl_node_arena *)((char *)hdr + base);
	if (READ_ONCE(cxl_arena_ready_node) == (int)node)
		return a;

	spin_lock(&cxl_arena_init_lock);
	if (cxl_arena_ready_node != (int)node) {
		if (is_cxl)
			invalidate_region(a, sizeof(*a));
		if (a->magic != CXL_ARENA_MAGIC) {
			memset(a, 0, sizeof(*a));
			a->bump = base + sizeof(*a);
			a->magic = CXL_ARENA_MAGIC;
			if (is_cxl)
				flush_region_and_sfence(a, sizeof(*a));
			pr_info("[CXL_FID]: node %u allocation arena created: [%zu, %zu)\n",
				node, base, base + cxl_arena_size(hdr));
		} else {
			pr_info("[CXL_FID]: node %u allocation arena found: [%zu, %zu) next free %llu\n",
				node, base, base + cxl_arena_size(hdr),
				(unsigned long long)a->bump);
		}
		WRITE_ONCE(cxl_arena_ready_node, (int)node);
	}
	spin_unlock(&cxl_arena_init_lock);
	return a;
}

/* Bump-allocate from the calling node's own region of the shared pool. */
static size_t cxl_node_bump(struct cxl_alloc_header *hdr, size_t size,
			    size_t align, bool is_cxl)
{
	unsigned int node = READ_ONCE(cxl_xattr_node_id);
	struct cxl_node_arena *a;

	if (node == 0)
		return cxl_bump_cas_word(cxl_hdr_bump_word(hdr),
					 cxl_node0_limit(hdr), size, align,
					 is_cxl);

	a = cxl_arena_mine(hdr, node, is_cxl);
	if (!a)
		return 0;
	return cxl_bump_cas_word(&a->bump,
				 cxl_arena_base(hdr, node) + cxl_arena_size(hdr),
				 size, align, is_cxl);
}

/*
 * Free-list heads the calling node may use for @pool_base.  The shared
 * CXL pool gives every node >= 1 its own heads; node 0 and the DRAM
 * test pool use the header's.  NULL means "no free list" (bump only).
 */
static u64 *cxl_free_heads(struct cxl_alloc_header *hdr, void *pool_base,
			   bool is_cxl)
{
	unsigned int node = READ_ONCE(cxl_xattr_node_id);
	struct cxl_node_arena *a;

	if (pool_base != cxl_addr || node == 0)
		return hdr->free_list_heads;

	a = cxl_arena_mine(hdr, node, is_cxl);
	return a ? a->free_heads : NULL;
}

/*
 * size_class_align_bytes - per-class required start alignment.
 *
 * Patch 7B: shared metadata classes (64 B and larger) must start on a
 * 64-byte boundary so that:
 *   - structs marked __aligned(64) (e.g. CXL-resident grant tables,
 *     seqcount words, future TraCT request slots) begin on a cacheline.
 *   - independent allocator contexts do not share a cacheline, in line
 *     with the TraCT CICL rule (Section 4.2 / 4.3).
 *
 * The smallest class (32 B) deliberately retains pointer alignment so
 * that two 32 B objects can still share a 64 B line; the CICL concern
 * does not apply within a single size class.
 */
static inline size_t size_class_align_bytes(int class_idx)
{
	return (class_idx >= 1) ? 64UL : sizeof(void *);
}

/*
 * Per-size-class lock-free LIFO operations (versioned CAS).
 *
 * Each free_list_heads[i] is a 64-bit word packed as <tag:16, offset:48>.
 * Pop: read head, if offset==0 return NULL; compute next from block's
 *   next_offset, CAS head to <tag+1, next>.  If CAS fails, retry.
 * Push: write block->next_offset from old offset, CAS head to
 *   <tag+1, block_off>.  Retry on CAS failure.
 *
 * ABA safety: the 16-bit tag increments on every successful pop AND on
 * every successful push.  For ABA to occur with wrap-around, the same
 * block would have to be popped+pushed 65536 times between our read of
 * @old and our CAS — extremely unlikely for a cluster allocator with
 * on-the-order-of millisecond operation latencies on real CXL.
 *
 * Patch 7B note on TraCT compliance:
 *   CXL Type-3 memory does not provide reliable cross-host atomics, so
 *   the LOCK CMPXCHG used here is a transitional mechanism only.  Patch
 *   7B narrows the corruption window by adding (a) FP-style refresh of
 *   both the head word and the candidate block before reading their
 *   contents, (b) a deterministic guard word stamped into every pushed
 *   block, (c) a coherence double-check that re-reads the head after
 *   refreshing the block, and (d) a hard size/range validator on the
 *   popped offset.  A future allocator patch must replace these shared
 *   CAS sites with a TraCT-style request/grant ownership protocol (see
 *   Section 4.2 / Algorithm 1) or with per-node local free lists.
 */
static void *cxl_freelist_pop(struct cxl_alloc_header *hdr, int class_idx,
			      void *pool_base, size_t pool_size, bool is_cxl)
{
	u64 *heads = cxl_free_heads(hdr, pool_base, is_cxl);
	u64 *head_word;
	const size_t class_bytes = cxl_size_class_bytes[class_idx];
	u64 old, recheck, new_head, off;
	struct cxl_free_block *block;
	u64 next_off;
	u64 expected_guard;

	if (!heads)
		return NULL;
	head_word = &heads[class_idx];

	for (;;) {
		/*
		 * FP rule: refresh the head before reading it.  Without this
		 * a stale CPU-cached value can produce a "valid" offset that
		 * has long since been popped on another node.
		 */
		if (is_cxl)
			invalidate_region((void *)head_word,
					  sizeof(*head_word));
		old = READ_ONCE(*head_word);
		off = cxl_head_offset(old);
		if (off == 0)
			return NULL;	/* empty */

		/*
		 * Range-validate the offset before dereferencing.  The
		 * bound also requires room for the full cxl_free_block
		 * (next_offset + size + cfb_guard).
		 */
		if (off < sizeof(struct cxl_alloc_header) ||
		    off + sizeof(struct cxl_free_block) > pool_size) {
			atomic64_inc(&cxl_freelist_bad_head);
			pr_warn_ratelimited(
				"[CXL_FID]: freelist[%d] corrupt head offset %llu — resetting\n",
				class_idx, (unsigned long long)off);
			/*
			 * Best-effort reset of a corrupt head.  If we lose
			 * the CAS, another node beat us to it; just retry.
			 */
			if (__sync_bool_compare_and_swap(head_word, old,
							 cxl_head_make(0, cxl_head_tag(old) + 1))) {
				if (is_cxl)
					flush_region_and_sfence(
						(void *)head_word,
						sizeof(*head_word));
			}
			return NULL;
		}

		block = (struct cxl_free_block *)((char *)pool_base + off);
		/*
		 * FP rule: refresh the *full* block before reading any of
		 * next_offset/size/guard.  Reading next_offset off a stale
		 * cacheline was the dominant source of the "freelist[1]
		 * corrupt head offset" pattern at np=48.
		 */
		if (is_cxl)
			invalidate_region(block, sizeof(*block));
		next_off = (u64)block->next_offset;

		/*
		 * Patch 7B guard validation.  The expected guard pins the
		 * block to BOTH its class size and its on-pool offset, so
		 * neither a stale block from another class nor a torn write
		 * from a concurrent push can be installed as the new head.
		 *
		 * On mismatch we drop the entire chain for this class: a
		 * subsequent free() of any block in that class will rebuild
		 * the head from scratch via push.  This is safer than
		 * blindly splicing in next_off, which is itself sourced from
		 * the same untrusted bytes.
		 */
		expected_guard = cxl_fb_guard_calc(class_bytes, off);
		if (block->size != class_bytes ||
		    block->cfb_guard != expected_guard) {
			atomic64_inc(&cxl_freelist_bad_guard);
			pr_warn_ratelimited(
				"[CXL_FID]: freelist[%d] bad guard at off=%llu (size=%zu/%zu guard=%llx/%llx) — resetting\n",
				class_idx, (unsigned long long)off,
				(size_t)block->size, class_bytes,
				(unsigned long long)block->cfb_guard,
				(unsigned long long)expected_guard);
			if (__sync_bool_compare_and_swap(
				    head_word, old,
				    cxl_head_make(0, cxl_head_tag(old) + 1))) {
				if (is_cxl)
					flush_region_and_sfence(
						(void *)head_word,
						sizeof(*head_word));
			}
			return NULL;
		}

		/*
		 * Coherence double-check.  We have just read next_off from
		 * a (refreshed) block.  Before we CAS the head, refresh the
		 * head word again and confirm it is still @old.  If another
		 * node already popped this block, the head will have moved
		 * and next_off may now refer to bytes that are owned by a
		 * concurrent allocator; installing it would be unsafe.
		 *
		 * NOTE: this is a transitional safety net; it does NOT make
		 * the underlying LOCK CMPXCHG cross-host TraCT-correct (see
		 * design note above).  It does eliminate the dominant
		 * stale-cacheline window observed at np=48.
		 */
		if (is_cxl)
			invalidate_region((void *)head_word,
					  sizeof(*head_word));
		recheck = READ_ONCE(*head_word);
		if (recheck != old) {
			atomic64_inc(&cxl_freelist_head_changed_retry);
			cpu_relax();
			continue;
		}

		new_head = cxl_head_make(next_off, cxl_head_tag(old) + 1);
		if (__sync_bool_compare_and_swap(head_word, old, new_head)) {
			if (is_cxl)
				flush_region_and_sfence((void *)head_word,
							sizeof(*head_word));
			return block;
		}
		cpu_relax();
	}
}

static void cxl_freelist_push(struct cxl_alloc_header *hdr, int class_idx,
			      void *pool_base, void *ptr, size_t size,
			      bool is_cxl)
{
	u64 *heads = cxl_free_heads(hdr, pool_base, is_cxl);
	u64 *head_word;
	struct cxl_free_block *block = (struct cxl_free_block *)ptr;
	size_t off = (char *)ptr - (char *)pool_base;
	u64 old, new_head;

	if (!heads)
		return;		/* no usable free list: leak the block */
	head_word = &heads[class_idx];

	for (;;) {
		if (is_cxl)
			invalidate_region((void *)head_word,
					  sizeof(*head_word));
		old = READ_ONCE(*head_word);
		/*
		 * Patch 7B: initialise next_offset, size AND the guard
		 * before publishing the block as the new head.  The flush
		 * below makes the full {next_offset, size, cfb_guard}
		 * cacheline visible to remote pop()s before the head word
		 * is updated — the XW rule (one synchronized writer at
		 * update time) requires the block to be fully readable to
		 * any post-CAS popper.
		 */
		block->next_offset = (size_t)cxl_head_offset(old);
		block->size = size;
		block->cfb_guard = cxl_fb_guard_calc(size, (u64)off);
		if (is_cxl)
			flush_region_and_sfence(block, sizeof(*block));
		else
			smp_wmb();

		new_head = cxl_head_make((u64)off, cxl_head_tag(old) + 1);
		if (__sync_bool_compare_and_swap(head_word, old, new_head)) {
			if (is_cxl)
				flush_region_and_sfence((void *)head_word,
							sizeof(*head_word));
			return;
		}
		cpu_relax();
	}
}

/*
 * Drain the legacy v1 single-chain free list into the per-class LIFOs.
 *
 * Currently unused: v1 pools are rejected in fid_cxl_init() and trigger
 * a fresh init rather than an in-place upgrade, because the v2 header
 * overlaps byte ranges that were already handed out as bump allocations
 * in v1 pools.  The helper is kept for reference in case a future
 * layout change supports compatible migration.
 */
static void __maybe_unused cxl_drain_legacy_freelist(
	struct cxl_alloc_header *hdr, void *pool_base, bool is_cxl)
{
	size_t off = hdr->free_list_head;
	int redistributed = 0;
	int dropped = 0;

	hdr->free_list_head = 0;

	while (off != 0) {
		struct cxl_free_block *block;
		size_t next;
		int cls;

		if (off < sizeof(struct cxl_alloc_header) ||
		    off + sizeof(struct cxl_free_block) > hdr->pool_size) {
			pr_warn("[CXL_FID]: v1->v2 drain: invalid offset %zu, stopping\n",
				off);
			break;
		}

		block = (struct cxl_free_block *)((char *)pool_base + off);
		if (is_cxl)
			invalidate_region(block, sizeof(*block));
		next = block->next_offset;

		cls = size_class_idx(block->size);
		if (cls < 0) {
			/*
			 * Oversized legacy block — cannot fit any class.
			 * Leak it; the space is tiny and this is a one-shot
			 * upgrade path.  Log for visibility.
			 */
			dropped++;
		} else {
			cxl_freelist_push(hdr, cls, pool_base, block,
					  block->size, is_cxl);
			redistributed++;
		}
		off = next;
	}

	pr_info("[CXL_FID]: v1->v2 free-list drain: %d blocks redistributed, %d dropped (oversized)\n",
		redistributed, dropped);
}

static inline bool cxl_auto_dram_fallback_allowed(void)
{
	return cxl_fallback_dram && cxl_init_failed && !cxl_device_present;
}

/* 
 * Spinlock for local concurrency control.
 * For cross-node, we rely on the 'lock' field in cxl_alloc_header and atomic ops/fencing.
 */
// static DEFINE_SPINLOCK(local_lock);

/* 
 * Initialize CXL allocator.
 * Opens the DAX device and maps it.
 */
int fid_cxl_init(void)
{
    struct cxl_alloc_header *header;
    void *mapped_addr = NULL;
    struct file *dax_file = NULL;
    static bool params_logged = false;

    /* If init already succeeded, return success */
    if (cxl_inited)
        return 0;

    /* If init already failed, don't try again - return cached failure */
    if (cxl_init_failed) {
        pr_debug("[CXL_FID]: CXL init already failed, returning cached -ENODEV\n");
        return -ENODEV;
    }

    /* Log module parameters once at first init attempt */
    if (!params_logged) {
        pr_info("[CXL_FID]: Module parameters: cxl_test_dram=%d, cxl_fallback_dram=%d, cxl_test_dram_size_mb=%d, force_cxl_alloc=%d\n",
                cxl_test_dram, cxl_fallback_dram, cxl_test_dram_size_mb,
                force_cxl_alloc);
        params_logged = true;
    }

    pr_info("[CXL_FID]: Initializing CXL allocator\n");
    if (cxl_addr) {
        pr_info("[CXL_FID]: CXL allocator already initialized\n");
        return 0; /* Already initialized */
    }

    /*
     * FIRST: Check if the DAX device actually exists.
     * We must do this BEFORE calling memremap(), because memremap() will
     * succeed even if the physical address has no actual memory behind it,
     * and we'll crash when we try to access it.
     */
    dax_file = filp_open(CXL_DEV_PATH, O_RDWR, 0);
    if (!IS_ERR(dax_file)) {
        pr_info("[CXL_FID]: DAX device %s exists\n", CXL_DEV_PATH);
        filp_close(dax_file, NULL);
        cxl_device_present = true;
    } else {
        /*
         * CRITICAL FIX: Do NOT use vzalloc fallback for CXL allocator.
         *
         * In a multi-MDT/OST Lustre setup (e.g., MDSCOUNT=2), all servers
         * run in the same kernel. If we use vzalloc as a "shared" pool:
         * - All MDTs/OSTs allocate from the same vzalloc pool
         * - When one MDT shuts down and frees its allocations, it corrupts
         *   the pool that other MDTs are still using
         * - This causes kernel panics during shutdown or operation
         *
         * For true CXL hardware, sharing is correct because:
         * - CXL memory is physically shared across nodes
         * - The allocator is designed for cross-node coordination
         *
         * Without real CXL, we must return failure and let callers use
         * standard kernel allocators (OBD_ALLOC) instead.
         */
        pr_info("[CXL_FID]: DAX device %s not found (err=%ld)\n",
                CXL_DEV_PATH, PTR_ERR(dax_file));
        cxl_device_present = false;
        cxl_init_failed = true;  /* Mark as failed so we don't retry */
        if (cxl_auto_dram_fallback_allowed()) {
            pr_info("[CXL_FID]: CXL unavailable, DRAM auto-fallback enabled (cxl_fallback_dram=1)\n");
            pr_info("[CXL_FID]: DRAM test pool will be initialized on first allocation\n");
        } else if (cxl_test_dram) {
            pr_info("[CXL_FID]: CXL unavailable, DRAM explicit test mode enabled (cxl_test_dram=1)\n");
        } else {
            pr_info("[CXL_FID]: CXL unavailable and fallback disabled "
                    "(cxl_fallback_dram=0, cxl_test_dram=0) — "
                    "all allocations will use OBD_ALLOC; "
                    "this is correct for OST/client nodes\n");
        }
        return -ENODEV;
    }

    /* Map physical CXL memory. */
    mapped_addr = memremap(cxl_phys_addr, cxl_pool_size_bytes(),
                           MEMREMAP_WB);

    if (!mapped_addr) {
        pr_err("[CXL_FID]: memremap failed for CXL device\n");
        cxl_init_failed = true;  /* Mark as failed so we don't retry */
        return -EIO;
    }

    pr_info("[CXL_FID]: Successfully mapped CXL device at %p (phys: 0x%llx)\n",
            mapped_addr, (unsigned long long)cxl_phys_addr);
    cxl_addr = mapped_addr;

    /* Check if header is already initialized using magic number */
    header = (struct cxl_alloc_header *)cxl_addr;

    /*
     * Invalidate the header region before probing magic/version.
     *
     * The CXL device is mapped with MEMREMAP_WB, so the CPU is free to
     * hold cached lines covering this physical range.  When a secondary
     * node mounts after the primary has already published a fresh header
     * (e.g. S7 mounting MDT1 after S6 has mounted MGS/MDT0 on the same
     * shared CXL region), its CPU cache may still contain stale zeros
     * for these cache lines from before any CXL stores were visible.
     * Without an explicit invalidate, the secondary reads magic == 0,
     * concludes the header is uninitialised, and re-runs the fresh-init
     * path — which zeros header->seq_ctrl_root and header->fld_cache_root.
     * That wipes the shared super-sequence cursor the primary just
     * published, breaking every subsequent super-seq RPC with
     * "super-sequence space is corrupt: start=0 end=0" and rc=-EIO / -5
     * on all secondary MDTs, OSTs, and clients.
     *
     * Invalidate the full header range so the magic/version/fields read
     * below reflect what the primary actually wrote to CXL.
     */
    invalidate_region(header, sizeof(*header));

    /*
     * Validate header using magic number and version.
     *
     * v2 is the only valid on-disk format.  The header grew between v1
     * and v2 (new free_list_heads[] and v2_reserved[] fields), which
     * means byte range [sizeof(v1-header), sizeof(v2-header)) in a v1
     * pool was already handed out to bump allocations.  Migrating that
     * in place is unsafe, so any non-v2 header triggers a fresh init.
     * This matches the existing fresh-init semantics used on a corrupt
     * or uninitialised region and is consistent with the stale-state
     * detection already performed by fid_cxl_reset_semantic_roots().
     */
    if (header->magic != CXL_ALLOC_MAGIC ||
        header->version != CXL_ALLOC_VERSION_V2) {
        pr_info("[CXL_FID]: Initializing new CXL header (magic: 0x%llx, version: %u)\n",
                CXL_ALLOC_MAGIC, (unsigned)CXL_ALLOC_VERSION_V2);
        memset(header, 0, sizeof(*header));
        header->magic = CXL_ALLOC_MAGIC;
        header->version = CXL_ALLOC_VERSION_V2;
        header->pool_size = cxl_pool_size_bytes();
        header->next_free_offset = sizeof(struct cxl_alloc_header);
        header->free_list_head = 0;
        header->lock = 0;
        header->seq_lock = 0;
        header->fld_cache_root = 0;
        header->seq_ctrl_root = 0;
        /* v2 per-class free lists are already zero from memset above. */
        flush_region_and_sfence(header, sizeof(*header));
    } else {
        size_t want = cxl_pool_size_bytes();

        pr_info("[CXL_FID]: Found existing valid CXL header (v%u). Next free: %zu\n",
                header->version, header->next_free_offset);
        /*
         * Grow the managed region if the operator has increased
         * cxl_pool_size_mb between mounts.  We only ever ENLARGE the
         * stored pool_size — shrinking could leave allocations hanging
         * past the new end-of-pool.  If the user really wants to shrink,
         * they must zero the header (wipe + reformat).
         */
        if (header->pool_size < want) {
            pr_info("[CXL_FID]: growing managed region %zu -> %zu bytes\n",
                    header->pool_size, want);
            header->pool_size = want;
            flush_region_and_sfence(header, sizeof(*header));
        } else if (header->pool_size > want) {
            size_t stored_mb = header->pool_size / (1024 * 1024);

            pr_warn("[CXL_FID]: stored pool_size=%zu > mapped=%zu; "
                    "existing allocations past the new window would be "
                    "inaccessible. Keeping stored value. Set "
                    "cxl_pool_size_mb=%zu or wipe the region to shrink.\n",
                    header->pool_size, want, stored_mb);
            /*
             * Re-map the device at the larger stored size so every
             * previously allocated offset remains reachable.
             */
            memunmap(cxl_addr);
            cxl_addr = memremap(cxl_phys_addr, header->pool_size,
                                MEMREMAP_WB);
            if (!cxl_addr) {
                pr_err("[CXL_FID]: re-memremap to %zu bytes failed\n",
                       header->pool_size);
                cxl_init_failed = true;
                return -EIO;
            }
            header = (struct cxl_alloc_header *)cxl_addr;
        }
        /*
         * Reset stale locks to prevent deadlock on next mount.
         *
         * In v2 the allocator fast path no longer takes header->lock or
         * header->seq_lock, but cold paths (fresh-header init, pool
         * grow, root publication, xattr recovery scan) still do.  If
         * the previous kernel crashed inside a cold section the lock
         * word would remain set; reset it here before any subsequent
         * cold-path acquire can observe it.
         */
        if (header->lock != 0 || header->seq_lock != 0) {
            if (header->lock != 0)
                pr_warn("[CXL_FID]: Clearing stale CXL alloc lock (was %d)\n",
                        header->lock);
            if (header->seq_lock != 0)
                pr_warn("[CXL_FID]: Clearing stale CXL seq lock (was %d)\n",
                        header->seq_lock);
            header->lock = 0;
            header->seq_lock = 0;
            flush_region_and_sfence(header, sizeof(*header));
        }
    }

    cxl_inited = true;
    cxl_hw_present = true;	/* real CXL/DAX hardware confirmed */
    return 0;
}
/*
 * This function is called when the module is unloaded.
 * It releases the CXL allocator resources.
 *
 * Note: With vzalloc fallback removed, cxl_addr is always from memremap
 * (true CXL), so we always use memunmap.
 */
void fid_cxl_fini(void)
{
    pr_info("[CXL_FID]: Finalizing CXL allocator\n");
    if (cxl_addr) {
        /*
         * Only call memunmap() for real CXL DAX mappings.
         * When fid_cxl_ensure_pool() aliased the DRAM test pool as
         * cxl_addr (no /dev/dax0.0 present), the memory was allocated
         * with vzalloc() and must be freed by dram_test_fini() instead.
         */
        if (cxl_device_present)
            memunmap(cxl_addr);
        cxl_addr = NULL;
        cxl_inited = false;
        cxl_hw_present = false;
    }
}

/*
 * ============================================================================
 * DRAM Test Pool Implementation
 * ============================================================================
 */

/**
 * dram_test_init - Initialize the DRAM test pool
 *
 * Allocates a vzalloc-backed memory pool that mimics CXL allocation behavior.
 * This is only used when cxl_test_dram=1 and CXL hardware is unavailable.
 *
 * Returns: 0 on success, negative error code on failure
 */
static int dram_test_init(void)
{
    struct cxl_alloc_header *header;

    if (dram_test_inited) {
        pr_debug("[CXL_FID]: DRAM test pool already initialized\n");
        return 0;
    }

    /* Check if DRAM test mode should be enabled:
     * 1. Explicit enable via cxl_test_dram=1, OR
     * 2. Auto-fallback via cxl_fallback_dram=1 when CXL failed
     */
    if (!cxl_test_dram && !cxl_auto_dram_fallback_allowed()) {
        pr_debug("[CXL_FID]: DRAM test mode not enabled "
                 "(cxl_test_dram=%d, cxl_fallback_dram=%d, cxl_init_failed=%d)\n",
                 cxl_test_dram, cxl_fallback_dram, cxl_init_failed);
        return -ENODEV;
    }

    /* Calculate pool size from module parameter */
    dram_test_pool_size = (size_t)cxl_test_dram_size_mb * 1024 * 1024;
    if (dram_test_pool_size < sizeof(struct cxl_alloc_header) + 4096) {
        pr_err("[CXL_FID]: DRAM test pool size too small (%zu bytes)\n",
               dram_test_pool_size);
        return -EINVAL;
    }

    pr_info("[CXL_FID]: Initializing DRAM test pool (%d MB)\n",
            cxl_test_dram_size_mb);

    /* Allocate DRAM pool using vzalloc (zeroed virtual memory) */
    dram_test_addr = vzalloc(dram_test_pool_size);
    if (!dram_test_addr) {
        pr_err("[CXL_FID]: Failed to allocate DRAM test pool (%zu bytes)\n",
               dram_test_pool_size);
        return -ENOMEM;
    }

    pr_info("[CXL_FID]: DRAM test pool allocated at %p (size: %zu bytes)\n",
            dram_test_addr, dram_test_pool_size);

    /* Initialize header - same structure as CXL for testing compatibility */
    header = (struct cxl_alloc_header *)dram_test_addr;
    memset(header, 0, sizeof(*header));
    header->magic = CXL_ALLOC_MAGIC;
    header->version = CXL_ALLOC_VERSION;
    header->pool_size = dram_test_pool_size;
    header->next_free_offset =
        ALIGN(sizeof(struct cxl_alloc_header), sizeof(void *));
    header->free_list_head = 0;
    header->lock = 0;
    /*
     * IMPORTANT: Do NOT set fld_cache_root or seq_ctrl_root for DRAM test mode.
     * Unlike real CXL, DRAM is not shared across MDTs/OSTs, so setting these
     * global roots would cause corruption in multi-MDT configurations.
     */
    header->fld_cache_root = 0;
    header->seq_ctrl_root = 0;

    dram_test_inited = true;
    pr_info("[CXL_FID]: DRAM test pool initialized successfully\n");
    if (cxl_test_dram) {
        pr_info("[CXL_FID]: *** EXPLICIT TEST MODE (cxl_test_dram=1) - NOT FOR PRODUCTION USE ***\n");
    } else {
        pr_info("[CXL_FID]: *** AUTO-FALLBACK MODE (cxl_fallback_dram=1, CXL unavailable) - NOT FOR PRODUCTION USE ***\n");
    }

    return 0;
}

/**
 * dram_test_fini - Finalize the DRAM test pool
 *
 * Frees the vzalloc-backed memory pool.
 */
static void dram_test_fini(void)
{
    pr_info("[CXL_FID]: Finalizing DRAM test pool\n");
    if (dram_test_addr) {
        /*
         * If fid_cxl_ensure_pool() aliased the DRAM pool as the CXL
         * pool (cxl_addr == dram_test_addr), clear cxl_addr first so
         * nothing dereferences freed memory after we vfree() below.
         */
        if (cxl_addr == dram_test_addr) {
            cxl_addr = NULL;
            cxl_inited = false;
        }
        vfree(dram_test_addr);
        dram_test_addr = NULL;
        dram_test_inited = false;
        dram_test_pool_size = 0;
    }
}

/**
 * dram_test_alloc - Allocate memory from DRAM test pool (lock-free).
 * @size: Size in bytes to allocate
 *
 * Mirrors the CXL fast path: per-size-class free-list pop (versioned
 * CAS) then bump allocation (CAS on next_free_offset).  No header lock
 * held at any point.
 *
 * Returns: Pointer to allocated memory, or NULL on failure
 */
static void *dram_test_alloc(size_t size)
{
    void *ptr = NULL;
    struct cxl_alloc_header *header;
    int cls;
    size_t rounded;

    if (!dram_test_inited || !dram_test_addr) {
        if (dram_test_init() != 0)
            return NULL;
    }

    header = (struct cxl_alloc_header *)dram_test_addr;

    rounded = ALIGN(size, sizeof(void *));
    if (rounded < sizeof(struct cxl_free_block))
        rounded = sizeof(struct cxl_free_block);

    /* 1. Free-list pop (lock-free). */
    cls = size_class_idx(rounded);
    if (cls >= 0) {
        ptr = cxl_freelist_pop(header, cls, dram_test_addr,
                               header->pool_size, false);
        if (ptr) {
            rounded = cxl_size_class_bytes[cls];
            goto done;
        }
    }

    /* 2. Bump allocate (lock-free CAS). */
    {
        size_t bump_size = (cls >= 0) ? cxl_size_class_bytes[cls] : rounded;
        size_t bump_align = (cls >= 0) ? size_class_align_bytes(cls)
                                       : sizeof(void *);
        size_t off = cxl_bump_cas(header, bump_size, bump_align, false);

        if (off == 0) {
            atomic64_inc(&cxl_pool_exhausted_count);
            pr_warn_ratelimited(
                "[CXL_FID]: DRAM test pool exhausted (size=%zu exhaustions=%lld) -- increase cxl_test_dram_size_mb\n",
                bump_size,
                (long long)atomic64_read(&cxl_pool_exhausted_count));
            return NULL;
        }
        ptr = (char *)dram_test_addr + off;
        rounded = bump_size;
    }

done:
    if (!IS_ALIGNED((unsigned long)ptr, sizeof(void *))) {
        pr_err("[CXL_FID]: DRAM test alloc returned unaligned pointer %p\n",
               ptr);
        return NULL;
    }

    pr_debug("[CXL_FID]: DRAM test alloc: %zu bytes at %p (rounded=%zu)\n",
             size, ptr, rounded);
    return ptr;
}

/**
 * dram_test_free - Free memory to DRAM test pool (lock-free).
 * @ptr: Pointer to free
 * @size: Size that was allocated
 */
static void dram_test_free(void *ptr, size_t size)
{
    struct cxl_alloc_header *header;
    size_t offset;
    size_t rounded;
    int cls;

    if (!dram_test_addr || !ptr)
        return;

    offset = (char *)ptr - (char *)dram_test_addr;
    header = (struct cxl_alloc_header *)dram_test_addr;

    if (offset >= header->pool_size ||
        offset < sizeof(struct cxl_alloc_header)) {
        pr_err("[CXL_FID]: DRAM test free: pointer %p outside pool\n", ptr);
        return;
    }

    rounded = ALIGN(size, sizeof(void *));
    if (rounded < sizeof(struct cxl_free_block))
        rounded = sizeof(struct cxl_free_block);
    cls = size_class_idx(rounded);

    if (cls >= 0) {
        cxl_freelist_push(header, cls, dram_test_addr, ptr,
                          cxl_size_class_bytes[cls], false);
        pr_debug("[CXL_FID]: DRAM test free: %zu bytes at %p (class %d)\n",
                 size, ptr, cls);
        return;
    }

    pr_debug("[CXL_FID]: DRAM test free: oversized %zu bytes at %p — leaked\n",
             size, ptr);
}

/**
 * dram_test_ptr_is_dram - Check if pointer is in DRAM test pool
 * @ptr: Pointer to check
 *
 * Returns: true if pointer is in DRAM test pool, false otherwise
 */
static bool dram_test_ptr_is_dram(const void *ptr)
{
    const char *p = (const char *)ptr;

    if (!dram_test_addr || !ptr || !dram_test_inited)
        return false;

    return (p >= (const char *)dram_test_addr &&
            p < (const char *)(dram_test_addr + dram_test_pool_size));
}

/**
 * dram_test_selfcheck - Validate DRAM test pool functionality
 *
 * Performs basic allocation/deallocation sanity checks.
 * Called during initialization when test mode is enabled.
 *
 * Returns: 0 on success, negative error code on failure
 */
static int dram_test_selfcheck(void)
{
    void *test_ptrs[4];
    size_t test_sizes[] = {64, 128, 256, 512};
    int i, rc = 0;

    pr_info("[CXL_FID]: Running DRAM test pool self-check...\n");

    /* Test allocations */
    for (i = 0; i < 4; i++) {
        test_ptrs[i] = dram_test_alloc(test_sizes[i]);
        if (!test_ptrs[i]) {
            pr_err("[CXL_FID]: Self-check: allocation %d (%zu bytes) failed\n",
                   i, test_sizes[i]);
            rc = -ENOMEM;
            goto cleanup;
        }

        /* Verify pointer is in DRAM pool */
        if (!dram_test_ptr_is_dram(test_ptrs[i])) {
            pr_err("[CXL_FID]: Self-check: pointer %p not in DRAM pool\n",
                   test_ptrs[i]);
            rc = -EFAULT;
            goto cleanup;
        }

        /* Verify alignment (should be naturally aligned) */
        if ((unsigned long)test_ptrs[i] % sizeof(void *) != 0) {
            pr_warn("[CXL_FID]: Self-check: pointer %p not aligned\n",
                    test_ptrs[i]);
        }

        /* Write test pattern */
        memset(test_ptrs[i], 0xAB + i, test_sizes[i]);
    }

    pr_info("[CXL_FID]: Self-check: 4 allocations succeeded\n");

cleanup:
    /* Free in reverse order to test free list */
    for (i = 3; i >= 0; i--) {
        if (test_ptrs[i]) {
            dram_test_free(test_ptrs[i], test_sizes[i]);
        }
    }

    if (rc == 0) {
        pr_info("[CXL_FID]: DRAM test pool self-check PASSED\n");
    } else {
        pr_err("[CXL_FID]: DRAM test pool self-check FAILED\n");
    }

    return rc;
}

/**
 * fid_cxl_test_mode_enabled - Check if DRAM test mode is active
 *
 * Returns: true if DRAM test mode is enabled and initialized.
 * This includes both explicit enable (cxl_test_dram=1) and
 * auto-fallback mode (cxl_fallback_dram=1 when CXL unavailable).
 */
bool fid_cxl_test_mode_enabled(void)
{
    /* Test mode is active if DRAM pool is initialized AND either:
     * 1. Explicitly enabled via cxl_test_dram=1, OR
     * 2. Auto-enabled via cxl_fallback_dram=1 when CXL failed
     */
    return dram_test_inited && (cxl_test_dram || cxl_auto_dram_fallback_allowed());
}

/**
 * fid_cxl_dram_test_init - Public interface to initialize DRAM test mode
 *
 * Call this explicitly to initialize DRAM test mode and run self-check.
 * Will succeed if either cxl_test_dram=1 or cxl_fallback_dram=1 with CXL failed.
 * Returns: 0 on success, negative error code on failure
 */
int fid_cxl_dram_test_init(void)
{
    int rc;

    /* Check if DRAM test mode should be enabled */
    if (!cxl_test_dram && !cxl_auto_dram_fallback_allowed()) {
        pr_info("[CXL_FID]: DRAM test mode not enabled "
                "(cxl_test_dram=%d, cxl_fallback_dram=%d, cxl_init_failed=%d)\n",
                cxl_test_dram, cxl_fallback_dram, cxl_init_failed);
        return -ENODEV;
    }

    rc = dram_test_init();
    if (rc != 0)
        return rc;

    /* Run self-check to validate the pool */
    rc = dram_test_selfcheck();
    if (rc != 0) {
        dram_test_fini();
        return rc;
    }

    return 0;
}

/**
 * fid_cxl_dram_test_fini - Public interface to finalize DRAM test mode
 */
void fid_cxl_dram_test_fini(void)
{
    dram_test_fini();
}

/*
 * cxl_lock_timed - bounded acquisition of the allocator lock.
 *
 * Returns 0 on success, -EBUSY if cxl_lock_timeout_ms elapses without
 * winning the CAS.  When timeout == 0 the spin is unbounded (legacy
 * behaviour) and the return is always 0.
 *
 * This is the variant that should be used from the allocator fast path
 * (fid_cxl_alloc / fid_cxl_free) so that a stuck remote holder cannot
 * wedge an MDS service thread indefinitely.  Callers that observe
 * -EBUSY should treat the allocation as failed; fid_cxl_alloc_hybrid()
 * already handles NULL by falling back to OBD_ALLOC.
 */
int cxl_lock_timed(struct cxl_alloc_header *header)
{
	int i = 0;
	u64 t_start = ktime_get_ns();
	u64 deadline = 0;
	bool contended = false;
	int timeout_ms = READ_ONCE(cxl_lock_timeout_ms);

	if (timeout_ms > 0)
		deadline = t_start + (u64)timeout_ms * 1000000ULL;

	while (1) {
		if (__sync_bool_compare_and_swap(&header->lock, 0, 1))
			break;
		contended = true;
		cpu_relax();
		if (unlikely((++i & 63) == 0)) {
			cond_resched();
			if (deadline && ktime_get_ns() >= deadline) {
				/*
				 * Snapshot pid and timestamp with READ_ONCE
				 * then re-validate that pid is still non-zero
				 * after reading the timestamp, and that held_ns
				 * does not underflow if cxl_unlock() raced and
				 * zeroed the timestamp between reads.  The
				 * diagnostic need not be perfectly accurate,
				 * but it must not print a garbage u64 from
				 * subtracting a zeroed timestamp.
				 */
				int holder = atomic_read(&cxl_lock_holder_pid);
				u64 acq = READ_ONCE(cxl_lock_holder_acquired_ns);
				u64 now = ktime_get_ns();
				u64 held_ns = (holder && acq && now >= acq)
					? now - acq : 0;

				pr_warn_ratelimited(
				    "[CXL_FID]: cxl_lock_timed: timed out after %d ms "
				    "(local holder pid=%d held=%llu ns) — returning -EBUSY\n",
				    timeout_ms, holder,
				    (unsigned long long)held_ns);
				return -EBUSY;
			}
			if (i > 1024) {
				int holder = atomic_read(&cxl_lock_holder_pid);

				pr_warn_ratelimited(
				    "[CXL_FID]: CXL lock contention "
				    "(local holder pid=%d; if 0, holder is remote node)\n",
				    holder);
				i = 0;
			}
		}
	}

	if (unlikely(cxl_alloc_debug)) {
		u64 wait = ktime_get_ns() - t_start;

		atomic64_add(wait, &cxl_alloc_lock_wait_ns);
		if (contended)
			atomic64_inc(&cxl_alloc_contention_count);
	}

	/* Acquire barrier (see cxl_lock()). */
	if (cxl_device_present)
		memory_lfence();
	else
		smp_rmb();

	WRITE_ONCE(cxl_lock_holder_acquired_ns, ktime_get_ns());
	atomic_set(&cxl_lock_holder_pid, current ? current->pid : 0);
	return 0;
}
EXPORT_SYMBOL(cxl_lock_timed);

/* This function acquires the shared lock 
* Why are locks critical? 
* We have to make sure that different nodes don't access the same memory at the same time
*
* Legacy void-return wrapper: retries forever.  Prefer cxl_lock_timed()
* for new callers — the alloc/free fast paths in this file already use
* the timed variant so that a stuck remote holder cannot wedge MDS
* service threads (the mds_connect -EAGAIN failure mode).
*/
void cxl_lock(struct cxl_alloc_header *header)
{
    while (cxl_lock_timed(header) != 0)
        cond_resched();
}
/* This function releases the shared lock */
void cxl_unlock(struct cxl_alloc_header *header)
{
    /* Clear local holder tracking before releasing the word. */
    atomic_set(&cxl_lock_holder_pid, 0);
    WRITE_ONCE(cxl_lock_holder_acquired_ns, 0);
    /*
     * Release barrier: ensure all preceding writes are visible before
     * the lock word is cleared.
     * On real CXL: sfence ensures stores are ordered for other nodes.
     * On DRAM: smp_wmb() is a compiler barrier on x86 TSO, which is
     * sufficient for cache-coherent DRAM and avoids the sfence cost.
     */
    if (cxl_device_present)
        memory_sfence();
    else
        smp_wmb();
    WRITE_ONCE(header->lock, 0);
}
/*
 * fid_cxl_alloc - Allocate a block from the CXL pool (lock-free fast path).
 *
 * Fast path (no CXL/seq lock acquired):
 *   1. Round @size up to sizeof(void *).
 *   2. If it fits a size class, pop from free_list_heads[cls] via
 *      versioned CAS.  On miss, fall through to bump.
 *   3. Bump-allocate via cmpxchg on next_free_offset.
 *
 * On success the returned buffer is memset to zero (see "CXL allocator
 * zeroing" rationale).  Returns NULL on exhaustion.
 */
void *fid_cxl_alloc(size_t size)
{
    void *ptr = NULL;
    struct cxl_alloc_header *header;
    int cls;
    size_t rounded;

    /* If CXL init already failed, return NULL immediately */
    if (cxl_init_failed) {
        pr_debug("[CXL_FID]: fid_cxl_alloc called but CXL init failed, returning NULL\n");
        return NULL;
    }

    pr_debug("[CXL_FID]: Allocating %zu bytes\n", size);

    if (!cxl_addr) {
        if (fid_cxl_init() != 0)
            return NULL;
    }

    header = (struct cxl_alloc_header *)cxl_addr;

    /* Round up to pointer alignment for free-block header compat. */
    rounded = ALIGN(size, sizeof(void *));
    if (rounded < sizeof(struct cxl_free_block))
        rounded = sizeof(struct cxl_free_block);

    /* 1. Free-list pop (lock-free versioned CAS) */
    cls = size_class_idx(rounded);
    if (cls >= 0) {
        size_t class_bytes = cxl_size_class_bytes[cls];

        ptr = cxl_freelist_pop(header, cls, cxl_addr, header->pool_size,
                               cxl_device_present);
        if (ptr) {
            rounded = class_bytes;	/* real block size */
            goto done;
        }
    }

    /* 2. Bump-allocate (lock-free CAS on next_free_offset) */
    {
        size_t bump_size = (cls >= 0) ? cxl_size_class_bytes[cls] : rounded;
        size_t bump_align = (cls >= 0) ? size_class_align_bytes(cls)
                                       : sizeof(void *);
        size_t off = cxl_node_bump(header, bump_size, bump_align,
                                   cxl_device_present);

        if (off == 0) {
            atomic64_inc(&cxl_pool_exhausted_count);
            pr_warn_ratelimited(
                "[CXL_FID]: pool exhausted (size=%zu exhaustions=%lld) -- increase cxl_pool_size_mb\n",
                bump_size,
                (long long)atomic64_read(&cxl_pool_exhausted_count));
            return NULL;
        }
        ptr = cxl_addr + off;
        rounded = bump_size;
        /*
         * Patch 7B: count CXL bumps that landed on a 64 B boundary
         * because they targeted a shared-metadata size class.  This
         * is the on-CXL side of the CICL rule (no cacheline sharing
         * between independent allocator contexts).
         */
        if (cxl_device_present && bump_align >= size_class_align_bytes(1))
            atomic64_inc(&cxl_alloc_64b_aligned);
    }

done:
    if (ptr && !IS_ALIGNED((unsigned long)ptr, sizeof(void *))) {
        pr_err("[CXL_FID]: fid_cxl_alloc returned unaligned pointer %p\n",
               ptr);
        return NULL;
    }

    /*
     * Zero the returned memory before handing it back.
     *
     * The CXL region is persistent across reboots and across fresh
     * mkfs of the Lustre targets.  When fid_cxl_init() detects a
     * magic/version mismatch it only re-initializes the cxl_alloc_header
     * (now the v2 layout — see struct definition); the remainder of the
     * managed pool still contains byte-for-byte whatever the previous
     * filesystem wrote
     * there.  A bump-allocated slot can therefore return bytes that
     * happen to decode as a "valid looking" struct (see the
     * "CXL allocator zeroing" note in fid_store.c).
     *
     * Free-list blocks are also contaminated — they carry the
     * cxl_free_block header (next_offset / size) from their time on
     * the free list.  Every caller today memsets defensively, but
     * doing it here once makes the semantics match kzalloc() and
     * removes the possibility of a caller forgetting.
     *
     * Flush on real CXL so that another node reading the same slot
     * observes zeros before the allocator owner publishes any data.
     */
    memset(ptr, 0, rounded);
    if (cxl_device_present)
        flush_region_and_sfence(ptr, rounded);

    return ptr;
}

/*
 * fid_cxl_alloc_uninit - raw CXL bump allocation without zero/flush.
 *
 * Reserved for callers that allocate very large persistent structures and
 * initialize/flush only their metadata before publishing a root pointer.  This
 * intentionally skips free-list reuse so stale free-list contents are never
 * exposed as a multi-GB table and avoids fid_cxl_alloc()'s full-region
 * memset+flush semantics.
 */
void *fid_cxl_alloc_uninit(size_t size, size_t align)
{
    struct cxl_alloc_header *header;
    size_t rounded;
    size_t off;

    if (cxl_init_failed)
        return NULL;

    if (!cxl_addr) {
        if (fid_cxl_init() != 0)
            return NULL;
    }

    header = (struct cxl_alloc_header *)cxl_addr;

    if (size == 0) {
        pr_err("[CXL_FID]: raw uninit alloc rejected zero size\n");
        return NULL;
    }

    if (size > SIZE_MAX - (sizeof(void *) - 1)) {
        pr_err("[CXL_FID]: raw uninit alloc size overflow on align: size=%zu\n",
               size);
        return NULL;
    }

    rounded = ALIGN(size, sizeof(void *));
    if (rounded == 0 || rounded < size) {
        /* ALIGN() wraps to a small value on size_t overflow, so a
         * wrapped result is strictly less than the requested size.
         * Without this guard cxl_bump_cas() could fail to advance
         * next_free_offset and hand back overlapping regions. */
        pr_err("[CXL_FID]: raw uninit alloc rounded size overflow: size=%zu rounded=%zu\n",
               size, rounded);
        return NULL;
    }
    if (align < sizeof(void *))
        align = sizeof(void *);
    if (align & (align - 1)) {
        pr_err("[CXL_FID]: raw uninit alloc invalid alignment: size=%zu align=%zu\n",
               size, align);
        return NULL;
    }

    // pr_info("[CXL_FID]: raw uninit alloc begin: size=%zu rounded=%zu align=%zu\n",
    //         size, rounded, align);
    pr_debug("[CXL_FID]: raw uninit alloc begin: size=%zu rounded=%zu align=%zu\n",
             size, rounded, align);
    off = cxl_node_bump(header, rounded, align, cxl_device_present);
    if (off == 0) {
        atomic64_inc(&cxl_pool_exhausted_count);
        pr_warn_ratelimited("[CXL_FID]: raw uninit pool exhausted (size=%zu align=%zu exhaustions=%lld) -- increase cxl_pool_size_mb\n",
                            rounded, align,
                            (long long)atomic64_read(&cxl_pool_exhausted_count));
        return NULL;
    }

    if (!IS_ALIGNED((unsigned long)(cxl_addr + off), align)) {
        pr_err("[CXL_FID]: raw uninit alloc returned unaligned pointer %p align=%zu\n",
               cxl_addr + off, align);
        return NULL;
    }

    // pr_info("[CXL_FID]: raw uninit alloc done: size=%zu rounded=%zu align=%zu off=%zu ptr=%p next_free=%llu (no memset/flush)\n",
    //         size, rounded, align, off, cxl_addr + off,
    //         (unsigned long long)READ_ONCE(header->next_free_offset));
    pr_debug("[CXL_FID]: raw uninit alloc done: size=%zu rounded=%zu align=%zu off=%zu ptr=%p next_free=%zu (no memset/flush)\n",
             size, rounded, align, off, cxl_addr + off,
             (size_t)READ_ONCE(header->next_free_offset));
    return cxl_addr + off;
}

/*
 * fid_cxl_free - Return a block to the pool (lock-free fast path).
 *
 * Falls into two cases:
 *   - request was served from a free-list class (size matches a class):
 *     push back onto that class's LIFO via versioned CAS.
 *   - request was bump-allocated larger-than-max-class: it is leaked
 *     until the next pool reformat.  These are rare one-shot table
 *     allocations and not worth a parallel data structure to track.
 */
void fid_cxl_free(void *ptr, size_t size)
{
    struct cxl_alloc_header *header;
    size_t offset;
    size_t rounded;
    int cls;

    pr_debug("[CXL_FID]: Freeing %zu bytes at %p\n", size, ptr);
    if (!cxl_addr || !ptr) {
        pr_err("[CXL_FID]: Attempt to free pointer outside CXL pool\n");
        return;
    }

    header = (struct cxl_alloc_header *)cxl_addr;
    offset = (void *)ptr - cxl_addr;
    if (offset >= header->pool_size ||
        offset < sizeof(struct cxl_alloc_header)) {
        pr_err("[CXL_FID]: Attempt to free pointer outside CXL pool\n");
        return;
    }

    rounded = ALIGN(size, sizeof(void *));
    if (rounded < sizeof(struct cxl_free_block))
        rounded = sizeof(struct cxl_free_block);
    cls = size_class_idx(rounded);

    if (cls >= 0) {
        /*
         * Lock-free push onto the per-class LIFO (versioned CAS).
         * The block's on-CXL size field is set to the class size (not
         * the caller-requested size) so a subsequent pop treats it as
         * a slot of that class.  For size classes that are power-of-two
         * multiples, a request of @size always fits in cxl_size_class_
         * bytes[cls].
         */
        cxl_freelist_push(header, cls, cxl_addr, ptr,
                          cxl_size_class_bytes[cls],
                          cxl_device_present);
        pr_debug("[CXL_FID]: Freed %zu bytes at %p (class %d)\n",
                 size, ptr, cls);
        return;
    }

    /*
     * Oversized allocation — no class fits it.  We cannot safely push
     * it onto any class LIFO (a subsequent pop would hand out a block
     * of the wrong size).  Leak the slot until the next reformat.
     * Log for visibility so large one-shot allocations don't silently
     * accumulate.
     */
    pr_debug("[CXL_FID]: fid_cxl_free: oversized %zu bytes at %p — leaking (no matching size class)\n",
             size, ptr);
}

/*
 * Get the base address of the CXL mapping. 
 * Handy for offset calculations if needed.
 */
void *fid_cxl_base(void)
{
    return cxl_addr;
}

/*
 * This function is used to atomically update a pointer to a new value in CXL.
 * It is used for updating fld_cache_entry->fce_data.
 * The reason why we need this is because we need to update the pointer to the new data in CXL.
 * We need to do this atomically (with the lock)
 */
int fid_cxl_atomic_update(void * volatile *ptr_addr, void *new_data)
{
    /* 
     * Don't assume new_data is already flushed by the caller.
     * We perform an atomic exchange of the pointer.
     */    
    void *old_val;
    
    /* Ensure previous writes are visible */
    memory_sfence();
    
    /* Atomic exchange */
    // xchg is needed to safely update the fce_data pointer
    old_val = xchg(ptr_addr, new_data);
    
    /* Ensure the pointer update is visible */
    flush_region_and_sfence((void *)ptr_addr, sizeof(void *));
    
    return 0;
}

/*
 * This function is used to get the FLD cache root from the CXL allocator.
 * It is used for updating fld_cache_entry->fce_data.
 * The reason why we need this is because we need to update the pointer to the new data in CXL.
 * We need to do this atomically (with the lock)
 */
void *fid_cxl_get_fld_cache(void)
{
    struct cxl_alloc_header *header; // pointer to the header

    pr_debug("[CXL_FID]: Getting FLD cache root\n");

    if (!cxl_addr) {
        pr_warn("[CXL_FID]: CXL not initialized, fld_cache_root unavailable\n");
        return NULL;
    }
    
    header = (struct cxl_alloc_header *)cxl_addr; // cast the cxl_addr to the header
    if (cxl_device_present)
        invalidate_region(header, sizeof(*header));

    if (header->fld_cache_root == 0)
        return NULL;

    /* Validate offset before conversion */
    if (!fid_cxl_offset_is_valid(header->fld_cache_root)) {
        pr_err("[CXL_FID]: Invalid FLD cache offset %zu\n", header->fld_cache_root);
        return NULL;
    }

    /* Safe pointer arithmetic with validated offset */
    return fid_cxl_offset_to_ptr(header->fld_cache_root); // return the pointer to the FLD cache
}

/*
 * This function is used to set the FLD cache root in the CXL allocator.
 * It is used for updating fld_cache_entry->fce_data.
 * The reason why we need this is because we need to update the pointer to the new data in CXL.
 * We need to do this atomically (with the lock)
 */
void fid_cxl_set_fld_cache(void *cache)
{
    struct cxl_alloc_header *header; // pointer to the header
    size_t offset; // offset of the cache
    size_t zero = 0;

    pr_debug("[CXL_FID]: Setting FLD cache root to %p\n", cache);

    if (!cxl_addr || !cache) return; // if the cxl_addr or cache is null, return

    header = (struct cxl_alloc_header *)cxl_addr; // cast the cxl_addr to the header

    // calculate the offset of the cache
    offset = cache - cxl_addr;

    /*
     * Lock-free publication: CAS 0 -> offset.  If another node has
     * already published a root, the CAS fails and the caller is
     * expected to discover that by re-reading via fid_cxl_get_fld_cache().
     */
    if (cxl_device_present)
        invalidate_region(&header->fld_cache_root,
                          sizeof(header->fld_cache_root));
    if (__sync_bool_compare_and_swap(&header->fld_cache_root, zero, offset)) {
        if (cxl_device_present)
            flush_region_and_sfence(&header->fld_cache_root,
                                    sizeof(header->fld_cache_root));
        else
            smp_wmb();
    }
}

/*
 * Helper to get/set the Sequence Controller root in the CXL header.
 * It is used for updating seq_ctrl_root->fce_data.
 * The reason why we need this is because we need to update the pointer to the new data in CXL.
 * We need to do this atomically (with the lock)
 */
void *fid_cxl_get_seq_ctrl(void)
{
    struct cxl_alloc_header *header;

    pr_debug("[CXL_FID]: Getting Sequence Controller root\n");

    if (!cxl_addr) {
        pr_warn("[CXL_FID]: CXL not initialized, seq_ctrl_root unavailable\n");
        return NULL;
    }
    
    header = (struct cxl_alloc_header *)cxl_addr;
    if (cxl_device_present)
        invalidate_region(header, sizeof(*header));

    if (header->seq_ctrl_root == 0) {
        pr_debug("[CXL_FID]: Sequence Controller root not yet set\n");
        return NULL;
    }

    /* Validate offset before conversion */
    if (!fid_cxl_offset_is_valid(header->seq_ctrl_root)) {
        pr_err("[CXL_FID]: Invalid Sequence Controller offset %zu\n", header->seq_ctrl_root);
        return NULL;
    }

    /* Safe pointer arithmetic with validated offset */
    return fid_cxl_offset_to_ptr(header->seq_ctrl_root); // return the pointer to the Sequence Controller
}

/*
 * This function sets the Sequence Controller root in the CXL header.
 * It is used for updating seq_ctrl_root->fce_data.
 * The reason why we need this is because we need to update the pointer to the new data in CXL.
 * We need to do this atomically (with the lock)
 */
void fid_cxl_set_seq_ctrl(void *ctrl)
{
    struct cxl_alloc_header *header;
    size_t offset;
    size_t zero = 0;

    pr_debug("[CXL_FID]: Setting Sequence Controller root to %p\n", ctrl);

    if (!cxl_addr || !ctrl) {
        pr_err("[CXL_FID]: Attempt to set Sequence Controller root from null CXL address\n");
        return;
    }

    header = (struct cxl_alloc_header *)cxl_addr;
    offset = ctrl - cxl_addr; // calculate the offset of the Sequence Controller

    /*
     * Lock-free publication: CAS 0 -> offset.  Losing the race means
     * another node has already published a controller root; the
     * caller must recover via fid_cxl_get_seq_ctrl().
     */
    if (cxl_device_present)
        invalidate_region(&header->seq_ctrl_root,
                          sizeof(header->seq_ctrl_root));
    if (__sync_bool_compare_and_swap(&header->seq_ctrl_root, zero, offset)) {
        if (cxl_device_present)
            flush_region_and_sfence(&header->seq_ctrl_root,
                                    sizeof(header->seq_ctrl_root));
        else
            smp_wmb();
    }
}

/*
 * Offset validation and conversion helpers
 *
 * These functions provide safe conversion between CXL offsets and kernel pointers
 */

/**
 * fid_cxl_offset_is_valid - Check if a CXL offset is valid
 * @offset: The offset to validate
 *
 * Returns true if the offset points to valid CXL memory (within pool bounds
 * and past the header), false otherwise.
 */
bool fid_cxl_offset_is_valid(size_t offset)
{
    struct cxl_alloc_header *header;

    if (!cxl_addr || !cxl_inited)
        return false;

    if (offset == 0)
        return false;

    header = (struct cxl_alloc_header *)cxl_addr;

    /* Offset must be within pool and past header */
    return (offset >= sizeof(struct cxl_alloc_header) &&
            offset < header->pool_size);
}

/**
 * fid_cxl_offset_to_ptr - Convert CXL offset to kernel pointer with validation
 * @offset: The offset to convert
 *
 * Returns a valid kernel pointer if the offset is within bounds, NULL otherwise.
 */
void *fid_cxl_offset_to_ptr(size_t offset)
{
    if (!fid_cxl_offset_is_valid(offset)) {
        pr_err("[CXL_FID]: Invalid offset %zu\n", offset);
        return NULL;
    }

    return cxl_addr + offset;
}

/**
 * fid_cxl_ptr_to_offset - Convert kernel pointer to CXL offset
 * @ptr: The pointer to convert
 *
 * Returns the offset if the pointer is in the CXL range, 0 otherwise.
 */
size_t fid_cxl_ptr_to_offset(void *ptr)
{
    struct cxl_alloc_header *header;
    size_t offset;

    if (!cxl_addr || !ptr)
        return 0;

    /* Check if ptr is in CXL range */
    header = (struct cxl_alloc_header *)cxl_addr;
    offset = ptr - cxl_addr;

    if (offset >= header->pool_size) {
        pr_err("[CXL_FID]: Pointer %p outside CXL range\n", ptr);
        return 0;
    }

    return offset;
}

/**
 * fid_cxl_ptr_is_cxl - Check if pointer is in CXL memory range
 * @ptr: The pointer to check
 *
 * Returns true if the pointer points to CXL memory, false otherwise.
 */
bool fid_cxl_ptr_is_cxl(const void *ptr)
{
    struct cxl_alloc_header *header;
    const char *p = (const char *)ptr;

    if (!cxl_addr || !ptr)
        return false;

    header = (struct cxl_alloc_header *)cxl_addr;

    return (p >= (const char *)cxl_addr &&
            p < (const char *)(cxl_addr + header->pool_size));
}

bool fid_cxl_device_present(void)
{
	return cxl_device_present;
}

bool fid_cxl_ready(void)
{
	return cxl_inited && cxl_addr;
}

bool fid_cxl_force_alloc_enabled(void)
{
	return force_cxl_alloc != 0;
}

/**
 * fid_cxl_is_shared_memory - Check if CXL pool is true shared persistent memory.
 *
 * Returns true ONLY when a real CXL/DAX device was detected and mapped.
 * Returns false in DRAM test/fallback mode (cxl_device_present is never set
 * for vzalloc-backed pools), so callers that gate flush/fence operations on
 * this function correctly skip them for DRAM.
 *
 * Note: fid_cxl_ensure_pool() may alias the DRAM pool as cxl_addr (setting
 * cxl_inited=true) without setting cxl_device_present.  Checking all three
 * fields ensures we only return true for genuine CXL hardware.
 */
bool fid_cxl_is_shared_memory(void)
{
    return cxl_device_present && cxl_addr && cxl_inited;
}

/*
 * fid_cxl_alloc_targeted - Allocate a per-target metadata struct in kernel DRAM.
 *
 * This wrapper is used ONLY for objects that are logically private to a single
 * MDT/OST target and are never read by another node:
 *
 *   - ss_server_seq   (struct lu_server_seq,   ~368 B)
 *   - ss_control_seq  (struct lu_server_seq,   ~368 B)
 *   - ss_client_seq   (struct lu_client_seq,   ~192 B)
 *   - cl_seq          (struct lu_client_seq,   ~192 B)
 *   - lss_obj         (non-controller server seq range, ~24 B)
 *
 * Architectural rule (see fid_cxl_alloc.h header comment for details):
 * only the three shared roots (seq_ctrl_root, fld_cache_root,
 * xattr_table_root) and the xattr/FLD payloads hanging off them belong
 * in the CXL region.  Per-target structs placed in CXL contribute
 * nothing to cross-node sharing but every access serialises on the
 * single header allocator lock, which in turn produces the
 * "[CXL_FID]: CXL lock contention" storm and the MDT1 mds_connect
 * -EAGAIN failures observed on the test cluster.
 *
 * We therefore unconditionally route these allocations through
 * OBD_ALLOC (kernel DRAM) regardless of force_cxl_alloc or whether a
 * CXL device is present.  fid_cxl_free_hybrid() already detects a
 * non-CXL pointer and frees it via OBD_FREE, so the symmetric free
 * path continues to work without changes at call sites.
 */
void *fid_cxl_alloc_targeted(size_t size, const char *tag)
{
	void *ptr;

	if (!tag)
		tag = "unknown";

	OBD_ALLOC(ptr, size);
	if (!ptr) {
		pr_err("[CXL_FID]: alloc_source=NONE targeted=1 tag=%s size=%zu rc=-ENOMEM (per-target DRAM alloc failed)\n",
		       tag, size);
		return NULL;
	}

	pr_info_ratelimited("[CXL_FID]: alloc_source=OBD targeted=1 tag=%s size=%zu ptr=%p (per-target: CXL bypass)\n",
			    tag, size, ptr);
	return ptr;
}

/**
 * fid_cxl_alloc_hybrid - Allocate memory, trying CXL first, then DRAM test, then OBD
 * @size: Size in bytes to allocate
 *
 * Allocation priority:
 * 1. CXL (if available and initialized)
 * 2. DRAM test pool (if cxl_test_dram=1 and CXL unavailable)
 * 3. OBD_ALLOC (kernel memory - final fallback)
 *
 * Returns pointer to allocated memory, or NULL on failure.
 * Caller must use fid_cxl_free_hybrid() to free.
 */
void *fid_cxl_alloc_hybrid(size_t size)
{
    void *ptr = NULL;
    int cxl_rc;

    /*
     * CRITICAL: Attempt CXL initialization first if not yet done.
     * This sets cxl_init_failed=true if CXL hardware is unavailable,
     * which enables the DRAM auto-fallback path below.
     */
    if (!cxl_inited && !cxl_init_failed) {
        cxl_rc = fid_cxl_init();
        /* fid_cxl_init() sets cxl_init_failed=true if CXL unavailable */
        if (cxl_rc != 0) {
            pr_info_ratelimited("[CXL_FID]: Hybrid alloc: CXL init returned %d, "
                                "checking fallback options\n", cxl_rc);
        }
    }

    /*
     * Priority 1: Try CXL if available
     *
     * Only try CXL if:
     * 1. Init has not failed (!cxl_init_failed)
     * 2. CXL is initialized (cxl_inited)
     * 3. CXL address is valid (cxl_addr)
     *
     * The cxl_init_failed check is critical - once CXL init fails,
     * we must NEVER attempt CXL allocation again for this kernel session.
     */
    if (!cxl_init_failed && cxl_inited && cxl_addr) {
        ptr = fid_cxl_alloc(size);
        if (ptr) {
            pr_info_ratelimited("[CXL_FID]: Hybrid alloc: CXL allocation succeeded, %zu bytes at %p\n", size, ptr);
            return ptr;
        }
        /* CXL alloc failed even though initialized - fall through */
        pr_warn("[CXL_FID]: Hybrid alloc: CXL allocation failed, trying next option\n");
    }

    /*
     * Priority 2: Try DRAM test pool if enabled
     *
     * This path is taken when:
     * 1. CXL is not available (cxl_init_failed or not initialized)
     * 2. DRAM test mode is enabled via EITHER:
     *    a) cxl_test_dram=1 (explicit enable)
     *    b) cxl_fallback_dram=1 AND CXL init failed (auto-enable)
     *
     * IMPORTANT: DRAM test pool is NOT shared memory. It exists only for
     * testing allocation logic without CXL hardware. Do not use for production.
     */
    if (cxl_test_dram || cxl_auto_dram_fallback_allowed()) {
        /* Initialize DRAM test pool on first use */
        if (!dram_test_inited) {
            int rc = dram_test_init();
            if (rc != 0) {
                pr_warn_ratelimited("[CXL_FID]: DRAM test init failed (%d), "
                                    "falling back to OBD_ALLOC\n", rc);
                goto obd_fallback;
            }
            /* Run self-check on first init */
            if (dram_test_selfcheck() != 0) {
                pr_err("[CXL_FID]: DRAM test self-check failed, disabling test mode\n");
                dram_test_fini();
                goto obd_fallback;
            }
        }

        ptr = dram_test_alloc(size);
        if (ptr) {
            pr_info_ratelimited("[CXL_FID]: Hybrid alloc: DRAM test allocation succeeded, "
                                "%zu bytes at %p (TEST MODE)\n", size, ptr);
            return ptr;
        }
        pr_warn("[CXL_FID]: Hybrid alloc: DRAM test allocation failed, falling back to OBD\n");
    }

obd_fallback:
    /*
     * Priority 3: Final fallback to OBD_ALLOC
     *
     * This is standard kernel memory allocation (kmalloc).
     */
    pr_info_ratelimited("[CXL_FID]: Hybrid alloc: Using OBD_ALLOC fallback for %zu bytes\n", size);
    OBD_ALLOC(ptr, size);
    if (ptr) {
        pr_info_ratelimited("[CXL_FID]: Hybrid alloc: OBD_ALLOC succeeded, %zu bytes at %p\n", size, ptr);
    } else {
        pr_err("[CXL_FID]: Hybrid alloc: OBD_ALLOC failed for %zu bytes\n", size);
    }
    return ptr;
}

/**
 * fid_cxl_free_hybrid - Free memory allocated by fid_cxl_alloc_hybrid
 * @ptr: Pointer to free
 * @size: Size that was allocated
 *
 * Automatically detects memory source (CXL, DRAM test, or OBD) and frees accordingly.
 */
void fid_cxl_free_hybrid(void *ptr, size_t size)
{
    if (!ptr)
        return;

    /* Check CXL first */
    if (fid_cxl_ptr_is_cxl(ptr)) {
        fid_cxl_free(ptr, size);
        return;
    }

    /* Check DRAM test pool */
    if (dram_test_ptr_is_dram(ptr)) {
        dram_test_free(ptr, size);
        return;
    }

    /* Otherwise it's OBD/kernel memory */
    OBD_FREE(ptr, size);
}

/**
 * fid_cxl_get_allocator_status - Get current allocator status for debugging
 * @buf: Buffer to write status string (must be at least 256 bytes)
 * @buf_size: Size of buffer
 *
 * Returns: Number of bytes written
 */
int fid_cxl_get_allocator_status(char *buf, size_t buf_size)
{
    const char *status;

    if (cxl_inited && cxl_addr) {
        status = "CXL active (shared persistent memory)";
    } else if (dram_test_inited && dram_test_addr) {
        if (cxl_test_dram) {
            status = "DRAM test mode EXPLICIT (cxl_test_dram=1) - FOR TESTING ONLY";
        } else {
            status = "DRAM test mode AUTO-FALLBACK (cxl_fallback_dram=1) - FOR TESTING ONLY";
        }
    } else if (cxl_auto_dram_fallback_allowed()) {
        status = "CXL init failed, DRAM auto-fallback pending first allocation";
    } else if (cxl_init_failed) {
        status = "CXL init failed, using OBD_ALLOC fallback";
    } else if (cxl_test_dram) {
        status = "DRAM test mode enabled but not initialized";
    } else {
        status = "CXL not initialized, using OBD_ALLOC fallback";
    }

    return snprintf(buf, buf_size,
                    "Allocator Status: %s\n"
                    "  CXL device present: %s\n"
                    "  CXL initialized: %s\n"
                    "  CXL init failed: %s\n"
                    "  force_cxl_alloc: %d\n"
                    "  CXL address: %p\n"
                    "  DRAM explicit test (cxl_test_dram): %d\n"
                    "  DRAM auto-fallback (cxl_fallback_dram): %d\n"
                    "  DRAM test initialized: %s\n"
                    "  DRAM test address: %p\n"
                    "  DRAM test pool size: %zu bytes\n",
                    status,
                    cxl_device_present ? "yes" : "no",
                    cxl_inited ? "yes" : "no",
                    cxl_init_failed ? "yes" : "no",
                    force_cxl_alloc,
                    cxl_addr,
                    cxl_test_dram,
                    cxl_fallback_dram,
                    dram_test_inited ? "yes" : "no",
                    dram_test_addr,
                    dram_test_pool_size);
}

/**
 * fid_cxl_ensure_pool - Guarantee that some allocation pool is ready.
 *
 * Three-level fallback:
 *   Level 1 – real CXL DAX hardware (/dev/dax0.0 found, memremap OK)
 *   Level 2 – DRAM test pool aliased as CXL (cxl_fallback_dram=1 or
 *             cxl_test_dram=1) – no cross-node sharing, but all CXL
 *             offset helpers work transparently on the DRAM pool
 *   Level 3 – neither available; caller falls back to OBD_ALLOC
 *
 * When Level 2 is used the DRAM pool base is aliased into cxl_addr and
 * cxl_inited is set so that fid_cxl_alloc(), fid_cxl_ptr_is_cxl(), and
 * all offset helpers see a coherent pool without modification.
 * fid_cxl_fini() is patched to skip memunmap() in this case.
 *
 * Returns 0 if a pool (CXL or DRAM) is now available, -ENODEV otherwise.
 */
int fid_cxl_ensure_pool(void)
{
    int rc;

    /* Level 1: CXL (or DRAM alias) already good */
    if (cxl_inited && cxl_addr)
        return 0;

    /* Try real CXL first */
    rc = fid_cxl_init();
    if (rc == 0)
        return 0;

    /* Level 2: CXL unavailable – try DRAM pool fallback */
    if (!cxl_test_dram && !cxl_auto_dram_fallback_allowed()) {
        pr_info("[CXL_FID]: ensure_pool: DRAM fallback not enabled, no pool available\n");
        return -ENODEV;
    }

    rc = dram_test_init();
    if (rc != 0) {
        pr_warn("[CXL_FID]: ensure_pool: DRAM init failed (%d), no pool available\n", rc);
        return -ENODEV;
    }

    /*
     * Alias the DRAM pool as the active CXL pool.
     * After this point cxl_addr == dram_test_addr, so all CXL offset
     * helpers (fid_cxl_ptr_is_cxl, fid_cxl_offset_to_ptr, etc.) work
     * on DRAM pool memory without any other changes.
     * cxl_device_present stays false so fid_cxl_fini() skips memunmap().
     *
     * Ordering: set cxl_addr first so any concurrent reader that sees
     * cxl_inited=true will also observe a valid cxl_addr.
     */
    WRITE_ONCE(cxl_addr, dram_test_addr);
    smp_wmb();
    WRITE_ONCE(cxl_init_failed, false);
    WRITE_ONCE(cxl_inited, true);
    pr_info("[CXL_FID]: ensure_pool: DRAM pool aliased as CXL fallback "
            "(no cross-node sharing, not persistent)\n");
    return 0;
}
EXPORT_SYMBOL(fid_cxl_ensure_pool);

/* =========================================================================
 * Fixed-size object freelist pool implementation
 * ========================================================================= */

/**
 * fid_cxl_pool_init - initialise a freelist pool and pre-allocate objects.
 *
 * Allocates a kernel-DRAM pointer array of size @cap, then fills it by
 * calling fid_cxl_alloc_hybrid() @cap times.  On a pool that partially
 * fills (e.g. CXL arena runs short) the pool is still usable; callers
 * handle exhaustion by falling back to fid_cxl_alloc().
 *
 * Returns 0 if at least one slot was successfully pre-allocated, or
 * -ENOMEM if even the pointer array itself could not be allocated.
 */
int fid_cxl_pool_init(struct fid_cxl_pool *pool, size_t obj_size, int cap)
{
	int i;

	if (!pool || obj_size == 0 || cap <= 0)
		return -EINVAL;

	memset(pool, 0, sizeof(*pool));
	spin_lock_init(&pool->fcp_lock);
	pool->fcp_obj_size = obj_size;
	pool->fcp_cap      = cap;
	atomic64_set(&pool->fcp_allocs,    0);
	atomic64_set(&pool->fcp_frees,     0);
	atomic64_set(&pool->fcp_exhausted, 0);

	OBD_ALLOC(pool->fcp_stack, (size_t)cap * sizeof(void *));
	if (!pool->fcp_stack) {
		pr_err("[CXL_POOL]: failed to alloc stack array (%d ptrs)\n",
		       cap);
		return -ENOMEM;
	}

	/*
	 * Pre-allocate objects from the CXL/DRAM arena.  Push each onto
	 * the stack so that pool_alloc() simply pops from the top.
	 *
	 * NOTE: fcp_top is incremented here without holding fcp_lock.
	 * This is safe because pool_init() is always called single-threaded
	 * (at module or subsystem init time, before the pool is published).
	 * The spinlock is only needed once the pool is visible to other CPUs.
	 */
	for (i = 0; i < cap; i++) {
		void *obj = fid_cxl_alloc_hybrid(obj_size);

		if (!obj) {
			pr_warn("[CXL_POOL]: pre-alloc stopped at %d/%d "
				"(obj_size=%zu)\n", i, cap, obj_size);
			break;
		}
		pool->fcp_stack[pool->fcp_top++] = obj;
	}

	pr_info("[CXL_POOL]: pool init: obj_size=%zu cap=%d allocated=%d\n",
		obj_size, cap, pool->fcp_top);
	return 0;
}
EXPORT_SYMBOL(fid_cxl_pool_init);

/**
 * fid_cxl_pool_alloc - pop one pre-allocated object from the pool.
 *
 * Returns NULL and increments fcp_exhausted when the pool is empty.
 * The caller should fall back to fid_cxl_alloc() in that case.
 */
void *fid_cxl_pool_alloc(struct fid_cxl_pool *pool)
{
	unsigned long flags;
	void *obj = NULL;

	if (!pool || !pool->fcp_stack)
		return NULL;

	spin_lock_irqsave(&pool->fcp_lock, flags);
	if (pool->fcp_top > 0)
		obj = pool->fcp_stack[--pool->fcp_top];
	else
		atomic64_inc(&pool->fcp_exhausted);
	spin_unlock_irqrestore(&pool->fcp_lock, flags);

	if (obj)
		atomic64_inc(&pool->fcp_allocs);
	return obj;
}
EXPORT_SYMBOL(fid_cxl_pool_alloc);

/**
 * fid_cxl_pool_free - push an object back onto the pool stack.
 *
 * If the stack is already full (overflow, which is a caller bug), the
 * object is freed via fid_cxl_free_hybrid() and a WARN fires.
 */
void fid_cxl_pool_free(struct fid_cxl_pool *pool, void *ptr)
{
	unsigned long flags;

	if (!pool || !ptr)
		return;

	spin_lock_irqsave(&pool->fcp_lock, flags);
	if (pool->fcp_top < pool->fcp_cap) {
		pool->fcp_stack[pool->fcp_top++] = ptr;
		spin_unlock_irqrestore(&pool->fcp_lock, flags);
		atomic64_inc(&pool->fcp_frees);
	} else {
		spin_unlock_irqrestore(&pool->fcp_lock, flags);
		WARN_ON_ONCE(1);
		fid_cxl_free_hybrid(ptr, pool->fcp_obj_size);
	}
}
EXPORT_SYMBOL(fid_cxl_pool_free);

/**
 * fid_cxl_pool_fini - drain the pool stack and free all remaining objects.
 *
 * After this call the pool struct is zeroed and must be re-initialised
 * before reuse.
 */
void fid_cxl_pool_fini(struct fid_cxl_pool *pool)
{
	int i;

	if (!pool || !pool->fcp_stack)
		return;

	pr_info("[CXL_POOL]: pool fini: obj_size=%zu cap=%d remaining=%d "
		"allocs=%lld frees=%lld exhausted=%lld\n",
		pool->fcp_obj_size, pool->fcp_cap, pool->fcp_top,
		(long long)atomic64_read(&pool->fcp_allocs),
		(long long)atomic64_read(&pool->fcp_frees),
		(long long)atomic64_read(&pool->fcp_exhausted));

	for (i = 0; i < pool->fcp_top; i++) {
		if (pool->fcp_stack[i])
			fid_cxl_free_hybrid(pool->fcp_stack[i],
					    pool->fcp_obj_size);
	}

	OBD_FREE(pool->fcp_stack, (size_t)pool->fcp_cap * sizeof(void *));
	memset(pool, 0, sizeof(*pool));
}
EXPORT_SYMBOL(fid_cxl_pool_fini);

EXPORT_SYMBOL(fid_cxl_init);
EXPORT_SYMBOL(fid_cxl_fini);
EXPORT_SYMBOL(cxl_lock);
EXPORT_SYMBOL(cxl_unlock);
EXPORT_SYMBOL(fid_cxl_alloc);
EXPORT_SYMBOL(fid_cxl_alloc_uninit);
EXPORT_SYMBOL(fid_cxl_free);
EXPORT_SYMBOL(fid_cxl_base);
EXPORT_SYMBOL(fid_cxl_atomic_update);
EXPORT_SYMBOL(fid_cxl_get_fld_cache);
EXPORT_SYMBOL(fid_cxl_set_fld_cache);
EXPORT_SYMBOL(fid_cxl_get_seq_ctrl);
EXPORT_SYMBOL(fid_cxl_set_seq_ctrl);
EXPORT_SYMBOL(fid_cxl_offset_is_valid);
EXPORT_SYMBOL(fid_cxl_offset_to_ptr);
EXPORT_SYMBOL(fid_cxl_ptr_to_offset);
EXPORT_SYMBOL(fid_cxl_ptr_is_cxl);
EXPORT_SYMBOL(fid_cxl_device_present);
EXPORT_SYMBOL(fid_cxl_ready);
EXPORT_SYMBOL(fid_cxl_force_alloc_enabled);
EXPORT_SYMBOL(fid_cxl_is_shared_memory);
EXPORT_SYMBOL(fid_cxl_alloc_targeted);
EXPORT_SYMBOL(fid_cxl_alloc_hybrid);
EXPORT_SYMBOL(fid_cxl_free_hybrid);
EXPORT_SYMBOL(fid_cxl_test_mode_enabled);
EXPORT_SYMBOL(fid_cxl_dram_test_init);
EXPORT_SYMBOL(fid_cxl_dram_test_fini);
EXPORT_SYMBOL(fid_cxl_get_allocator_status);
