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
 * See lustre/include/ for the full design notes.
 *
 * Performance notes (non-CXL mode vs CXL mode)
 * --------------------------------------------
 * When running on non-CXL mode (not real CXL hardware), all
 * clflush/sfence/lfence instructions are unnecessary because the default
 * lustre/include/obd_support.h is cache-coherent by hardware.
 *
 * xattrs (metadata payload) going into CXL
 * --------------------------------
 *      trusted.lov  -> file layout payloads
 *      trusted.lma  -> Lustre object identity payloads
 *      trusted.lmv  -> directory layout payloads
 *
 * These sizes refer to the xattr payload
 * 1. trusted.lov:
 *   Variable-size file layout attribute.
 *   For normal LOV_V1 layouts:
 *
 *       size = sizeof(struct lov_mds_md_v1) +
 *              stripe_count * sizeof(struct lov_ost_data_v1)
 *
 *   In practice, the common single-stripe file layout is:
 *
 *       32 + 1 * 24 = 56 bytes
 *
 *   Max is not one fixed Lustre value; it grows with stripe_count and
 *   layout type.
 *
 * struct lov_mds_md_v1 {             LOV EA mds/wire data (little-endian)
 *	__u32			lmm_magic;         LOV_MAGIC_V1
 *	enum lov_pattern	lmm_pattern;       LOV_PATTERN_RAID0, ...
 *	struct ost_id		lmm_oi;            LOV object ID
 *	__u32			lmm_stripe_size;   size of stripe in bytes
 *	__u16			lmm_stripe_count;  OST stripes in layout
 *	__u16			lmm_layout_gen;    layout generation number
 *	struct lov_ost_data_v1  lmm_objects[];     per-stripe data
 * };
 * struct lov_mds_md_v3 {             LOV EA mds/wire data (little-endian)
 *	__u32			lmm_magic;         LOV_MAGIC_V3
 *	enum lov_pattern	lmm_pattern;       LOV_PATTERN_RAID0, ...
 *	struct ost_id		lmm_oi;            LOV object ID
 *	__u32			lmm_stripe_size;   size of stripe in bytes
 *	__u16			lmm_stripe_count;  OST stripes in layout
 *	__u16			lmm_layout_gen;    layout generation number
 *	char                    lmm_pool_name[LOV_MAXPOOLNAME + 1];
 *	struct lov_ost_data_v1  lmm_objects[];     per-stripe data
 * };
 * for more information on the lov data structure, see
 * lustre/include/uapi/linux/lustre/lustre_idl.h and the LOV EA
 * documentation in the Lustre manual.
 *
 * 2. trusted.lma:
 *   Fixed-size metadata attribute.
 *   Size: sizeof(struct lustre_mdt_attrs) = 24 bytes.
 *   Average: 24 bytes.
 *   Max: 24 bytes.
 *   Real Lustre FID shape used inside trusted.lma.
 *   struct lu_fid {
 *	__u64 f_seq;
 *	__u32 f_oid;
 *	__u32 f_ver;
 *   };
 * trusted.lma payload: struct lustre_mdt_attrs.
 *
 * Lustre's LMA fields used by lustre_lma_init():
 *   lma_compat
 *   lma_incompat
 *   lma_self_fid
 * struct lustre_mdt_attrs {
 *	__u32 lma_compat;
 *	__u32 lma_incompat;
 *	struct lu_fid lma_self_fid;
 * };
 *
 * 3. trusted.lmv:
 *   Variable-size directory layout attribute. Present mainly for striped
 *   directories, not ordinary files.
 *   For LMV_V1:
 *
 *       size = sizeof(struct lmv_mds_md_v1) +
 *              stripe_count * sizeof(struct lu_fid)
 *
 *   Approximate layout:
 *
 *       56 + stripe_count * 16 bytes
 *
 *   Average depends on directory striping. For non-striped directories,
 *   this xattr is usually absent from the hot file-create path.
 *
 * struct lmv_mds_md_v1 {
 *	__u32 lmv_magic;
 *	__u32 lmv_stripe_count;
 *	__u32 lmv_master_mdt_index; // On master object, it is master
 *				    // MDT index, on slave object, it
 *				    // is stripe index of the slave obj
 *	__u32 lmv_hash_type;	    // dir stripe policy, i.e. indicate
 *				    // which hash function to be used,
 *				    // Note: only lower 16 bits is being
 *				    // used for now. Higher 16 bits will
 *				    // be used to mark the object status,
 *				    // for example migrating or dead.
 *	__u32 lmv_layout_version;  // increased each time layout changed,
 *				    // by directory migration, restripe
 *				    // and LFSCK.
 *	__u32 lmv_migrate_offset;  // once this is set, it means this
 *				    // directory is been migrated, stripes
 *				    // before this offset belong to target,
 *				    // from this to source.
 *	__u32 lmv_migrate_hash;    // hash type of source stripes of
 *				    // migrating directory
 *	__u32 lmv_padding2;
 *	__u64 lmv_padding3;
 *	char lmv_pool_name[LOV_MAXPOOLNAME + 1];  pool name
 *	struct lu_fid lmv_stripe_fids[];          FIDs for each stripe
 * };
 * for more information on the lmv data structure, see
 * lustre/include/uapi/linux/lustre/lustre_idl.h and the LMV EA
 * documentation in the Lustre manual.
 * ----
 * trusted.lov and trusted.lmv are naturally variable-sized because
 * they grow with stripe count. Lustre's own lov_mds_md_size() computes
 * LOV size as base layout header plus stripes * sizeof(struct
 * lov_ost_data_v1), and lmv_mds_md_size() computes LMV size as
 * base LMV header plus stripe_count * sizeof(struct lu_fid).
 *
 * TraCT correctness conditions for CXL shared-metadata access
 * ---------------------------------------------------------------
 * Summary of the abstract:
 * - CXL memory offers an attractive alternative by enabling multiple hosts
 *   to share a large byte-addressable memory pool, allowing KV blocks to be
 *   published and consumed without network transfer.
 * - Realizing this vision is challenging, however, because current CXL
 *   devices provide neither cross-host atomic operations nor full-device
 *   cache coherence, and expose only raw shared memory.
 * - TraCT overcomes three key challenges imposed by current CXL hardware:
 *   inter-node mutual exclusion without hardware atomics, correct visibility
 *   on non-coherent shared memory, and portable shared-memory data structures
 *   without shared pointers.
 * - To this end, it introduces a two-tiered lock, a software-managed
 *   coherence discipline, and a shared object directory.
 *
 * Main assumptions here: today's shared CXL Type-3 setting:
 * 1. where hosts do **not** have cross-host atomics and
 * 2. do **not** have full-device cache coherence,
 * As a conclusion, it must build software locking plus software-managed
 * visibility on top of raw shared memory.
 *
 * 1. use CXL shared memory as both a network-free KV transfer substrate and
 * 2. a rack-scale KV cache for disaggregated LLM serving
 * PROB: Instead of moving KV tensors over RDMA between prefill and decode
 * workers
 * SOL: TraCT lets multiple hosts access a shared byte-addressable CXL memory
 * region directly.
 *
 * BENEFIT: The paper argues that this can remove network copies and reduce
 * latency, but only if software solves three hard systems problems:
 * 1. mutual exclusion without cross-host atomics,
 * 2. correct visibility on non-coherent shared memory, and
 * 3. portable shared-memory object management without raw pointers.
 *
 * How are they solving these problems?
 * In other words, what I need to learn from it?
 * Its answer is a two-tier software lock:
 * a software-managed coherence discipline, and
 * an offset-based shared object directory.
 *
 * On the current shared CXL memory, correctness requires a full protocol:
 * - lock ownership,
 * - cacheline layout,
 * - visibility rules, and
 * - publication order all have to agree
 * Therefore, software must manage synchronization, visibility, cacheline
 * flushing, and ordering, because the hardware does not provide the normal
 * cross-host guarantees that would make a traditional lock enough by itself.
 *
 * Sumamry of the TraCT algorithm for correct shared-metadata access on CXL:
 * The problem is that current CXL Type-3 shared memory does not support
 * cross-host atomic operations -> cannot rely on a normal cross-node
 * test-and-set or compare-and-swap lock.
 * Their answer is a **two-tier lock**:
 * - First, each node serializes its own local contenders with a normal
 *   DRAM-resident mutex;
 * - Then, only the single local winner from that node participates in the
 *   global CXL-resident lock.
 * - That bounds global contenders to at most one requester per node, rather
 *   than one per thread or process
 *
 * How does the global layer work?
 * The global layer is conceptually simple:
 * * Each node has a state slot in CXL shared memory.
 * * To acquire the lock, a node marks its slot as waiting and then spins
 *   until a lock-manager thread grants it the lock.
 * * To release, the node clears its request and waits until the granted
 *   state is removed.
 * The key design choice is that the lock is **not** an uncontrolled remote
 * spin on one memory word.
 * * Instead, ownership is coordinated through separate request and granted
 *   state, and a manager thread polls and grants ownership in round-robin
 *   order.
 * That separates "I want the lock" from "the lock has been published to me,"
 * which is a cleaner model for non-coherent shared memory than a simple TAS
 * loop.
 *
 * How does the global layer work? Step-by-step:
 * 1. Each node serializes its local processes with a DRAM-resident local_lock.
 * 2. Only the winning local process is allowed to participate in the
 *    CXL-resident global_lock.
 * 3. The two locks share the same logical lock identifier.
 * 4. A process must acquire the local_lock before requesting the global_lock.
 *
 * Local lock (intra-node serialization) vs Global lock (inter-node mutual
 * exclusion)
 * ------------------------------------------------------------------------------------
 * - Local lock (before a process can even get the global lock):
 * 1. serializes its local process with a DRAM-resident local_lock
 * 2. acquire a node-local mutex in DRAM --> pthread_mutex
 * 3. If process wins --> participates in global!
 *
 * - Global lock (across nodes and over CXL):
 * 1. a node writes its slot to Waiting (W)
 * 2. spins until the manager changes the state to Granted (G).
 * 3. To release the lock, it writes the slot back to Idle (I)
 *
 * Algorithm in detail: two-tier design --> local DRAM locks first, then CXL
 * global locks
 * --------------------------------------------------------------------------------------
 * 1. TraCT groups 512 logical locks into one shared structure.
 * 2. For each node, the group stores two cacheline-sized bitmaps:
 *    req (request) and granted.
 * 3. A lock (either local or global) is identified by a group index
 *    (node slot) plus a bit position (which of 512).
 * 4. On the process side:
 *     4.1 acquire means setting the req bit and waiting until the granted
 *         bit appears;
 *     4.2 Release means clearing the request bit and waiting until the
 *         granted bit disappears.
 * 5. The manager (lock manager thread at Node 0) then processes a whole group
 *    in two passes:
 *     5.1 a release pass, where it clears granted bits whose request bits
 *         have been cleared, and
 *     5.2 a grant pass, where it computes which locks are held, which are
 *         free, and then grants waiting requests in round-robin order using
 *         an epoch counter for fairness.
 *
 * Main idea: each node first serializes local processes with a DRAM
 * local_lock, and only the winning local process participates in the
 * CXL-resident global lock.
 *
 * Regarding lock groups:
 * - Each group = 512 independent logical locks.
 * - Each bit = one logical lock.
 * - Each node has:
 *     - req[n] = "these are the locks I want"
 *     - granted[n] = "these are the locks I currently own"
 * - The paper says each group stores, for every node, two cacheline-sized
 *   bitmaps: req and granted, and a lock handle is identified by group index
 *   plus bit position.
 * - Acquiring lock b on node n means setting bit b in req[n] and waiting for
 *   the corresponding bit in granted[n].
 *
 * Algorithm 1: Lock Manager: Batched Grant/Release
 *
 * Required:
 *   N                  Number of nodes.
 *   req[N]             512-bit request bitmap per node.
 *   granted[N]         512-bit granted bitmap per node.
 *   alloc              Used-state bitmap of this lock group.
 *
 * procedure handle_lock_group(epoch)
 *
 *   // Release pass:
 *   // Keep only grants that are still requested.
 *   for n = 0 to N - 1:
 *       granted[n] = granted[n] & req[n]
 *
 *   // Compute all currently held locks.
 *   held = union_over_all_nodes(granted[n])
 *
 *   // Locks that are allocated but not currently held.
 *   free = alloc & ~held
 *
 *   // Grant pass:
 *   // Visit nodes in round-robin order based on epoch.
 *   for i = 0 to N - 1:
 *       n = (i + epoch) % N
 *
 *       // Node n wants locks that are requested, free,
 *       // and not already granted to that node.
 *       want = req[n] & free & ~granted[n]
 *
 *       // Grant all available wanted locks to node n.
 *       granted[n] = granted[n] | want
 *
 *       // Remove newly granted locks from the free set.
 *       free = free & ~want
 *
 *   epoch = epoch + 1
 *
 * Process-side acquire:
 *
 *   procedure acquire(n, b)
 *       req[n][b] = 1
 *       repeat
 *           // Wait until the lock manager grants bit b to node n.
 *       until granted[n][b] == 1
 *
 * Process-side release:
 *
 *   procedure release(n, b)
 *       req[n][b] = 0
 *       repeat
 *           // Wait until the lock manager observes the release
 *           // and clears the granted bit.
 *       until granted[n][b] == 0
 *
 * Lock acquisition is not sufficient: On top of the lock
 * ---------------------------------------------------------
 * - Lock acquisition is not sufficient on its own -> software-managed
 *   coherence must be provided!
 * - Its CXL_lock_guard combines the lock with pre-access and post-access
 *   clflush-fence:
 *      --> Because a granted lock does not automatically imply correct
 *          visibility on a non-coherent device.
 * - if a node acquires a lock but then reads stale shared metadata, the lock
 *   "worked," and the protocol still failed:
 *      --> We have to treat lock handoff and metadata visibility as one
 *          combined correctness problem, not two separate ones.
 *
 * CRITICAL: TraCT's correctness principles for CXL shared-metadata access
 * ---------------------------------------------------------------
 * TraCT says that correct shared-metadata access needs three things together,
 * CICL, FP, and XW:
 * - CICL: Independent logical contexts must not share a cache line:
 *  + each cacheline belong to a single logical context
 *  + sharing a cacheline across contexts can cause write-write conflicts,
 *    where one host's writeback silently overwrites another's
 *  + CICL avoids this by enforcing that each cacheline is written on behalf
 *    of at most one context.
 *  + TraCT aligns each such field to a cacheline boundary using
 *    __attribute__((aligned(64))) so that distinct contexts occupy distinct
 *    cachelines.
 * - FP: Every access follows an explicit flush/fence protocol:
 *  + Writes use a flush-fence-update-flush-fence sequence
 *  + reads use flush-fence-read
 *  + update denotes either a write or a read-modify-write operation
 * - XW: Each context has one synchronized writer at a time:
 *  + Each CICL context must have a single writer at the time of update ->
 *    which requires the writer to acquire a lock before modifying shared data.
 *  + Readers on all hosts that synchronize through that lock will then
 *    observe the updated state only after the writer completes its update and
 *    releases the lock.
 *  + In TraCT, this condition is enforced by having the writer acquire the
 *    corresponding lock through the two-tiered Lock mechanism before modifying
 *    shared metadata
 *
 * CRITICAL: WHAT THIS MEANS FOR XATTR + CXL (IMPLICATIONS FOR
 * CXL_XATTR_ARRAY)
 * ------------------------------------------------------------------------------
 * Implementing a TraCT-style lock per xattr entry in the array must be done.
 * However, it is probably not enough if metadata layout and publication order
 * are still unsafe!
 *
 * HOW? CXL_lock_guard
 *     Its constructor acquires the two-tier lock (XW) and performs a
 *     pre-access clflush-fence (FP), while its destructor performs a
 *     post-access clflush-fence (FP) and then releases the lock (XW). That is
 *     TraCT's way of saying: "lock ownership does not imply visibility;
 *     visibility must be forced."
 *
 * TraCT suggests a better design principle:
 * many local threads -> local DRAM serialization -> bounded CXL/global
 * contention
 */

#include <linux/string.h>
#include <linux/module.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <libcfs/libcfs.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <obd_support.h>
#include <lustre_fid.h>
#include <lustre_lmv.h>		/* [cxl-resolve P1] lmv_name_to_stripe_index */
#include <uapi/linux/lustre/lustre_idl.h>
#include <fid_cxl_alloc.h>
#include <cxl_xattr.h>
#include <linux/hash.h>
#include <linux/jump_label.h>
// for direct indexing feature
#include <linux/srcu.h>
// for new hashing log2
#include <linux/log2.h>

#include "cacheline.h"


#define CACHELINE_BYTES         64

/* Human-readable xattr kind names (exported; defined once here) */
const char * const cxl_xattr_kind_name[CXL_XATTR_MAX] = {
	[CXL_XATTR_LMA] = "lma",
	[CXL_XATTR_LOV] = "lov",
	[CXL_XATTR_LMV] = "lmv",
	[CXL_XATTR_GETATTR] = "getattr",	/* [cxl-meta] */
	[CXL_XATTR_DIRENT]  = "dirent",		/* [cxl-resolve] */
};
EXPORT_SYMBOL(cxl_xattr_kind_name);

atomic64_t cxl_xattr_stat_fallbacks = ATOMIC64_INIT(0);
EXPORT_SYMBOL(cxl_xattr_stat_fallbacks);

atomic64_t cxl_xattr_stat_size_probes = ATOMIC64_INIT(0);
EXPORT_SYMBOL(cxl_xattr_stat_size_probes);

/*
 * ---------------------------------------------------------------------------
 * CXL xattr flat-array perf counters (Patch: instrumentation only).
 *
 * These counters exist solely to identify the real bottleneck of the
 * current flat-array implementation. They MUST NOT affect functional
 * behavior:
 *   - lookup/populate/invalidate algorithms unchanged
 *   - locking, flush/fence ordering and return values unchanged
 *   - cxe_valid / payload validation rules unchanged
 *
 * Timing fields (ktime_get_ns) are only sampled when cxl_xattr_perf_debug
 * is enabled to keep the hot path cheap when instrumentation is off.
 * Pure event counters (calls / hits / misses / fallbacks / slots scanned)
 * are always cheap atomic64_inc/add and are kept unconditional so that a
 * single dump still shows useful coarse data.
 * ---------------------------------------------------------------------------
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
/* [lockfree-single] single-cacheline lock-free read path outcomes */
static atomic64_t cxl_xattr_perf_lockfree_hit              = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_lockfree_giveup           = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_lockfree_large            = ATOMIC64_INIT(0);
/* [cxl-osp phase1] cross-MDT (OSP) read path: distinguishes the foreign
 * read path from the local owned path so we can see the cross-MDT hit rate
 * (remote_get_hit / remote_get_calls) without an RPC trace. */
static atomic64_t cxl_xattr_perf_remote_get_calls          = ATOMIC64_INIT(0);
static atomic64_t cxl_xattr_perf_remote_get_hit            = ATOMIC64_INIT(0);
/* [cxl-crossmdt] cross-MDT hits split by kind, so we can see WHICH kinds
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
 * [cxl-crossmdt] Master cache switch -- the NON-CXL baseline knob.  Default 1.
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
 * [cxl-crossmdt] Owner publish-on-write switch.  Default 1: the owning MDT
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
 * [cxl-meta] Owner publishes the getattr-serving record (inode attrs) into the
 * shared pool on write, so a non-owner MDT can serve a getattr for a foreign
 * FID from CXL instead of RPC-ing the owner. Default 0: the branch is
 * behaviour-identical to stock Lustre until explicitly enabled. Requires the
 * cache on (a separate switch from the LMA/LOV/LMV publish above).
 */
static unsigned int cxl_meta_publish;
module_param(cxl_meta_publish, uint, 0644);
MODULE_PARM_DESC(cxl_meta_publish,
		 "[CXL_META] Owner publishes the getattr record into the shared "
		 "pool on write (default 0; read-offload Phase A)");

int cxl_meta_publish_enabled(void)
{
	return READ_ONCE(cxl_xattr_cache_enable) && READ_ONCE(cxl_meta_publish);
}
EXPORT_SYMBOL(cxl_meta_publish_enabled);

/*
 * [cxl-resolve] Owner publishes directory entries (name -> child FID) into the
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
 * [cxl-meta] A non-owner MDT serves a getattr for a foreign FID from the shared
 * pool (the record the owner published) instead of returning -ENOTSUPP, so read
 * load can be spread off the owning MDT (read-offload Phase B). Default 0.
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
 * [lockfree-single] Lock-free single-cacheline read switch.  Default 1: a get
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
	/* [cxl-meta] read-offload getattr record: publish/serve counters. */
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

// standard xattr entry structure in CXL -- must fit in one cache line (64 bytes),
// but the size of each xattr payload (trusted.lov, trusted.lma, trusted.lmv) can vary and may exceed 64 bytes.
// locking: (Per-Entry TraCT-style) each entry has its own lock to ensure safe concurrent access by multiple MDTs, following TraCT's two-tier locking design for CXL shared memory.
// contains payload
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
 * [lockfree-single] Max payload that lives entirely inside cacheline 0
 * (cxe_inline).  Header is fid(16) + kind(4) + len(4) + valid(4) +
 * version(4) = 32 bytes, leaving 32 bytes of the 64-byte line for the
 * inline payload.  An entry whose payload is <= this is read lock-free via
 * the cxe_version seqcount (everything the reader needs is in one cacheline,
 * which the probe proved is the only cross-host-atomic granularity on this
 * CXL hardware).  Larger payloads spill to cxe_payload (lines 1..7) and stay
 * on the per-slot locked read path.
 */
#define CXL_XATTR_SINGLELINE_MAX 32U

/* [lockfree-single] bounded seqcount retries before falling back to the lock */
#define CXL_XATTR_LOCKFREE_MAX_TRIES 5

struct cxl_xattr_entry {
	/* --- cacheline 0: header + single-line inline payload --- */
	struct lu_fid cxe_fid;       /* 16 bytes: Unique Lustre object key */
	__u32         cxe_kind;      /* 4 bytes: LMA, LOV, or LMV classification */
	__u32         cxe_len;       /* 4 bytes: Actual byte size of the payload */
	__u32         cxe_valid;     /* 4 bytes: Validity state (1 = Valid, 0 = Invalid/Empty). */
	__u32         cxe_version;   /* 4 bytes: [lockfree-single] seqcount.  0 = never
				      * written (empty), even = stable, odd = write in
				      * progress.  Lets readers detect a torn mid-write
				      * snapshot of cacheline 0 without the per-slot lock. */
	__u8          cxe_inline[CXL_XATTR_SINGLELINE_MAX];
				     /* 32 bytes: [lockfree-single] payload for small
				      * entries, co-located with version in line 0 so a
				      * lock-free reader gets header+payload atomically. */

	/* Payload starts exactly at the 2nd cacheline boundary */
	char          cxe_payload[CXL_XATTR_INLINE_MAX]; /* 448 bytes inline data buffer. Total struct size = 512 bytes */
} __attribute__((aligned(64)));

// Q1 (solved): Should we keep
// __u32 cxe_lock_bit;
// __u32 cxe_group_idx;
// or are these redundant because we can compute the lock bit and group index from the index in the array?
// group_idx = index / 512;
// lock_bit  = index % 512;
// Storing them could create another correctness problem --> if the entry is moved, reused, or corrupted, these fields can disagree with the real slot position.
// if so, cxl_xattr_entry size will vary --> carefull with cache alignment, we do not want to violate the CICL principle

// A1: Storing cxe_lock_bit and cxe_group_idx inside the CXL shared memory creates a major vulnerability.
// If a slot is wiped, reused for a different file, or suffers silent memory corruption,
// a mismatch between the explicitly stored fields and the physical slot index could cause
// an MDT node to request or release the wrong bit in a TraCT lock group.
// This would result in cross-node deadlocks or metadata corruption that
// is exceptionally difficult to root-cause.

// How can we change this and still be CICL-compliant?
// The active metadata fields take up exactly 28 bytes (16 + 4 + 4 + 4).
// To ensure that the first cacheline remains exactly 64 bytes-preserving
// strict alignment so that the payload starts exactly at byte offset
// 64, simply increase cxe_padding[28] to cxe_padding[36] (64 - 28 = 36).

/*
Q2 (done): is cxe_valid alone too weak?
A reader can observe cxe_valid = 1 but then read a stale payload if the writer has not yet completed the clflush-fence sequence.
    valid = 1
    old fid/kind
    new payload partly written
    or stale payload cacheline
Therefore, we may need a stronger state machine for the entry validity,
such as cxe_version?

Discussion:

To ensure stronger consistency guarantees, we should introduce
a versioning mechanism alongside the cxe_valid flag.
We need to support concurrent lockless readers.

Proposed solution:
------------------
To make lookups robust and fast without blocking readers,
replacing cxe_valid with a sequence counter (cxe_version),
matching the even/odd protocol utilized in previous cxl_xattr.c.
- An Odd Version means a write transaction is currently in progress (data is unstable).
- An Even Version means a transaction is complete, and the data is fully coherent and flushed.

CRITICAL: xattrs must be validated as explained below.

Proposed Writer Protocol (Under TraCT Lock) - at populate()
-----------------------------------------------------------
After find entry and acquire entry lock:
1. Read the current cxe_version from the slot. Increment it by 1 so that it becomes odd.
2. Flush the metadata cacheline containing cxe_version to CXL space (cxl_xattr_clflush_write) and issue an sfence.
3. Safely copy the lu_fid, length, and the 448-byte cxe_payload into the slot.
4. Flush the entire 512-byte slot region to the device, ensuring all payload lines hit the CXL shared substrate.
5. Increment cxe_version by 1 again so that it becomes even.
6. Perform a final cxl_xattr_clflush_write on the metadata header and issue an sfence to finalize publication.

Lockless Reader Protocol (No TraCT Lock) - at get()
---------------------------------------------------
A get() is a read-only operation that cannot acquire locks, so it must rely on the versioning protocol to ensure it only reads stable data.
The reader protocol is as follows:
1. Issue a cxl_xattr_clflush_read on the slot's first cacheline to drop any stale local CPU copies.
2. Read cxe_version. If it is 0 (empty slot) or odd (write in progress), immediately reject the slot and keep scanning.
3. Check if cxe_fid and cxe_kind match your target request. If they do not match, move to the next entry.
4. If it matches, issue a cxl_xattr_clflush_read across the remaining 7 payload cachelines to clear local lines, then copy the payload out to local DRAM.
5. Issue a final cxl_xattr_clflush_read on the first cacheline and re-sample cxe_version.
6. The Validation Check: If the version changed or became odd during your read window, a concurrent writer tore the data mid-copy. Discard the local DRAM copy and retry the read loop.

cxe_valid is sufficient as a meaningful-data flag if all readers take the read-lock.
cxe_version is only needed as an extra generation/publication check,
especially if we later optimize toward lockless reads or want stronger stale/crash/torn-publication detection.

A2:

cxe_valid is not an access-control field. It only means whether this
slot contains meaningful published data:

    cxe_valid = 1 -> valid/published xattr payload
    cxe_valid = 0 -> empty, invalid, or deleted slot

Access control is handled by the per-entry TraCT read/write lock:

    get()        takes read-lock
    populate()   takes write-lock
    invalidate() takes write-lock

Therefore, cxe_valid alone is acceptable for the locked-reader design.
A future cxe_version field would only be needed for lockless readers,
crash recovery, or additional stale/torn-publication detection.
*/

// top-level struct cxl_xattr_cache header

// xattr array
#define CXL_XATTR_CACHE_MAGIC   0x43584c58 /* "CXLX" */
#define CXL_MAX_NODES           8          /* Maximum number of sharing MDT nodes */

/* TraCT Lock Group structure handling 512 logical locks 
* The metric of 512 logical locks per group is entirely dictated 
* by hardware cacheline geometry, not by the number of nodes in the cluster.
* keeping 512 logical locks per group is the mathematically optimal choice to avoid wasting CXL memory space.
*/
// struct tract_lock_group {
// 	/* Each node gets its own cacheline-isolated 512-bit (64-byte) tracking array */
// 	__u64 req[CXL_MAX_NODES][8]     __attribute__((aligned(64)));
// 	__u64 granted[CXL_MAX_NODES][8] __attribute__((aligned(64)));
// 	__u64 alloc[8]                 __attribute__((aligned(64)));
// };

/* New lock following Dr. Ren's requests: 
"We need to have two types of lock, read lock and write lock. 
And you can google how read-write lock is implemented, 
which are classic CS locking mechanism."
*/

// This lock allows multiple threads to read from the shared resource simultaneously as long as no thread is writing. 
// On the other hand, when a thread is writing, it requires exclusive access, blocking all other readers and writers.
// Basically, get() operations will acquire the read lock, while populate() and invalidate() will acquire the write lock.
struct tract_lock_group {
    /* Reader state: many nodes may be granted read access together */
    __u64 read_req[CXL_MAX_NODES][8]     __attribute__((aligned(64)));
    __u64 read_granted[CXL_MAX_NODES][8] __attribute__((aligned(64)));

    /* Writer state: only one node (at most) can be granted write access at a time */
    __u64 write_req[CXL_MAX_NODES][8]     __attribute__((aligned(64)));
    __u64 write_granted[CXL_MAX_NODES][8] __attribute__((aligned(64)));

    __u64 alloc[8]                       __attribute__((aligned(64))); /* Bitmap tracking which locks are currently allocated (in use) */
};
// Why this tract_lock_group structure design for read-write locks?
// 1. It maintains separate request and granted bitmaps for read and write locks, allowing it to track multiple concurrent readers while still enforcing exclusive access for writers.
// 2. The alloc bitmap remains shared across both lock types, indicating which logical locks are currently in use, regardless of whether they are held for reading or writing.
// 3. This design allows for efficient lock management while adhering to TraCT's principles of independent cache lines and explicit flush/fence protocols for visibility on non-coherent shared memory.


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
						* (3 = [lockfree-single] cxe_version +
						* cxe_inline in line 0; 4 = capacity
						* 1M -> 16M, which changes the array
						* geometry, so bump to force a clean
						* re-create instead of re-adopting the
						* old 1M array. bumped so stale persisted
						* arrays are re-initialized) */
#define CXL_XATTR_LOCKS_PER_GROUP 512U        /* tract_lock_group size   */

static struct cxl_xattr_array *cxl_xattr_array_ptr; // just a pointer to the array
DEFINE_STATIC_SRCU(cxl_xattr_array_srcu);

// cxl_xattr_array_clear_slot_headers is called during initialization
// it clears all the slot headers in the CXL xattr array. 
// It iterates through each slot, setting the cxe_valid and cxe_version fields to 0, 
// and flushes the changes to ensure they are visible to other nodes accessing the shared memory.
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
	/* [cxl-crossmdt] NON-CXL baseline: report the cache absent so every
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
    struct cxl_alloc_header *hdr; // top-level header struct in CXL that points to the xattr array
	struct cxl_xattr_array *arr; // the array itself
	size_t off; // offset of the xattr array within CXL memory
	u32 capacity = CXL_XATTR_ARRAY_CAPACITY; // number of xattr entries we want to support
	u32 groups; // number of lock groups needed to support the capacity, given that each group can handle 512 locks
	u64 array_off; // byte offset
	u64 total; // 

    fid_cxl_ensure_pool(); // make sure there's a CXL pool

	if (!fid_cxl_ready() || !fid_cxl_is_shared_memory()) {
		WRITE_ONCE(cxl_xattr_array_ptr, NULL);
		pr_info("[CXL_XATTR_ARRAY]: init skipped: ready=%d shared=%d " "(backend fallback active)\n", fid_cxl_ready(), fid_cxl_is_shared_memory());
		return 0;
	} // if CXL is not ready, or not shared mem
    
    hdr = fid_cxl_base(); // get the base pointer to CXL memory, which should point to the header struct that contains the offset to the xattr array
	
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

    cxl_seq_lock(hdr); // to secure the header
    /* Recovery: a previously-published array may already live at
	 * hdr->xattr_table_root. Adopt it only after strict validation. */
    
    off = READ_ONCE(hdr->xattr_table_root); // read the offset of the xattr array from the header
	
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
			// TODO: given that fini uses rcu_assign_pointer, should we also use rcu_assign_pointer here for symmetry and to ensure proper memory ordering?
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
	 *   [cxl_xattr_array header][tract_lock_group * groups]
	 *   [cxl_xattr_entry slots * capacity]
	 * array_off is 512-byte aligned so each 512-byte slot is
	 * cacheline aligned. */

	groups = DIV_ROUND_UP(capacity, CXL_XATTR_LOCKS_PER_GROUP); // calculate how many lock groups we need to support the desired capacity, given that each group can handle 512 locks
	array_off = ALIGN(sizeof(*arr) +
			  (u64)groups * sizeof(struct tract_lock_group),
			  512); // calculate the byte offset where the xattr entries will start, which is after the array header and the lock groups. We align this to 512 bytes to ensure that the entries start at a clean boundary, which can help with performance and alignment requirements of the CXL device.
	total = ALIGN(array_off +
		      (u64)capacity * sizeof(struct cxl_xattr_entry),
		      512); // calculate the total size of the reserved CXL memory for the xattr array, which includes the header, the lock groups, and the entries. We align this to 512 bytes as well to ensure that we are reserving a clean block of memory.

	// arr = fid_cxl_alloc((size_t)total); // allocate the required size of CXL memory for the xattr array, including header, lock groups, and entries. This will return a pointer to the allocated region, or NULL if allocation fails.
	pr_info("[CXL_XATTR_ARRAY]: raw allocation begin: total=%llu total_mb=%llu metadata_bytes=%llu capacity=%u\n",
		(unsigned long long)total, (unsigned long long)(total >> 20),
		(unsigned long long)array_off, capacity);
	arr = fid_cxl_alloc_uninit((size_t)total, 512);
	if (!arr) {
		WRITE_ONCE(cxl_xattr_array_ptr, NULL);
		cxl_seq_unlock(hdr); // release the header lock before returning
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

	// memset(arr, 0, (size_t)total); // zero out the allocated memory to ensure a clean state. This is important because we will be relying on fields like cxe_valid and cxe_version to determine the state of each entry, and we want them to start in a known state (e.g., valid = 0, version = 0).
	pr_info("[CXL_XATTR_ARRAY]: metadata init begin: bytes=%llu (slots not memset)\n",
		(unsigned long long)array_off);
	memset(arr, 0, (size_t)array_off);
    // now, we need to initialize the array fields 
	arr->cxc_magic          = CXL_XATTR_CACHE_MAGIC;
	arr->cxc_version        = CXL_XATTR_ARRAY_VERSION;
	arr->cxc_total_size     = total;
	arr->cxc_entry_size     = sizeof(struct cxl_xattr_entry);
	arr->cxc_array_capacity = capacity;
	arr->cxc_array_offset   = array_off;
	arr->cxc_epoch          = 0;
	arr->cxc_num_lock_groups = groups;

    // flush
	// cxl_xattr_clflush_write(arr, (size_t)total);
	// flush initialized metadata only; slot headers are cleared below.
	cxl_xattr_clflush_write(arr, (size_t)array_off);
	pr_info("[CXL_XATTR_ARRAY]: metadata init done \n");
	cxl_xattr_array_clear_slot_headers(arr);


    // convert the pointer to the xattr array back to an offset
    // which we will store in the header so that other nodes can find it
	off = fid_cxl_ptr_to_offset(arr); 
    // This is the critical publication step: 
    // once we write this offset to the header and flush it, 
    // other nodes will be able to see the new array and start using it.
    
	if (!off) {
        // can't publish a zero offset, treat as failure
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
    
	WRITE_ONCE(hdr->xattr_table_root, off); // ! 
	cxl_xattr_clflush_write(&hdr->xattr_table_root,
				sizeof(hdr->xattr_table_root));
	// TODO: given that fini uses rcu_assign_pointer, should we also use rcu_assign_pointer here for symmetry and to ensure proper memory ordering?
	WRITE_ONCE(cxl_xattr_array_ptr, arr); // !

	cxl_seq_unlock(hdr);
	return 0;
}
EXPORT_SYMBOL(cxl_xattr_array_init);

// wrapper for cxl_xattr_array_init() to be called by the module init function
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
	// WRITE_ONCE(cxl_xattr_array_ptr, NULL);
	// smp_wmb();
	rcu_assign_pointer(cxl_xattr_array_ptr, NULL);
	synchronize_srcu(&cxl_xattr_array_srcu);
	pr_info("[CXL_XATTR_ARRAY]: fini: clearing runtime pointer only, "
	"CXL-resident array preserved for recovery\n");
}
EXPORT_SYMBOL(cxl_xattr_array_fini);

// wrapper for cxl_xattr_array_fini() to be called by the module exit function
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
 * [cxl-resolve P1] Diagnostic for LMV-payload rejections. Gated behind the
 * cxl_xattr_perf_debug key (silent in production), it names which check
 * failed plus magic / lengths, so a single Phase-1 run reveals why the walker
 * could not read a striped dir's LMV -- the bad_payload_by_kind_lmv counter
 * only says "rejected", not why. @val carries the per-reason number (needed
 * length, header size, or stripe index; see each call site).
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
        return false; // if no lmv or too small to even contain magic, reject immediately

    magic = lmv->lmv_magic; // magic is a field in lmv that identifies the layout version/type
    switch (magic) {
    case LMV_MAGIC_V1:
    case LMV_MAGIC_STRIPE: {
        // let's explain why we need all these below
        const size_t hdr_sz = sizeof(struct lmv_mds_md_v1); //header size
        const size_t fid_sz = sizeof(struct lu_fid); // fid size
        __u32 stripe_count; // stripe count var
        size_t need; // total size needed for this payload based on the header and stripe count
        __u32 i; // loop index for checking each stripe's FID

        if (len < hdr_sz) {
			cxl_lmv_reject("truncated header", magic, len, hdr_sz, 0);
			return false;
		}

        stripe_count = lmv->lmv_stripe_count; // read stripe count from header
        if (stripe_count == 0) {
            cxl_lmv_reject("stripe_count==0", magic, len, hdr_sz, 0);
            return false;
        }

        if ((size_t)stripe_count > (SIZE_MAX - hdr_sz) / fid_sz)
			return false; // Why? We must be careful about integer overflow when calculating the total size needed for the payload. If stripe_count is very large, then hdr_sz + stripe_count * fid_sz could overflow and wrap around, causing the check to pass incorrectly

        need = hdr_sz + (size_t)stripe_count * fid_sz;
        if (len < need) {
            cxl_lmv_reject("truncated fid array", magic, len, need, stripe_count);
            return false; // if the provided buffer length is less than what we need based on the header and stripe count, reject
        }

        for (i = 0; i < stripe_count; i++) {
            if (cxl_xattr_fid_is_zero(&lmv->lmv_stripe_fids[i])) {
				cxl_lmv_reject("zero stripe fid", magic, len, i, stripe_count);
				return false; // if any of the stripe FIDs is zero, reject
            }
        }
        return true; // if all checks pass, the payload is valid
    }
    case LMV_MAGIC_FOREIGN: {
        const struct lmv_foreign_md *lfm = buf; // cast
		const size_t hdr_sz = sizeof(struct lmv_foreign_md); // header size of cast struct

        if (len < hdr_sz) {
            cxl_lmv_reject("foreign: truncated header", magic, len, hdr_sz, 0);
            return false; // if buffer is smaller than the header, reject immediately
        }

        if ((size_t)lfm->lfm_length > len - hdr_sz) {
            cxl_lmv_reject("foreign: bad lfm_length", magic, len, lfm->lfm_length, 0);
            return false; // if the length specified in the header exceeds the actual buffer length, reject
        }
        return true; // if all checks pass, the payload is valid
    }
    default:
        cxl_lmv_reject("unknown magic", magic, len, 0, 0);
        return false; // if magic is unknown, reject, just in case
    }
}

/* -----------------------------------------------------------------------
* cxl_xattr_validate_lma_payload
* --------------------------------------------------------------------- */
/*
* trusted.lma is fixed-size (struct lustre_mdt_attrs). The most
* important invariant for caching is that lma_self_fid matches the FID
* we used as the cache key — otherwise we would happily serve a
* different inode's LMA, which is precisely the class of mdtest
* corruption this patch defends against.
* Rules:
*   - buf and key_fid must be non-NULL.
*   - len must be at least sizeof(struct lustre_mdt_attrs).
*   - lma_self_fid must be non-zero.
*   - lma_self_fid must exactly equal key_fid.
*
* Returns true ONLY on a clean match.
* --------------------------------------------------------------------- */
static bool cxl_xattr_validate_lma_payload(const void *buf, size_t len, const struct lu_fid *key_fid)
{
    const struct lustre_mdt_attrs *lma = buf; // cast
    
    if (!buf || !key_fid)
        return false; // basic checks, empty or missing FID

    if (len < sizeof(struct lustre_mdt_attrs))
        return false; // buffer too small 
    
    if (cxl_xattr_fid_is_zero(&lma->lma_self_fid))
        return false; // lma_self_fid must be non-zero

    if (!cxl_xattr_fid_equals(&lma->lma_self_fid, key_fid))
        return false; // lma_self_fid must match the key FID exactly

    return true; // if all checks pass, the payload is valid
}

// overall, let's create a function that checks everything so it is easier to call, filtered by type/kind
/*
 * [cxl-meta] Validate a getattr record: exact size + magic + self-FID match.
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
 * [cxl-resolve] Validate a directory-entry record (kind CXL_XATTR_DIRENT):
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
		return false; // if no buf or len zero, reject

    if (len > CXL_XATTR_INLINE_MAX)
		return false; // if payload len is too large to fit in the inline buffer, reject

	switch (kind) {
	case CXL_XATTR_LOV:
		return cxl_xattr_validate_lov_payload(buf, len);
	case CXL_XATTR_LMV:
		return cxl_xattr_validate_lmv_payload(buf, len);
	case CXL_XATTR_LMA:
		return cxl_xattr_validate_lma_payload(buf, len, key_fid);
	case CXL_XATTR_GETATTR:	/* [cxl-meta] */
		return cxl_xattr_validate_getattr_payload(buf, len, key_fid);
	case CXL_XATTR_DIRENT:	/* [cxl-resolve] */
		return cxl_xattr_validate_dirent_payload(buf, len);
	default:
		return false; // unknown kind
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
/* -----------------------------------------------------------------------
 * cxl_xattr_get - lookup an xattr in the CXL array.
 *
 * Bounded full-array scan over [0, cxc_array_capacity). NO hashing
 * the array is a flat set of fixed 512-byte slots:
 * (fid, kind) and match performed under the per-slot read lock.
 *
 * cxe_valid == 0 slots are NOT termination markers; they are simply
 * empty/invalid and must be skipped (the scan must continue).
 *
 * Returns:
 *   >= 0  payload length on hit (and copied to buf when buf != NULL)
 *   -EINVAL  invalid caller arguments
 *   -ENOENT  miss / safe fallback (incl. malformed cached payload)
 *   -ERANGE  buf is non-NULL but buflen < cxe_len
 * --------------------------------------------------------------------- */
/*
 * [cxl phase2] Shared get worker.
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
	const void *src;	/* [lockfree-single] payload source (inline or cxe_payload) */

    // first check
	if (!fid || kind >= CXL_XATTR_MAX || cxl_xattr_fid_is_zero(fid))
		return -EINVAL;

	cxl_xattr_perf_inc(&cxl_xattr_perf_get_calls);
	cxl_xattr_perf_inc(&cxl_xattr_perf_get_by_kind[kind]);
	if (!owned)
		cxl_xattr_perf_inc(&cxl_xattr_perf_remote_get_calls);


	srcu_idx = srcu_read_lock(&cxl_xattr_array_srcu);

    // get current array pointer
    arr = cxl_xattr_array_current();
    if (!arr || !cxl_xattr_array_layout_ok(arr)) {
		cxl_xattr_perf_inc(&cxl_xattr_perf_fallbacks);
        cxl_xattr_perf_inc(&cxl_xattr_perf_misses);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
        return -ENOENT; // cache disabled or malformed, fallback to backend
    }

	// We have a valid array pointer and layout
	// Now we need to scan the array for a matching entry.
	idx = cxl_xattr_slot_index(fid, kind, arr->cxc_array_capacity);
   	e = cxl_xattr_array_slot(arr, idx);

	/*
	 * [lockfree-single] Fast path: serve small entries with NO per-slot read
	 * lock via the cxe_version seqcount.  Everything the reader validates and
	 * copies (fid, kind, len, valid, version, inline payload) lives in
	 * cacheline 0, which the torn-read probe showed is the only granularity
	 * with atomic cross-host visibility on this CXL hardware.  A large entry
	 * (payload in lines 1..7) or a retry-exhausted snapshot falls through to
	 * the locked path below.  The writer maintains cxe_version unconditionally
	 * so this is safe to toggle at runtime.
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
		return -ENOENT; // treat lock failure as a miss, fallback to backend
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

	/* [lockfree-single] payload source: inline (line 0) for small entries,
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
	// we are good here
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

    // now, let's scan the array for a matching entry
    // for (i = 0; i < arr->cxc_array_capacity; i++) {
    //     struct cxl_xattr_entry *e = cxl_xattr_array_slot(arr, i);
    //     // len and rc
    //     u32 len;
    //     int rc;

    //     scanned++;

    //     // Read lock first; on -EINVAL/-ETIMEDOUT we cannot trust
	// 	// this slot, so skip it and keep scanning the rest. */
	// 	t0 = cxl_xattr_perf_ts();
	// 	rc = cxl_xattr_read_lock(arr, i);
	// 	t1 = cxl_xattr_perf_ts();
	// 	cxl_xattr_perf_acc_ns(&cxl_xattr_perf_read_lock_wait_ns, t0, t1);
	// 	if (rc != 0)
	// 		continue;

    //     // FP: invalidate stale local lines before reading the
	// 	// shared metadata cacheline
	// 	t0 = cxl_xattr_perf_ts();
	// 	cxl_xattr_clflush_read(e, CACHELINE_BYTES);
	// 	t1 = cxl_xattr_perf_ts();
	// 	cxl_xattr_perf_acc_ns(&cxl_xattr_perf_flush_read_ns, t0, t1);

    //     // a (fid, kind) match. Matching FID alone would
	// 	// be incorrect: a single object may have LMA + LOV (+ LMV)
	//     // cached simultaneously in different slots.
    //     if (e->cxe_valid != 1 || e->cxe_kind != (u32)kind ||
	// 	!cxl_xattr_fid_equals(&e->cxe_fid, fid)) {
	// 		cxl_xattr_read_unlock(arr, i); // release read lock before skipping
	// 		continue;
	// 	}

    //     len = e->cxe_len;
    //     if (len == 0 || len > CXL_XATTR_INLINE_MAX) {
	// 		/* critical: malformed length on a valid slot. Treat
	// 		 * as a miss for this slot; do not return malformed
	// 		 * data, do not -EINVAL the caller. */
	// 		cxl_xattr_read_unlock(arr, i); // release read lock before skipping
	// 		continue;
	// 	}

    //     // again, invalidate before reading the payload to avoid stale cachelines
    //     t0 = cxl_xattr_perf_ts();
    //     cxl_xattr_clflush_read(e->cxe_payload, len);
    //     t1 = cxl_xattr_perf_ts();
    //     cxl_xattr_perf_acc_ns(&cxl_xattr_perf_flush_read_ns, t0, t1);

    //     // validate the payload before returning
    //     t0 = cxl_xattr_perf_ts();
    //     rc = cxl_xattr_validate_payload(kind, fid, e->cxe_payload, len) ? 1 : 0;
    //     t1 = cxl_xattr_perf_ts();
    //     cxl_xattr_perf_acc_ns(&cxl_xattr_perf_payload_validate_ns, t0, t1);
    //     if (!rc) {
	// 		cxl_xattr_read_unlock(arr, i);
	// 		atomic64_add(scanned, &cxl_xattr_perf_get_slots_scanned);
	// 		atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
	// 		cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
	// 		atomic64_inc(&cxl_xattr_perf_fallbacks);
	// 		atomic64_inc(&cxl_xattr_perf_misses);
	// 		return -ENOENT; /* safe backend fallback */
	// 	}
    //     if (!buf) {
	// 		cxl_xattr_read_unlock(arr, i);
	// 		atomic64_add(scanned, &cxl_xattr_perf_get_slots_scanned);
	// 		atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
	// 		cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
	// 		atomic64_inc(&cxl_xattr_perf_hits);
	// 		return (int)len;
	// 	}
	// 	if (buflen < len) {
	// 		cxl_xattr_read_unlock(arr, i);
	// 		atomic64_add(scanned, &cxl_xattr_perf_get_slots_scanned);
	// 		atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
	// 		cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
	// 		atomic64_inc(&cxl_xattr_perf_hits);
	// 		return -ERANGE;
	// 	}

    //     memcpy(buf, e->cxe_payload, len); // copy payload to caller buffer
    //     rc = (int)len;
    //     cxl_xattr_read_unlock(arr, i); // release read lock after done
    //     atomic64_add(scanned, &cxl_xattr_perf_get_slots_scanned);
    //     atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
    //     cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
    //     atomic64_inc(&cxl_xattr_perf_hits);
    //     return rc; // return payload length on hit
    // }
    // atomic64_add(scanned, &cxl_xattr_perf_get_slots_scanned);
    // atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
    // cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
    // atomic64_inc(&cxl_xattr_perf_misses);
    // atomic64_inc(&cxl_xattr_perf_fallbacks);
    // return -ENOENT; // no matching entry found, safe fallback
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
 * [cxl-osp phase1] Cross-host read for the OSP cross-MDT path: the value was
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
 * [cxl-meta] Read-offload record wrappers.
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
 * [cxl-resolve] -------- directory-entry resolution records ------------------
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
	/*
	 * Fold f_oid into the LOW bits of h. Without this, f_oid only
	 * reaches the high half of h, and cxl_xattr_slot_index() cancels
	 * that half when it rebuilds the mix from (f_seq, f_oid): two
	 * directories in the same FID sequence holding a child of the
	 * same name then hash to the same slot and overwrite each other
	 * (one slot per key, no probing). Verified Dec 3, 2026: chains
	 * c1..c4/a/b/.../file resolved only for the last-built chain;
	 * a model of these two functions gives the same slot for every
	 * f_oid, and 48/48 distinct slots with this line added.
	 */
	h ^= (u64)dir_fid->f_oid * GOLDEN_RATIO_64;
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
	// return cxl_xattr_populate(&pfid, CXL_XATTR_DIRENT, &rec, sizeof(rec), 0);
	rc = cxl_xattr_populate(&pfid, CXL_XATTR_DIRENT, &rec, sizeof(rec), 0);
	pr_info_ratelimited("[CXL_DIR] populate dir=" DFID " name='%.*s' child=" DFID " pfid=" DFID " rc=%d\n",
			    PFID(dir_fid), (int)namelen, name, PFID(child_fid), PFID(&pfid), rc);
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
 * [cxl-resolve P1] Resolve ONE path component through a possibly-striped dir.
 * If dir_fid is a DNE2 striped directory (its LMV is published in CXL), hash the
 * name to a stripe and look the entry up under that stripe's FID; otherwise look
 * it up under dir_fid directly (the placed-dir / Phase-0 path). Mirrors the
 * client's stripe routing (lsm_name_to_stripe_info -> lmv_name_to_stripe_index).
 */
static int cxl_dirent_walk_one(const struct lu_fid *dir_fid,
			       const char *name, unsigned int namelen,
			       struct lu_fid *child_fid)
{
	char lmvbuf[CXL_XATTR_INLINE_MAX] __aligned(8);
	struct lmv_mds_md_v1 *lmv = (struct lmv_mds_md_v1 *)lmvbuf;
	struct lu_fid lookup_fid = *dir_fid;	/* default: not striped */
	bool used_lmv = false;
	int stripe_idx = -1;
	int lmv_rc;
	int rc;

	/* striped dir? read its LMV from CXL (cross-host, invalidate-first) and
	 * validate it with this file's own validator -- it checks magic,
	 * stripe_count>=1, that all stripe FIDs fit the payload AND are non-zero,
	 * so after it passes, idx < stripe_count is a safe, in-bounds access. A
	 * striped dir keeps its entries in the STRIPE objects (never the master),
	 * for ANY stripe count, so we must route via the LMV. */
	// rc = __cxl_xattr_get(dir_fid, CXL_XATTR_LMV, lmvbuf, sizeof(lmvbuf),
	// 		     false);
	// if (rc > 0 && cxl_xattr_validate_lmv_payload(lmvbuf, (size_t)rc)) {
	// 	int idx = lmv_name_to_stripe_index(lmv, name, (int)namelen);

	// 	if (idx >= 0 && (__u32)idx < lmv->lmv_stripe_count)
	// 		lookup_fid = lmv->lmv_stripe_fids[idx];
	lmv_rc = __cxl_xattr_get(dir_fid, CXL_XATTR_LMV, lmvbuf,
				 sizeof(lmvbuf), false);
	if (lmv_rc > 0 &&
	    cxl_xattr_validate_lmv_payload(lmvbuf, (size_t)lmv_rc)) {
		stripe_idx = lmv_name_to_stripe_index(lmv, name, (int)namelen);
		if (stripe_idx >= 0 &&
		    (__u32)stripe_idx < lmv->lmv_stripe_count) {
			lookup_fid = lmv->lmv_stripe_fids[stripe_idx];
			used_lmv = true;
		}
	}
	// return cxl_dirent_get(&lookup_fid, name, namelen, child_fid);
	fid_zero(child_fid);
	rc = cxl_dirent_get(&lookup_fid, name, namelen, child_fid);
	pr_info_ratelimited("[CXL_RESOLVE] walk_one dir=" DFID
			    " name='%.*s' lmv_rc=%d used_lmv=%d stripe=%d lookup=" DFID
			    " dirent_rc=%d child=" DFID "\n",
			    PFID(dir_fid), (int)namelen, name, lmv_rc,
			    used_lmv, stripe_idx, PFID(&lookup_fid), rc,
			    PFID(child_fid));
	return rc;
}

/*
 * [cxl-resolve P2] Walk a slash-separated PATH from a start dir FID entirely out
 * of CXL (per component: cxl_dirent_walk_one, which handles placed + striped),
 * writing the final FID to *out. Length-bounded (does NOT rely on a NUL in
 * @path) and non-destructive, so it is safe to call directly on an MDS lu_name
 * buffer. Skips leading/duplicate/trailing slashes. Returns the number of
 * components resolved (>= 0) on full success, or the negative errno from the
 * first component that misses (*out then holds the partial FID). This is the
 * shared resolver: the debug trigger below and the MDS getattr-by-name handler
 * (cxl_resolve_enable + a '/'-carrying name) both call it.
 */
/* [cxl-eval] Read-only mechanism counters for the resolve path -- the numbers
 * behind the Fig 2 "RPCs replaced" breakdown. Bumped once per cxl_resolve_path
 * call (covers the MDS getattr-by-name hook and the debug trigger) ONLY when
 * cxl_resolve_stats_enable is set. A full hit resolves @ret components in ONE
 * RPC that vanilla would have done as @ret serial lookups, so
 * components_resolved == lookup RPCs eliminated.
 *   enable:  echo 1 > /sys/module/obdclass/parameters/cxl_resolve_stats_enable
 *   read:    cat    /sys/module/obdclass/parameters/cxl_resolve_stats
 *   disable: echo 0 > /sys/module/obdclass/parameters/cxl_resolve_stats_enable
 *
 * Default OFF: the 4 shared atomics bounce cachelines under np-wide stat load,
 * so they stay dark during throughput (Fig 1) runs and are enabled only for a
 * dedicated mechanism-collection pass. Enabling (0->1) zeroes the counters, so
 * the values read after a pass are that pass's totals.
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
		int ret = rc ? rc : (int)n;	/* [cxl-eval] mechanism counters */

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

/* [cxl-eval] Runtime gate for the resolve mechanism counters above. Default 0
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

/* [cxl-eval] Read-only dump of the resolve mechanism counters (Fig 2 breakdown).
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
 * [cxl-resolve] Phase-0/1 measurement trigger. Write "<seq> <oid> a/b/c/file"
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
/* -----------------------------------------------------------------------
* This function insert or update a (fid, kind) entry.
 * Bounded full-array scan to locate either:
 *   1. an exact (fid, kind) update target (if exists), or
 *   2. the first cxe_valid == 0 reusable slot for a fresh insert.
 *
 * Publication uses the TraCT-compliant ordering:
 * clear cxe_valid, flush, write metadata + payload,
 * flush full slot, set cxe_valid = 1, flush. The per-slot write lock
 * provides the XW (single-writer) guarantee and excludes readers.
 * 
 * Returns 0 on success or on safe-skip (cache full / lock timeout /
 * payload too large / payload validation rejected). Negative errno
 * only for genuinely invalid caller arguments.
 * --------------------------------------------------------------------- */
int cxl_xattr_populate(const struct lu_fid *fid, enum cxl_xattr_kind kind, 
    const void *payload, size_t payload_len, __u32 generation)
{
    struct cxl_xattr_array *arr;
	struct cxl_xattr_entry *e;
	int srcu_idx;
    
    u32 idx;
	int rc;


    // check basic arguments first
	if (!fid || kind >= CXL_XATTR_MAX || cxl_xattr_fid_is_zero(fid) ||
	    !payload || payload_len == 0)
		return -EINVAL;

	cxl_xattr_perf_inc(&cxl_xattr_perf_populate_calls);
	cxl_xattr_perf_inc(&cxl_xattr_perf_populate_by_kind[kind]);


    if (payload_len > CXL_XATTR_INLINE_MAX) {
        pr_info("[CXL_XATTR_ARRAY] Payload too large for CXL cache, skipping populate");
        cxl_xattr_perf_inc(&cxl_xattr_perf_fallbacks);
        return 0;
    }

    // check malformed payloads
    // t0 = cxl_xattr_perf_ts();
    // validated = cxl_xattr_validate_payload(kind, fid, payload, payload_len);
    // t1 = cxl_xattr_perf_ts();
    // cxl_xattr_perf_acc_ns(&cxl_xattr_perf_payload_validate_ns, t0, t1);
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
        return 0; // CXL xattr array unavailable or layout invalid; skip populate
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
	// re-enable just the counting block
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

	// LRU collision policy: overwrite whatever sits here.
	/* No need to check old contents; the slot is ours.
	*
	* The per-slot write lock excludes other WRITERS, but [lockfree-single]
	* lock-free readers may run concurrently, so publication is bracketed by
	* the cxe_version seqcount (odd while in progress) rather than relying on
	* reader exclusion.  All modified cachelines are flushed and a final
	* sfence is issued before releasing the write lock.
	*/
	/*
	 * [lockfree-single] Publish under the write lock, bracketed by the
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
	// go on
	cxl_xattr_perf_inc(&cxl_xattr_perf_populate_published);
	cxl_xattr_perf_inc(&cxl_xattr_perf_populate_published_by_kind[kind]);
	atomic64_add(payload_len, &cxl_xattr_perf_populate_bytes);

	cxl_xattr_write_unlock(arr, idx);
	srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
	return 0; // return success

	// /* Pass 1: locate exact-match update target, or first reusable slot.
	//  * Bounded full-array scan; do NOT stop at the first invalid slot. */
    
    // for (i = 0; i < arr->cxc_array_capacity; i++) {
	// 	int lrc;
	// 	e = cxl_xattr_array_slot(arr, i);

	// 	scanned++;

	// 	t0 = cxl_xattr_perf_ts();
	// 	lrc = cxl_xattr_read_lock(arr, i);
	// 	t1 = cxl_xattr_perf_ts();
	// 	cxl_xattr_perf_acc_ns(&cxl_xattr_perf_read_lock_wait_ns, t0, t1);
	// 	if (lrc != 0)
	// 		continue;

	// 	t0 = cxl_xattr_perf_ts();
	// 	cxl_xattr_clflush_read(e, CACHELINE_BYTES);
	// 	t1 = cxl_xattr_perf_ts();
	// 	cxl_xattr_perf_acc_ns(&cxl_xattr_perf_flush_read_ns, t0, t1);

	// 	if (e->cxe_valid == 1 &&
	// 	e->cxe_kind == (u32)kind &&
	// 	cxl_xattr_fid_equals(&e->cxe_fid, fid)) {
	// 		target_idx = i;
	// 		target_is_update = true;
	// 		cxl_xattr_read_unlock(arr, i);
	// 		break;
	// 	}
	// 	if (e->cxe_valid == 0 && first_free == UINT_MAX)
	// 		first_free = i;

	// 	cxl_xattr_read_unlock(arr, i);
    // }
    // if (target_idx == UINT_MAX) {
	// 	if (first_free == UINT_MAX) {
	// 		atomic64_add(scanned, &cxl_xattr_perf_populate_slots_scanned);
	// 		atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
	// 		cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
	// 		atomic64_inc(&cxl_xattr_perf_fallbacks);
	// 		return 0; /* cache full: safe skip */
	// 	}
	// 	target_idx = first_free;
	// 	target_is_update = false;
	// }

    // /* Pass 2: take write lock and re-validate slot state under XW. */
    // t0 = cxl_xattr_perf_ts();
    // {
    //     int lrc = cxl_xattr_write_lock(arr, target_idx);
    //     t1 = cxl_xattr_perf_ts();
    //     cxl_xattr_perf_acc_ns(&cxl_xattr_perf_write_lock_wait_ns, t0, t1);
    //     if (lrc != 0) {
    //         atomic64_add(scanned, &cxl_xattr_perf_populate_slots_scanned);
    //         atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
    //         cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
    //         atomic64_inc(&cxl_xattr_perf_fallbacks);
    //         return 0; /* timeout: safe skip */
    //     }
    // }
	
	// e = cxl_xattr_array_slot(arr, target_idx);
	// t0 = cxl_xattr_perf_ts();
	// cxl_xattr_clflush_read(e, CACHELINE_BYTES);
	// t1 = cxl_xattr_perf_ts();
	// cxl_xattr_perf_acc_ns(&cxl_xattr_perf_flush_read_ns, t0, t1);

	// if (target_is_update) {
	// 	/* Confirm the slot is still our exact (fid, kind). If
	// 	 * something else slid in (e.g. invalidate + reuse), do
	// 	 * NOT overwrite it — skip safely. */
	// 	if (!(e->cxe_valid == 1 &&
	// 	e->cxe_kind == (u32)kind &&
	// 	cxl_xattr_fid_equals(&e->cxe_fid, fid))) {
	// 		cxl_xattr_write_unlock(arr, target_idx);
	// 		atomic64_add(scanned, &cxl_xattr_perf_populate_slots_scanned);
	// 		atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
	// 		cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
	// 		atomic64_inc(&cxl_xattr_perf_fallbacks);
	// 		return 0;
	// 	}
    // } else {
    //     /* Confirm the slot is still reusable. Refuse to overwrite
	// 	 * a now-valid entry (which may belong to a different
	// 	 * (fid, kind) — composite key rule). */
	// 	if (e->cxe_valid != 0) {
	// 		cxl_xattr_write_unlock(arr, target_idx);
	// 		atomic64_add(scanned, &cxl_xattr_perf_populate_slots_scanned);
	// 		atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
	// 		cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
	// 		atomic64_inc(&cxl_xattr_perf_fallbacks);
	// 		return 0;
	// 	}
	// }

    // // Now, flush new payload following the TraCT publication protocol
    // e->cxe_valid = 0;
    // t0 = cxl_xattr_perf_ts();
    // cxl_xattr_clflush_write(e, CACHELINE_BYTES); // flush the valid flag to ensure visibility of the invalidation before we write the new data
    // t1 = cxl_xattr_perf_ts();
    // cxl_xattr_perf_acc_ns(&cxl_xattr_perf_flush_write_ns, t0, t1);

    // // write cxe_fid / cxe_kind / cxe_len
    // // write inline payload
    // e->cxe_fid  = *fid;
	// e->cxe_kind = (u32)kind;
	// e->cxe_len  = (u32)payload_len;
	// memcpy(e->cxe_payload, payload, payload_len);

    // // flush again
    // t0 = cxl_xattr_perf_ts();
    // cxl_xattr_clflush_write(e, sizeof(*e));
    // t1 = cxl_xattr_perf_ts();
    // cxl_xattr_perf_acc_ns(&cxl_xattr_perf_flush_write_ns, t0, t1);

    // // change cxe_valid
	// e->cxe_valid = 1;
	// t0 = cxl_xattr_perf_ts();
	// cxl_xattr_clflush_write(e, CACHELINE_BYTES);
	// t1 = cxl_xattr_perf_ts();
	// cxl_xattr_perf_acc_ns(&cxl_xattr_perf_flush_write_ns, t0, t1);

    // // let writer lock go
    // cxl_xattr_write_unlock(arr, target_idx);
    // atomic64_add(scanned, &cxl_xattr_perf_populate_slots_scanned);
    // atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
    // cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
	// return 0;
}
EXPORT_SYMBOL(cxl_xattr_populate);
/* -----------------------------------------------------------------------
 * cxl_xattr_invalidate
 * --------------------------------------------------------------------- */
 /* -----------------------------------------------------------------------
 * cxl_xattr_invalidate - mark an exact (fid, kind) entry invalid.
 * Bounded full-array scan; for each slot acquire the per-slot write
 * lock, refresh the metadata header, and only invalidate on an exact
 * (fid, kind) match. Invalidating LOV must NOT affect LMA or LMV for
 * the same FID, and vice versa.
 *
 * This is a void best-effort invalidation API. Invalid arguments, cache
 * disablement, layout failure, no match, or lock timeout all return
 * silently after leaving the backend as the source of truth.
 * --------------------------------------------------------------------- */
void cxl_xattr_invalidate(const struct lu_fid *fid, enum cxl_xattr_kind kind)
{
    struct cxl_xattr_array *arr;
	struct cxl_xattr_entry *e;
	int srcu_idx;

	u32 idx;
	int rc;

	// u32 i;
	// u64 scanned = 0;
	// u64 t0, t1;

    if (!fid || kind >= CXL_XATTR_MAX || cxl_xattr_fid_is_zero(fid)) {
        return; // basic argument checks
    }

    cxl_xattr_perf_inc(&cxl_xattr_perf_invalidate_calls);
	cxl_xattr_perf_inc(&cxl_xattr_perf_invalidate_by_kind[kind]);
	
	srcu_idx = srcu_read_lock(&cxl_xattr_array_srcu);

    arr = cxl_xattr_array_current(); // get current array pointer
    if (!arr) {
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
        return;
    }
	
    if (!cxl_xattr_array_layout_ok(arr)) {
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
        return; // cache disabled or malformed, fallback to backend
    }

	idx = cxl_xattr_slot_index(fid, kind, arr->cxc_array_capacity);
	e = cxl_xattr_array_slot(arr, idx);

	rc = cxl_xattr_write_lock(arr, idx);
   	if (rc) {
		cxl_xattr_perf_inc(&cxl_xattr_perf_invalidate_lock_fail);
		srcu_read_unlock(&cxl_xattr_array_srcu, srcu_idx);
		return;
	}
	
	cxl_xattr_clflush_read(e, CACHELINE_BYTES); // refresh metadata under lock
	
	/* Only invalidate if this slot really holds our (fid, kind).
    * A different FID hashing here means our entry was already
    * evicted -- nothing to do. */
   if (e->cxe_valid == 1 && e->cxe_kind  == (u32)kind && cxl_xattr_fid_equals(&e->cxe_fid, fid)) {
	u32 ver = e->cxe_version & ~1u;

	cxl_xattr_perf_inc(&cxl_xattr_perf_invalidate_found);
	/*
	 * [lockfree-single] Bump the seqcount across the clear so a lock-free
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

    // for (i = 0; i < arr->cxc_array_capacity; i++) {
    //     struct cxl_xattr_entry *e = cxl_xattr_array_slot(arr, i);
    //     int lrc;

    //     scanned++;

    //     t0 = cxl_xattr_perf_ts();
    //     lrc = cxl_xattr_write_lock(arr, i);
    //     t1 = cxl_xattr_perf_ts();
    //     cxl_xattr_perf_acc_ns(&cxl_xattr_perf_write_lock_wait_ns, t0, t1);
    //     if (lrc != 0) {
	// 		pr_warn_ratelimited("[CXL_XATTR_ARRAY]: invalidate lock timeout for index %u\n",
	// 				    i);
	// 		continue;
	// 	}
    //     t0 = cxl_xattr_perf_ts();
    //     cxl_xattr_clflush_read(e, CACHELINE_BYTES);
    //     t1 = cxl_xattr_perf_ts();
    //     cxl_xattr_perf_acc_ns(&cxl_xattr_perf_flush_read_ns, t0, t1);

    //     if (e->cxe_valid == 1 &&
	// 	e->cxe_kind == (u32)kind &&
	// 	cxl_xattr_fid_equals(&e->cxe_fid, fid)) {
	// 		/* Composite-key match. Invalidate; cxe_len
	// 		 * cleared for tidiness only — cxe_valid = 0 is
	// 		 * authoritative under this design. */
	// 		e->cxe_valid = 0;
	// 		e->cxe_len   = 0;
	// 		t0 = cxl_xattr_perf_ts();
	// 		cxl_xattr_clflush_invalidate(e, CACHELINE_BYTES);
	// 		t1 = cxl_xattr_perf_ts();
	// 		cxl_xattr_perf_acc_ns(&cxl_xattr_perf_flush_write_ns, t0, t1);
	// 		cxl_xattr_write_unlock(arr, i);
	// 		atomic64_add(scanned, &cxl_xattr_perf_invalidate_slots_scanned);
	// 		atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
	// 		cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
	// 		return;
	// 	}
    //     cxl_xattr_write_unlock(arr, i); // release write lock
    // }
    // atomic64_add(scanned, &cxl_xattr_perf_invalidate_slots_scanned);
    // atomic64_add(scanned, &cxl_xattr_perf_slots_scanned_total);
    // cxl_xattr_perf_update_max(&cxl_xattr_perf_max_slots_scanned, scanned);
}
EXPORT_SYMBOL(cxl_xattr_invalidate);


 /* -----------------------------------------------------------------------
 *  Per-entry TraCT read/write lock helpers
 *
 *  Design summary (matches Dr. Ren's read/write requirement):
 *      reader + reader -> allowed (multiple readers may be granted)
 *      reader + writer -> blocked
 *      writer + reader -> blocked
 *      writer + writer -> blocked (only one writer granted at a time)
 *
 *  Lock identity is derived purely from the slot index. NO Linux
 *  rwlock_t / spinlock_t / mutex is stored inside cxl_xattr_entry,
 *  and no runtime kernel lock object lives in CXL shared memory.
 *
 *      group_idx = index / 512        - which tract_lock_group
 *      word_idx  = (index % 512) / 64 - which 64-bit word within node
 *      bit_idx   = (index % 512) % 64 - which bit within that word
 *
 *  State lives in the existing tract_lock_group bitmaps:
 *      read_req[node][word]      / read_granted[node][word]
 *      write_req[node][word]     / write_granted[node][word]
 *      alloc[word]               (slot allocation, untouched here)
 *
 *  Non-coherent CXL discipline:
 *      - Before reading a remote node's req/granted word, the local
 *        cacheline is invalidated via cxl_xattr_clflush_read().
 *      - After writing this node's req/granted word, the cacheline is
 *        flushed via cxl_xattr_clflush_write() (clflush + sfence).
 *      - Each per-node bitmap is __aligned(64) so distinct nodes occupy
 *        distinct cachelines (CICL: independent contexts, distinct lines).
 *
 *  [FAIRNESS]: writer selection currently uses the lowest node id
 *  among nodes with write_req set for this bit. This is correct for
 *  CXL_MAX_NODES = 2 but biases toward node 0. A future patch should
 *  use cxc_epoch (already present in struct cxl_xattr_array) for
 *  round-robin fairness across nodes, matching the lock-manager scheme
 *  described in the file header.
 * --------------------------------------------------------------------- */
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

 * This parameter is intended to be set ONCE at module (like what we have already)
 * load (or before any lock activity) and left unchanged. Each helper
 * resolves the node id independently; if an operator changes the value
 * between an acquire and the matching release, the release will clear
 * bits in the wrong per-node row. Quiesce all in-flight CXL xattr
 * operations before retuning this parameter.
 */

unsigned int cxl_xattr_node_id;	/* also read by fid_cxl_alloc.c */
module_param(cxl_xattr_node_id, uint, 0644);
MODULE_PARM_DESC(cxl_xattr_node_id,
		 "[CXL_XATTR_ARRAY] Local CXL node id used to index per-node TraCT lock bitmaps "
		 "(0 <= id < CXL_MAX_NODES)");

/* Bounded retry budget. CXL TraCT locks must NEVER spin forever!
 * a stuck remote node would otherwise wedge the local MDT. 
*/
// #define CXL_XATTR_LOCK_MAX_RETRIES  10000U //
// #define CXL_XATTR_LOCKS_PER_GROUP 512U // /* Each tract_lock_group manages 512 logical locks, matching the hardware cacheline geometry for optimal space efficiency. */
#define CXL_XATTR_LOCK_MAX_RETRIES 256U

// HELPERS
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
	// scan starts here
	for (i = 0; i < CXL_MAX_NODES; i++) {
		unsigned int n = (start + i) % CXL_MAX_NODES;

		cxl_xattr_clflush_read(&g->write_req[n][word_idx],
				       sizeof(g->write_req[n][word_idx]));
		if (g->write_req[n][word_idx] & bit)
			return n;
	}
	return CXL_MAX_NODES;
}

// now, we need some code for index and node validation - no time for errors

/*
    * cxl_xattr_any_reader_granted - check if any node has been granted a read lock for a given lock bit
        * Returns true if at least one node has been granted a read lock for this bit, false otherwise.
        * This is used by writers to determine if they can acquire the write lock (which requires exclusive access).
    * Why passing tract_lock_group, word_idx, and bit?
        * The lock bit is identified by the group index, word index, and bit mask. 
        * The function needs to check the read_granted bitmaps for all nodes at the specified word index and bit to see if any node has been granted a read lock for this particular logical lock.
    * Why is this useful?
        * Writers need to check if any readers currently hold the lock before they can acquire the write lock. If any reader is granted, the writer must wait until all readers have released their locks (i.e., no read_granted bits are set for this bit) before it can safely acquire the write lock.
*/
static bool cxl_xattr_any_reader_granted(struct tract_lock_group *g, u32 word_idx, u64 bit)
{
    u32 n; // Check if any node has been granted a read lock for this bit

    for (n = 0; n < CXL_MAX_NODES; n++) {
        cxl_xattr_clflush_read(&g->read_granted[n][word_idx], sizeof(g->read_granted[n][word_idx]));
        if (g->read_granted[n][word_idx] & bit) {
            return true; // At least one node has a read lock granted for this bit
        }
    } return false; // No read locks are currently granted for this bit
}

static bool cxl_xattr_any_writer_granted(struct tract_lock_group *g, u32 word_idx, u64 bit)
{
    u32 n; // Check if any node has been granted a write lock for this bit

    for (n = 0; n < CXL_MAX_NODES; n++) {
        cxl_xattr_clflush_read(&g->write_granted[n][word_idx], sizeof(g->write_granted[n][word_idx]));
        if (g->write_granted[n][word_idx] & bit) {
            return true; // At least one node has a write lock granted for this bit
        }
    } return false; // No write locks are currently granted for this bit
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
    u32 n; // node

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

// LOCK LOGIC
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
    // check if the lock context is valid before proceeding with lock acquisition
    if (!cxl_xattr_lock_ctx_valid(array, index, group_idx)) {
        return -EINVAL; // Invalid context, do not attempt to acquire lock
    }
    
    g = &array->cxc_lock_groups[group_idx];

    /* Step 1: Request the read lock by setting the read_req bit for this node */
    g->read_req[me][word_idx] |= bit;
    cxl_xattr_clflush_write(&g->read_req[me][word_idx], sizeof(g->read_req[me][word_idx])); // Ensure visibility of the request to other nodes

    /* Step 2: Wait until the lock manager grants the read lock by setting the read_granted bit for this node */
    for (retries = 0; retries < CXL_XATTR_LOCK_MAX_RETRIES; retries++) {
        if (cxl_xattr_any_writer_granted(g, word_idx, bit) || cxl_xattr_any_writer_requested(g, word_idx, bit))
        {
            cpu_relax(); // Writers are active or pending, so we must wait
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
            return 0; // Read lock successfully acquired
        }

         /* Writer in flight. Undo and retry. */
        g->read_granted[me][word_idx] &= ~bit;
        cxl_xattr_clflush_write(&g->read_granted[me][word_idx],
                    sizeof(g->read_granted[me][word_idx]));
        
        cpu_relax(); // Wait a bit before retrying
		continue;
    }

    // If this timeouts, it means we were unable to acquire the read lock within the retry limit, likely due to a stuck writer on another node. Log an error message for visibility.
    // and move to avoid spining --> soft lockup prevention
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
        return; // this is better
    
    g = &arr->cxc_lock_groups[group_idx];
    
    // Now, read granted bits to ensure we only clear if we actually hold the lock
    g->read_granted[me][word_idx] &= ~bit;
	cxl_xattr_clflush_write(&g->read_granted[me][word_idx],
				sizeof(g->read_granted[me][word_idx]));
    
    g->read_req[me][word_idx] &= ~bit; // Clear the request bit to indicate we no longer want the lock
	cxl_xattr_clflush_write(&g->read_req[me][word_idx],
				sizeof(g->read_req[me][word_idx])); // flush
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

	// check
	cxl_xattr_lock_decode(index, &group_idx, &word_idx, &bit);
	if (!cxl_xattr_lock_ctx_valid(arr, index, group_idx))
		return -EINVAL;

	// get the lock group for this index
	g = &arr->cxc_lock_groups[group_idx];

	/* 1. Publish our write request. */
	g->write_req[me][word_idx] |= bit;
	cxl_xattr_clflush_write(&g->write_req[me][word_idx],
				sizeof(g->write_req[me][word_idx]));

	/* 2. Wait for the lock manager to grant our write request. */
	for (retries = 0; retries < CXL_XATTR_LOCK_MAX_RETRIES; retries++) {
		unsigned int selected_node;

		/* 2a. Among all writers requesting this bit, only the
		 *     deterministic winner (lowest node id) may proceed.
		 *     This guarantees that two writers cannot self-grant
		 *     concurrently (TraCT XW invariant)
		 */
		// selected_node = cxl_xattr_lowest_writer_requester(g, word_idx, bit);
		// [DONE] : should we use here READ_ONCE? we earlier deleted it for P0-P1
		// ANS: Here is ok. 
		// TODO: Should we cxl_xattr_clflush_read(&arr->cxc_epoch, sizeof(arr->cxc_epoch)); before selected_node?
		selected_node = cxl_xattr_winner(g, word_idx, bit, READ_ONCE(arr->cxc_epoch));
		// here READ_ONCE is a __u64 in struct cxl_xattr_array
		// Is it usage here right or wrong? 
		// READ_ONCE only forces a single load from L1; 
		// it does NOT invalidate the local cacheline. 
		// On non-coherent CXL the value can be arbitrarily stale. 
		// Must be preceded by cxl_xattr_clflush_read(&arr->cxc_epoch, sizeof(arr->cxc_epoch)) (or drop to DRAM and stop pretending it's shared).
		// since READ_ONCE on arr->cxc_epoch is not sufficient for cross-node visibility
		// For the current "fairness" policy with no flush+fence on cxc_epoch, the load can be a plain read; READ_ONCE adds nothing safety-wise here. 
		// The real question this should ask is "does this need a clflush_read?", 
		// and the answer is "yes if you want the rotation to actually rotate across nodes."
		//  Not safe to leave silently. Either:
		// a. Drop both READ_ONCE/WRITE_ONCE and explicitly comment "fairness hint, intentionally DRAM-local view," OR
		// b. Add the proper cxl_xattr_clflush_read(&arr->cxc_epoch, sizeof(...)) before the load and cxl_xattr_clflush_write(&arr->cxc_epoch, sizeof(...)) after the store (line 2675), 
		// AND fix Change 6's double-self-grant problem (see option 1 in Change 6 above).

		if (selected_node != me) {
			/* Either someone else won, or our own request hasn't
			 * become visible to the load yet. cpu_relax and retry. */
			cpu_relax(); // mmm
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
			// And bump `arr->cxc_epoch` after each successful grant (single writer
			// per arr; ordering doesn't matter much).
			WRITE_ONCE(arr->cxc_epoch, READ_ONCE(arr->cxc_epoch) + 1);
			// TODO: Do we need a cxl_xattr_clflush_write(&arr->cxc_epoch, sizeof(arr->cxc_epoch)); after WRITE_ONCE?
			// Same here: (a) The RMW is not atomic across nodes — concurrent writers on two nodes will lose updates. 
			// (b) WRITE_ONCE without a following cxl_xattr_clflush_write(&arr->cxc_epoch, sizeof(arr->cxc_epoch)) 
			// plus sfence means the new value never becomes visible to the other node. 
			// As-is, each node mostly observes only its own increments → round-robin degenerates into "always start at my own bias". 
			// Either accept this as documented hint-only behavior and add a comment that says exactly that, or add the flush+fence.
			return 0;
		}

		/* Conflict: reader/writer sneaked in after we published our
		 * grant. Undo and retry. */
		g->write_granted[me][word_idx] &= ~bit;
		cxl_xattr_clflush_write(&g->write_granted[me][word_idx],
					sizeof(g->write_granted[me][word_idx]));
		cpu_relax();
	}

	// If this timeouts, it means we were unable to acquire the write lock within the retry limit, likely due to a stuck reader/writer on another node. Log an error message for visibility.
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

    // Clear the granted bit to release the lock
    g->write_granted[me][word_idx] &= ~bit;
    cxl_xattr_clflush_write(&g->write_granted[me][word_idx],
                sizeof(g->write_granted[me][word_idx]));
    
    // C lear the request bit to indicate we no longer want the lock
    g->write_req[me][word_idx] &= ~bit;
    cxl_xattr_clflush_write(&g->write_req[me][word_idx],
                sizeof(g->write_req[me][word_idx]));
}

struct cxl_xattr_local_lock {
	spinlock_t lock; // protects the local lock
	u32 readers; // number of readers currently holding the lock
	bool writer; // whether a writer is currently holding the lock
	bool acquiring; // whether a thread is currently trying to acquire the lock
};

// this modifies the read-write lock, but intends to fix the current soft lockup bug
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
	// this one will go after cxl_xattr_array_fini, within the same wrapper
	u32 i; // iterator

	if (cxl_xattr_local_locks)
		return 0; // already initialized
	
	// this goes into ram
	cxl_xattr_local_locks = kvmalloc_array(CXL_XATTR_LOCAL_LOCK_STRIPES, sizeof(*cxl_xattr_local_locks), GFP_KERNEL);
	
	if (!cxl_xattr_local_locks) {
		pr_err("[CXL_XATTR_ARRAY]: failed to allocate %u local lock stripes\n", CXL_XATTR_LOCAL_LOCK_STRIPES);
		return -ENOMEM;
	}

	for (i = 0; i < CXL_XATTR_LOCAL_LOCK_STRIPES; i++) {
		spin_lock_init(&cxl_xattr_local_locks[i].lock); // initialize the spinlock
		// init dram lock state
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

	// now, we have a local lock, so we can try to acquire it first before going to the global lock
	for (retries = 0; retries < CXL_XATTR_LOCK_MAX_RETRIES; retries++) {
		spin_lock(&l->lock); // acquire the local lock to check the state
		if (!l->writer && !l->acquiring) {
			if (l->readers > 0) {
				// if there are already readers, we can just join them without touching the global lock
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
		// if we had to wait, count it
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
	} // if no local lock, just go to global unlock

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
		// atomic counter but will not live in cxl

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
   * hash_64(mix, 64) returns mix * GOLDEN_RATIO_64 with no shift, 
   * then & (capacity - 1) keeps the low 20 bits of that product.
   * The low bits of a multiplication depend only on the low bits of the input. 
   * puts f_oid (the field that changes from file to file) into the high bits (32–63)
   * So f_oid never reaches the low 20 bits
   * the slot index ignores f_oid; thousands of files with the same f_seq collide on the same slot
   * overwrite each other; 76% miss.
   */
   // return hash_64(mix, 64) & (capacity - 1);
   return hash_64(mix, ilog2(capacity));
   // Why? This takes the high 20 bits of mix * GOLDEN_RATIO_64 instead of the low 20. 
   // High bits depend on the whole input, including the bits 32–63 where f_oid lives
   // so now f_oid actually affects the slot. (capacity is 1<<20, so ilog2(capacity) = 20. 
   // ilog2 is already available in the kernel via <linux/log2.h>.)

}

// **Why:** Modulo on a runtime-variable u32 is ~30 cycles. A bitwise AND
// on a power-of-two-minus-one is 1 cycle. This index computation is on
// the hot path of every `get` / `populate` / `invalidate`. With direct
// indexing in place, the index computation is itself a measurable
// fraction of the per-call cost; ~30x reduction is worth a 5 % array
// size increase.

// this file includes new dr changes (P0 and P1) + debugging logs + P2