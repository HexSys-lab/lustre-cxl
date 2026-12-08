/*
 * cxl_reset.c - Inspect and reset the CXL/DAX shared memory region
 *
 * This tool maps the CXL allocator region and can:
 *   - Show the allocator header (magic, version, pool usage)
 *   - Walk and decode the persisted FLD cache and sequence-range data
 *   - Walk and decode the xattr hash table (LMA / LOV / LMV entries)  [v2]
 *   - Zero the header (or the whole 2 MB region) to force fresh init
 *
 * Use this when:
 *   - CXL data is corrupted or a structure version changed
 *   - llmount hangs due to stale CXL data
 *   - You want to verify that LMA/LOV/LMV xattrs are present in CXL
 *
 * Usage: sudo ./cxl_reset [options] [/dev/dax0.0]
 *
 * Build: gcc -o cxl_reset cxl_reset.c
 *
 * Note: DAX devices require 2MB-aligned mmap operations.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdint.h>
#include <stddef.h>

#define DEFAULT_DAX_PATH "/dev/dax0.0"
#define DAX_MAP_SIZE (2 * 1024 * 1024)  /* 2MB - DAX alignment requirement */

/* ============================================================================
 * Cache line flush operations (from cacheline.h)
 * ============================================================================ */

static inline void memory_sfence(void) {
    __asm__ __volatile__("sfence" ::: "memory");
}

static inline void flush_region_internal(void *ptr, size_t size) {
    char *p = (char *)ptr;
    const size_t cache_line_size = 64;
    for (size_t i = 0; i < size; i += cache_line_size) {
        __asm__ __volatile__("clflushopt %0" : "+m" (*(volatile char *)(p + i)));
    }
}

static inline void flush_region_and_sfence(void *ptr, size_t size) {
    flush_region_internal(ptr, size);
    memory_sfence();
}

/* ============================================================================
 * CXL allocator header structure (must match fid_cxl_alloc.h)
 *
 * Layout on 64-bit x86 (verified against kernel struct via offsetof):
 *   offset  0: magic            (8 bytes, uint64_t)
 *   offset  8: version          (4 bytes, uint32_t)
 *   offset 12: _padding         (4 bytes, uint32_t) -- explicit pad, no implicit gaps
 *   offset 16: next_free_offset (8 bytes, size_t)
 *   offset 24: free_list_head   (8 bytes, size_t)
 *   offset 32: pool_size        (8 bytes, size_t)
 *   offset 40: lock             (4 bytes, volatile int) -- allocator domain
 *   offset 44: seq_lock         (4 bytes, volatile int) -- seq/metadata domain
 *   offset 48: fld_cache_root   (8 bytes, size_t)      -- 8-byte aligned (44+4=48 ✓)
 *   offset 56: seq_ctrl_root    (8 bytes, size_t)
 *   offset 64: xattr_table_root (8 bytes, size_t)   -- added alongside cxl_xattr
 *   total: 72 bytes (no trailing padding; struct alignment = 8)
 *
 * Alignment note: `volatile int lock` at offset 40 and `volatile int seq_lock`
 * at offset 44 are adjacent 4-byte fields.  The following `size_t fld_cache_root`
 * is at offset 48 (= 44 + 4), which satisfies its 8-byte alignment requirement,
 * so the compiler inserts no implicit padding between seq_lock and fld_cache_root.
 *
 * Backward compatibility note:
 * The kernel version field (CXL_ALLOC_VERSION=1) was not bumped when
 * xattr_table_root was added, so we cannot use version to distinguish
 * old from new headers.  Instead, we guard access by checking that the
 * mapped region is large enough to hold the full struct AND that the
 * value at offset 64 points to a region with the correct CXL_XATTR_TABLE_MAGIC.
 * A value of 0 means "not yet initialized" (safe to skip).
 * A value pointing outside the pool or to a region with wrong magic is treated
 * as absent (the inspect_xattr_table() magic check handles this).
 * ============================================================================ */

/* Minimum mapped size needed to safely read xattr_table_root at offset 64 */
#define CXL_HEADER_MIN_SIZE_V2  72   /* sizeof(cxl_alloc_header) including xattr_table_root */

#define CXL_ALLOC_MAGIC 0xC71F1DA110CULL
#define CXL_ALLOC_VERSION 1

struct cxl_alloc_header {
    uint64_t magic;
    uint32_t version;
    uint32_t _padding;
    size_t next_free_offset;
    size_t free_list_head;
    size_t pool_size;
    volatile int lock;      /* allocator domain */
    volatile int seq_lock;  /* seq/metadata domain */
    size_t fld_cache_root;
    size_t seq_ctrl_root;
    size_t xattr_table_root; /* v2: offset to cxl_xattr_table */
};

/* ============================================================================
 * Lustre FLD cache and sequence range structures
 *
 * These mirror the kernel-side structs for inspection of CXL-persisted data.
 * Sizes verified against kernel: sizeof(fld_cache_entry)=40, sizeof(lu_seq_range)=24.
 * ============================================================================ */

/* ============================================================================
 * CXL xattr table and entry structures (must match cxl_xattr.h)
 *
 * struct cxl_xattr_table layout (__packed):
 *   offset  0: cxt_magic        (4 bytes, uint32_t)
 *   offset  4: cxt_version      (4 bytes, uint32_t)
 *   offset  8: cxt_entry_count  (4 bytes, uint32_t)
 *   offset 12: cxt_reserved     (4 bytes, volatile int; was cxt_lock)
 *   offset 16: cxt_buckets[]    (8192 bytes, 1024 × size_t)
 *
 * struct cxl_xattr_entry layout (__packed, 64-bit):
 *   offset  0: cxe_magic          (4 bytes, uint32_t)
 *   offset  4: cxe_kind           (4 bytes, uint32_t)
 *   offset  8: cxe_fid.f_seq      (8 bytes, uint64_t)
 *   offset 16: cxe_fid.f_oid      (4 bytes, uint32_t)
 *   offset 20: cxe_fid.f_ver      (4 bytes, uint32_t)
 *   offset 24: cxe_flags          (4 bytes, uint32_t)
 *   offset 28: cxe_payload_offset (8 bytes, size_t)
 *   offset 36: cxe_payload_len    (4 bytes, uint32_t)
 *   offset 40: cxe_payload_cap    (4 bytes, uint32_t)
 *   offset 44: cxe_version        (8 bytes, uint64_t)
 *   offset 52: cxe_generation     (4 bytes, uint32_t)
 *   offset 56: cxe_pad            (4 bytes, uint32_t)
 *   offset 60: cxe_hash_next      (8 bytes, size_t)
 *   total: 68 bytes
 * ============================================================================ */

/* xattr table magic/version */
#define CXL_XATTR_TABLE_MAGIC   0xCE7A7AB1U
#define CXL_XATTR_TABLE_VERSION 1

/* xattr entry magic */
#define CXL_XATTR_ENTRY_MAGIC   0xCE7A117EU

/* Hash table: 1024 buckets */
#define CXL_XATTR_HASH_SIZE     1024

/* Entry flags (CXL_XATTR_FL_*) -- must match cxl_xattr.h */
#define CXL_XATTR_FL_VALID        (1U << 0)
#define CXL_XATTR_FL_DIRTY        (1U << 1)
#define CXL_XATTR_FL_UPDATING     (1U << 2)
#define CXL_XATTR_FL_DELETED      (1U << 3)
/*
 * CXL_XATTR_FL_POOL_PAYLOAD (bit 4) -- NEW with pre-allocation design.
 * Set by cxl_xattr_populate() when the payload buffer was served from
 * g_payload_pool (i.e. payload_len <= CXL_XATTR_SMALL_PAYLOAD bytes).
 * The free path checks this flag to decide whether to call
 * fid_cxl_pool_free() or fid_cxl_free() for the payload.
 * Source: cxl_xattr.h, CXL_XATTR_FL_POOL_PAYLOAD definition.
 */
#define CXL_XATTR_FL_POOL_PAYLOAD (1U << 4)

/*
 * Small-payload pool slot size: payloads at or below this size are served
 * from g_payload_pool (pre-allocated fixed slots) in cxl_xattr_populate().
 * Source: cxl_xattr.h, CXL_XATTR_SMALL_PAYLOAD definition.
 */
#define CXL_XATTR_SMALL_PAYLOAD   256

/* Xattr kind values (enum cxl_xattr_kind) */
#define CXL_XATTR_LMA           0
#define CXL_XATTR_LOV           1
#define CXL_XATTR_LMV           2
#define CXL_XATTR_MAX           3

static const char * const xattr_kind_name[CXL_XATTR_MAX] = {
    "LMA (trusted.lma)",
    "LOV (trusted.lov)",
    "LMV (trusted.lmv)",
};

/* cxl_xattr_table field offsets (__packed, from cxl_xattr.h):
 *   offset  0: cxt_magic        (4 bytes)
 *   offset  4: cxt_version      (4 bytes)
 *   offset  8: cxt_entry_count  (4 bytes)
 *   offset 12: cxt_reserved     (4 bytes) -- was cxt_lock; now unused
 *   offset 16: cxt_buckets[]    (1024 × 8 = 8192 bytes)
 * Total: 8208 bytes */
#define XATTR_TABLE_OFF_MAGIC        0
#define XATTR_TABLE_OFF_VERSION      4
#define XATTR_TABLE_OFF_ENTRY_COUNT  8
#define XATTR_TABLE_OFF_RESERVED     12  /* formerly cxt_lock; NOT a lock */
#define XATTR_TABLE_OFF_BUCKETS      16  /* start of size_t[1024] array */
#define XATTR_TABLE_SIZE             8208 /* 16 + 1024*8 */

/*
 * cxl_xattr_entry field offsets (__packed, from cxl_xattr.h):
 *   offset  0: cxe_magic          (4 bytes, uint32_t)
 *   offset  4: cxe_kind           (4 bytes, uint32_t)
 *   offset  8: cxe_fid.f_seq      (8 bytes, uint64_t)
 *   offset 16: cxe_fid.f_oid      (4 bytes, uint32_t)
 *   offset 20: cxe_fid.f_ver      (4 bytes, uint32_t)
 *   offset 24: cxe_flags          (4 bytes, uint32_t)  -- CXL_XATTR_FL_*
 *   offset 28: cxe_payload_offset (8 bytes, size_t)
 *   offset 36: cxe_payload_len    (4 bytes, uint32_t)
 *   offset 40: cxe_payload_cap    (4 bytes, uint32_t)
 *   offset 44: cxe_version        (8 bytes, uint64_t)  -- seqcount even=stable
 *   offset 52: cxe_generation     (4 bytes, uint32_t)
 *   offset 56: cxe_pad            (4 bytes, uint32_t)
 *   offset 60: cxe_hash_next      (8 bytes, size_t)    -- CXL offset, 0=end
 *   total: 68 bytes
 *
 * NOTE: cxl_xattr.h carries an erroneous "76 bytes packed" comment in the
 * struct definition block.  The correct size is 68 bytes as computed from
 * the field layout above (lu_fid = 8+4+4 = 16 bytes, not 24).  This is a
 * known kernel-side documentation bug in cxl_xattr.h and should be fixed
 * there as well. */
#define XATTR_ENTRY_OFF_MAGIC          0
#define XATTR_ENTRY_OFF_KIND           4
#define XATTR_ENTRY_OFF_FID_SEQ        8
#define XATTR_ENTRY_OFF_FID_OID       16
#define XATTR_ENTRY_OFF_FID_VER       20
#define XATTR_ENTRY_OFF_FLAGS         24
#define XATTR_ENTRY_OFF_PAYLOAD_OFF   28
#define XATTR_ENTRY_OFF_PAYLOAD_LEN   36
#define XATTR_ENTRY_OFF_PAYLOAD_CAP   40
#define XATTR_ENTRY_OFF_VERSION       44
#define XATTR_ENTRY_OFF_GENERATION    52
#define XATTR_ENTRY_OFF_HASH_NEXT     60
#define XATTR_ENTRY_SIZE              68  /* sizeof(struct cxl_xattr_entry) */

/*
 * Pre-allocation pool constants (from cxl_xattr.c and fld_cache.c).
 * These are fixed at kernel compile time; update if the kernel constants
 * change.  There is no automatic version-sync mechanism between this tool
 * and the running kernel.  If you suspect the constants are stale, verify
 * against the kernel sources:
 *   CXL_XATTR_ENTRY_POOL_CAP   in lustre/obdclass/cxl_xattr.c
 *   CXL_XATTR_PAYLOAD_POOL_CAP in lustre/obdclass/cxl_xattr.c
 *   CXL_XATTR_SMALL_PAYLOAD    in lustre/include/cxl_xattr.h
 *   FLD_ENTRY_POOL_CAP         in lustre/fld/fld_cache.c
 * A strong signal that the constants are correct: after a fresh mount with
 * no user I/O, next_free_offset should be close to CXL_POOL_FOOTPRINT_ESTIMATE.
 * A large deviation indicates that the constants here are out of sync.
 *
 * At mount time, cxl_xattr_table_init() pre-allocates:
 *   g_entry_pool:   CXL_XATTR_ENTRY_POOL_CAP × XATTR_ENTRY_SIZE = 69,632 bytes
 *   g_payload_pool: CXL_XATTR_PAYLOAD_POOL_CAP × CXL_XATTR_SMALL_PAYLOAD = 131,072 bytes
 *   cxl_xattr_table: XATTR_TABLE_SIZE = 8,208 bytes
 * And fld_cache_init() pre-allocates:
 *   g_fld_entry_pool: FLD_ENTRY_POOL_CAP × FLD_ENTRY_SIZE = 20,480 bytes
 *
 * These pool objects ARE in the CXL arena (allocated via fid_cxl_alloc) but
 * are NOT linked into any hash chain or sorted list until actually used.
 * The pool management state (stack/top/cap) lives in kernel DRAM and is not
 * visible in the DAX-mapped CXL region.
 *
 * Expected minimum next_free_offset after a fresh mount (before any user I/O):
 *   sizeof(cxl_alloc_header) = 72 bytes
 *   + g_entry_pool objects   = 69,632 bytes
 *   + g_payload_pool objects = 131,072 bytes
 *   + cxl_xattr_table        = 8,208 bytes
 *   + g_fld_entry_pool objs  = 20,480 bytes
 *   + fld_cache struct (variable, ~256 bytes)
 *   + lu_seq_range (24 bytes)
 *   ≈ 229,744 bytes (~224 KB)
 * A next_free_offset near 224KB on a freshly mounted system is expected and
 * normal; it does NOT mean 224KB of live xattr/FLD data was written.
 */
#define CXL_XATTR_ENTRY_POOL_CAP    1024  /* g_entry_pool: xattr entry structs */
#define CXL_XATTR_PAYLOAD_POOL_CAP   512  /* g_payload_pool: small payload slots */
#define FLD_ENTRY_POOL_CAP           512  /* g_fld_entry_pool: FLD entry structs */
#define CXL_POOL_FOOTPRINT_ESTIMATE  229744 /* bytes: mount-time pool allocation */

/*
 * Per-bucket chain length limit for loop detection during xattr table walk.
 * Real chains rarely exceed a few entries; a limit of 4096 stops infinite
 * loops caused by corrupt cxe_hash_next cycles without being too aggressive.
 */
#define XATTR_CHAIN_LOOP_LIMIT       4096

/* Maximum entries to display per table walk (loop guard) */
#define XATTR_MAX_DISPLAY_ENTRIES 512

/* Minimum payload size to attempt decode (to guard against zero-length) */
#define LMA_MIN_PAYLOAD 24   /* lma_compat(4)+lma_incompat(4)+lu_fid(16) */
#define LOV_MIN_PAYLOAD 32   /* through lmm_layout_gen */
#define LMV_MIN_PAYLOAD 16   /* through lum_hash_type */

/* LOV magic numbers (from lustre_user.h) */
#define LOV_USER_MAGIC_V1    0x0BD10BD0U
#define LOV_USER_MAGIC_V3    0x0BD30BD0U
#define LOV_USER_MAGIC_COMP  0x0BD60BD0U

/* LMV magic numbers */
#define LMV_MAGIC_V1         0x0CD20CD0U
#define LMV_USER_MAGIC       0x0CD30CD0U
#define LMV_MAGIC_STRIPE     0x0CD40CD0U

/* Magic/version constants from fld_internal.h */
#define FLD_CACHE_MAGIC   0x464c4443414348ULL  /* "FLDCACH" */
#define FLD_CACHE_VERSION 2

/*
 * Known byte offsets within struct fld_cache (kernel layout, 64-bit x86):
 *   offset  0: fci_magic         (8 bytes, uint64_t)
 *   offset  8: fci_version       (4 bytes, uint32_t)
 *   offset 12: fci_pad           (4 bytes, uint32_t)
 *   offset 16: fci_entries_head  (8 bytes, size_t) -- sorted list head or 0
 *   offset 24: fci_entries_tail  (8 bytes, size_t) -- sorted list tail or 0
 *   offset 32: fci_lru_head      (8 bytes, size_t) -- LRU list head or 0
 *   offset 40: fci_lru_tail      (8 bytes, size_t) -- LRU list tail or 0
 *   [rwlock_t and other runtime fields follow; not needed here]
 * Source: lustre/fld/fld_internal.h struct fld_cache.
 */
#define FLD_CACHE_OFF_MAGIC          0
#define FLD_CACHE_OFF_VERSION        8
#define FLD_CACHE_OFF_ENTRIES_HEAD   16
#define FLD_CACHE_OFF_ENTRIES_TAIL   24
#define FLD_CACHE_OFF_LRU_HEAD       32
#define FLD_CACHE_OFF_LRU_TAIL       40
#define FLD_CACHE_READABLE_SIZE      48  /* bytes needed to read all above */

/* Max FLD entries to display (guards against corrupt linked list loops;
 * the server FLD cache is limited to FLD_SERVER_CACHE_SIZE / sizeof(entry),
 * currently ~104,000 entries, but 64 is enough for any realistic display) */
#define FLD_CACHE_MAX_DISPLAY 64

/*
 * struct fld_cache_entry (40 bytes = 5 × size_t):
 *   offset  0: fce_next     (8 bytes) -- CXL offset of next entry, 0 = end
 *   offset  8: fce_prev     (8 bytes) -- CXL offset of prev entry, 0 = head
 *   offset 16: fce_lru_next (8 bytes) -- CXL offset in LRU list
 *   offset 24: fce_lru_prev (8 bytes) -- CXL offset in LRU list
 *   offset 32: fce_data     (8 bytes) -- CXL OFFSET of lu_seq_range (not ptr)
 * Source: lustre/fld/fld_internal.h struct fld_cache_entry.
 */
#define FLD_ENTRY_OFF_NEXT      0
#define FLD_ENTRY_OFF_PREV      8
#define FLD_ENTRY_OFF_LRU_NEXT  16
#define FLD_ENTRY_OFF_LRU_PREV  24
#define FLD_ENTRY_OFF_DATA      32
#define FLD_ENTRY_SIZE          40

/*
 * struct lu_seq_range (24 bytes):
 *   offset  0: lsr_start  (8 bytes, uint64_t)
 *   offset  8: lsr_end    (8 bytes, uint64_t)
 *   offset 16: lsr_index  (4 bytes, uint32_t)
 *   offset 20: lsr_flags  (4 bytes, uint32_t)
 */
#define SEQ_RANGE_SIZE 24

/* LU_SEQ_RANGE flag values (from seq_range.h) */
#define LU_SEQ_RANGE_MDT  0x0
#define LU_SEQ_RANGE_OST  0x1
#define LU_SEQ_RANGE_ANY  0x3

/* Safe read helpers: avoid strict-aliasing by using memcpy */
static inline uint64_t read_u64(const void *base, size_t off)
{
    uint64_t v;
    memcpy(&v, (const char *)base + off, sizeof(v));
    return v;
}

static inline uint32_t read_u32(const void *base, size_t off)
{
    uint32_t v;
    memcpy(&v, (const char *)base + off, sizeof(v));
    return v;
}

/* ============================================================================
 * Helper functions
 * ============================================================================ */

/*
 * inspect_seq_range - display contents of a lu_seq_range at a CXL offset.
 * @base:        start of the CXL mmap region
 * @pool_size:   total size of the CXL pool (for bounds checking)
 * @offset:      CXL offset of the lu_seq_range structure
 * @indent:      indentation string for output
 */
static void inspect_seq_range(const void *base, size_t pool_size,
                               size_t offset, const char *indent)
{
    uint64_t lsr_start, lsr_end;
    uint32_t lsr_index, lsr_flags;
    const char *type_str;

    if (offset == 0 || pool_size < SEQ_RANGE_SIZE ||
        offset > pool_size - SEQ_RANGE_SIZE) {
        printf("%s(invalid offset %zu)\n", indent, offset);
        return;
    }

    lsr_start = read_u64(base, offset);
    lsr_end   = read_u64(base, offset + 8);
    lsr_index = read_u32(base, offset + 16);
    lsr_flags = read_u32(base, offset + 20);

    switch (lsr_flags & LU_SEQ_RANGE_ANY) {
    case LU_SEQ_RANGE_MDT: type_str = "mdt"; break;
    case LU_SEQ_RANGE_OST: type_str = "ost"; break;
    case LU_SEQ_RANGE_ANY: type_str = "any"; break;
    default:               type_str = "???"; break;
    }

    printf("%s[0x%016llx-0x%016llx]:%u:%s\n", indent,
           (unsigned long long)lsr_start,
           (unsigned long long)lsr_end,
           lsr_index, type_str);
}

/* ============================================================================
 * Payload content decoders for LMA / LOV / LMV xattrs
 * ============================================================================ */

/*
 * decode_lma_payload - print a human-readable summary of a lustre_mdt_attrs
 * payload stored in the CXL arena.
 *
 * Layout of lustre_mdt_attrs (24 bytes):
 *   offset  0: lma_compat   (4 bytes, uint32_t) -- compat feature bits
 *   offset  4: lma_incompat (4 bytes, uint32_t) -- incompat feature bits
 *   offset  8: lma_self_fid.f_seq (8 bytes, uint64_t)
 *   offset 16: lma_self_fid.f_oid (4 bytes, uint32_t)
 *   offset 20: lma_self_fid.f_ver (4 bytes, uint32_t)
 */
static void decode_lma_payload(const void *base, size_t pool_size,
                                size_t payload_off, uint32_t payload_len,
                                const char *indent)
{
    uint32_t lma_compat, lma_incompat;
    uint64_t fid_seq;
    uint32_t fid_oid, fid_ver;

    if (payload_len < LMA_MIN_PAYLOAD ||
        payload_off == 0 ||
        pool_size < LMA_MIN_PAYLOAD ||
        payload_off > pool_size - LMA_MIN_PAYLOAD) {
        printf("%s  (LMA payload too small or out of bounds: len=%u off=0x%zx)\n",
               indent, payload_len, payload_off);
        return;
    }

    lma_compat   = read_u32(base, payload_off);
    lma_incompat = read_u32(base, payload_off + 4);
    fid_seq      = read_u64(base, payload_off + 8);
    fid_oid      = read_u32(base, payload_off + 16);
    fid_ver      = read_u32(base, payload_off + 20);

    printf("%s  lma_compat=0x%08x  lma_incompat=0x%08x\n",
           indent, lma_compat, lma_incompat);
    printf("%s  lma_self_fid=[0x%llx:0x%x:0x%x]\n", indent,
           (unsigned long long)fid_seq, fid_oid, fid_ver);
}

/*
 * decode_lov_payload - print a human-readable summary of the lov_user_md
 * header stored in the CXL arena.
 *
 * lov_user_md_v1 / v3 layout (first 32 bytes, fields of interest):
 *   offset  0: lmm_magic        (4 bytes, uint32_t)
 *   offset  4: lmm_pattern      (4 bytes, uint32_t)
 *   offset  8: lmm_oi           (16 bytes, struct ost_id = two uint64_t)
 *   offset 24: lmm_stripe_size  (4 bytes, uint32_t)
 *   offset 28: lmm_stripe_count (2 bytes, uint16_t)
 *   offset 30: lmm_layout_gen   (2 bytes, uint16_t)
 */
static void decode_lov_payload(const void *base, size_t pool_size,
                                size_t payload_off, uint32_t payload_len,
                                const char *indent)
{
    uint32_t lmm_magic, lmm_pattern, lmm_stripe_size;
    uint16_t lmm_stripe_count, lmm_layout_gen;
    const char *magic_str;

    if (payload_len < LOV_MIN_PAYLOAD ||
        payload_off == 0 ||
        pool_size < LOV_MIN_PAYLOAD ||
        payload_off > pool_size - LOV_MIN_PAYLOAD) {
        printf("%s  (LOV payload too small or out of bounds: len=%u off=0x%zx)\n",
               indent, payload_len, payload_off);
        return;
    }

    lmm_magic        = read_u32(base, payload_off);
    lmm_pattern      = read_u32(base, payload_off + 4);
    /* skip ost_id (16 bytes) at offset 8 */
    lmm_stripe_size  = read_u32(base, payload_off + 24);

    memcpy(&lmm_stripe_count, (const char *)base + payload_off + 28,
           sizeof(lmm_stripe_count));
    memcpy(&lmm_layout_gen,   (const char *)base + payload_off + 30,
           sizeof(lmm_layout_gen));

    switch (lmm_magic) {
    case LOV_USER_MAGIC_V1:   magic_str = "LOV_V1";   break;
    case LOV_USER_MAGIC_V3:   magic_str = "LOV_V3";   break;
    case LOV_USER_MAGIC_COMP: magic_str = "LOV_COMP"; break;
    default:                  magic_str = "UNKNOWN";  break;
    }

    printf("%s  lmm_magic=0x%08x (%s)  pattern=0x%x\n",
           indent, lmm_magic, magic_str, lmm_pattern);
    printf("%s  stripe_size=%u  stripe_count=%u  layout_gen=%u\n",
           indent, lmm_stripe_size, lmm_stripe_count, lmm_layout_gen);
}

/*
 * decode_lmv_payload - print a human-readable summary of the lmv_user_md_v1
 * header stored in the CXL arena.
 *
 * lmv_user_md_v1 layout (first 16 bytes, all fields of interest):
 *   offset  0: lum_magic         (4 bytes, uint32_t)
 *   offset  4: lum_stripe_count  (4 bytes, uint32_t)
 *   offset  8: lum_stripe_offset (4 bytes, uint32_t)
 *   offset 12: lum_hash_type     (4 bytes, uint32_t)
 */
static void decode_lmv_payload(const void *base, size_t pool_size,
                                size_t payload_off, uint32_t payload_len,
                                const char *indent)
{
    uint32_t lum_magic, lum_stripe_count, lum_stripe_offset, lum_hash_type;
    const char *magic_str;

    if (payload_len < LMV_MIN_PAYLOAD ||
        payload_off == 0 ||
        pool_size < LMV_MIN_PAYLOAD ||
        payload_off > pool_size - LMV_MIN_PAYLOAD) {
        printf("%s  (LMV payload too small or out of bounds: len=%u off=0x%zx)\n",
               indent, payload_len, payload_off);
        return;
    }

    lum_magic         = read_u32(base, payload_off);
    lum_stripe_count  = read_u32(base, payload_off + 4);
    lum_stripe_offset = read_u32(base, payload_off + 8);
    lum_hash_type     = read_u32(base, payload_off + 12);

    switch (lum_magic) {
    case LMV_MAGIC_V1:    magic_str = "LMV_V1";    break;
    case LMV_USER_MAGIC:  magic_str = "LMV_USER";  break;
    case LMV_MAGIC_STRIPE: magic_str = "LMV_STRIPE"; break;
    default:              magic_str = "UNKNOWN";   break;
    }

    printf("%s  lum_magic=0x%08x (%s)  stripe_count=%u\n",
           indent, lum_magic, magic_str, lum_stripe_count);
    printf("%s  stripe_offset=%u  hash_type=%u\n",
           indent, lum_stripe_offset, lum_hash_type);
}

/* ============================================================================
 * inspect_xattr_entry - display one cxl_xattr_entry and its payload.
 * @base:        start of the CXL mmap region
 * @pool_size:   total size of the pool (for bounds checking)
 * @entry_off:   CXL offset of the cxl_xattr_entry structure
 * @idx:         display index (for the "[N]" label)
 *
 * Returns the cxe_hash_next offset (for chain walking), or 0 on error.
 * ============================================================================ */
static size_t inspect_xattr_entry(const void *base, size_t pool_size,
                                  size_t entry_off, int idx)
{
    uint32_t magic, kind, flags;
    uint32_t fid_oid, fid_ver;
    uint64_t fid_seq;
    size_t   payload_off, hash_next;
    uint32_t payload_len, payload_cap;
    uint64_t version;
    uint32_t generation;
    const char *kind_str;
    const char *flag_valid, *flag_dirty, *flag_upd, *flag_del, *flag_pool;

    if (pool_size < XATTR_ENTRY_SIZE ||
        entry_off == 0 ||
        entry_off > pool_size - XATTR_ENTRY_SIZE) {
        printf("      [%d] (entry offset 0x%zx out of pool bounds)\n",
               idx, entry_off);
        return 0;
    }

    magic = read_u32(base, entry_off + XATTR_ENTRY_OFF_MAGIC);
    if (magic != CXL_XATTR_ENTRY_MAGIC) {
        printf("      [%d] offset=0x%zx BAD MAGIC 0x%08x "
               "(expected 0x%08x)\n",
               idx, entry_off, magic, CXL_XATTR_ENTRY_MAGIC);
        return 0;
    }

    kind        = read_u32(base, entry_off + XATTR_ENTRY_OFF_KIND);
    fid_seq     = read_u64(base, entry_off + XATTR_ENTRY_OFF_FID_SEQ);
    fid_oid     = read_u32(base, entry_off + XATTR_ENTRY_OFF_FID_OID);
    fid_ver     = read_u32(base, entry_off + XATTR_ENTRY_OFF_FID_VER);
    flags       = read_u32(base, entry_off + XATTR_ENTRY_OFF_FLAGS);
    payload_off = read_u64(base, entry_off + XATTR_ENTRY_OFF_PAYLOAD_OFF);
    payload_len = read_u32(base, entry_off + XATTR_ENTRY_OFF_PAYLOAD_LEN);
    payload_cap = read_u32(base, entry_off + XATTR_ENTRY_OFF_PAYLOAD_CAP);
    version     = read_u64(base, entry_off + XATTR_ENTRY_OFF_VERSION);
    generation  = read_u32(base, entry_off + XATTR_ENTRY_OFF_GENERATION);
    hash_next   = read_u64(base, entry_off + XATTR_ENTRY_OFF_HASH_NEXT);

    kind_str   = (kind < CXL_XATTR_MAX) ? xattr_kind_name[kind] : "INVALID";
    flag_valid = (flags & CXL_XATTR_FL_VALID)        ? "VALID"         : "invalid";
    flag_dirty = (flags & CXL_XATTR_FL_DIRTY)        ? "|DIRTY"        : "";
    flag_upd   = (flags & CXL_XATTR_FL_UPDATING)     ? "|UPDATING"     : "";
    flag_del   = (flags & CXL_XATTR_FL_DELETED)      ? "|DELETED"      : "";
    flag_pool  = (flags & CXL_XATTR_FL_POOL_PAYLOAD) ? "|POOL_PAYLOAD" : "";

    printf("      [%d] offset=0x%zx  kind=%-20s  "
           "FID=[0x%llx:0x%x:0x%x]\n",
           idx, entry_off, kind_str,
           (unsigned long long)fid_seq, fid_oid, fid_ver);
    printf("           flags=0x%02x [%s%s%s%s%s]  version=%llu (%s)  "
           "generation=%u\n",
           flags, flag_valid, flag_dirty, flag_upd, flag_del, flag_pool,
           (unsigned long long)version,
           (version & 1) ? "ODD=update-in-flight" : "even=stable",
           generation);
    printf("           payload: offset=0x%zx  len=%u  cap=%u",
           payload_off, payload_len, payload_cap);

    /* Pool-payload consistency check: when POOL_PAYLOAD is set, cap must
     * equal CXL_XATTR_SMALL_PAYLOAD (the pool slot size is always fixed). */
    if ((flags & CXL_XATTR_FL_POOL_PAYLOAD) &&
        payload_cap != 0 &&
        payload_cap != CXL_XATTR_SMALL_PAYLOAD) {
        printf("  [!WARN: POOL_PAYLOAD but cap=%u != %u]",
               payload_cap, CXL_XATTR_SMALL_PAYLOAD);
    }
    /* cap should always be >= len */
    if (payload_len > payload_cap && payload_cap != 0) {
        printf("  [!WARN: payload_len > payload_cap]");
    }
    printf("\n");

    /* Corruption checks for mutable fields */
    if ((flags & CXL_XATTR_FL_VALID) && !(flags & CXL_XATTR_FL_DELETED)) {
        /* A valid, non-deleted entry must have a non-zero payload offset */
        if (payload_off == 0) {
            printf("           [!CORRUPT: VALID entry has payload_off=0]\n");
        }
        /* Payload must fit within the pool */
        if (payload_off != 0 && payload_len > 0 &&
            payload_off > pool_size - payload_len) {
            printf("           [!CORRUPT: payload offset+len 0x%zx+%u "
                   "exceeds pool size]\n", payload_off, payload_len);
        }
    }

    /* Seqcount invariant checks */
    if (version & 1) {
        if (flags & CXL_XATTR_FL_DELETED) {
            /*
             * Odd version with DELETED: post-invalidation state.
             * cxl_xattr_invalidate() sets version|=1 and DELETED in
             * the same write, leaving the entry permanently odd.  This
             * is valid; the entry is dead and will not be re-read.
             */
            printf("           (post-invalidation state: odd version + DELETED -- valid)\n");
        } else {
            /*
             * Odd version without DELETED: the kernel was in the middle of
             * a COW update (populate path bumps version to odd before the
             * payload swap) OR a crash left the entry in-flight.
             * cxl_xattr_table_init() recovery repairs such entries to even
             * + DELETED on the next mount.  Seeing this after a fresh mount
             * indicates either a benign snapshot taken during an in-progress
             * update, or an unrecovered crash entry (repair failure).
             */
            printf("           [!WARN: odd version without DELETED -- "
                   "crash residue or in-progress update]\n");
        }
    }

    /* Decode payload header if the entry is valid and not deleted */
    if ((flags & CXL_XATTR_FL_VALID) && !(flags & CXL_XATTR_FL_DELETED) &&
        payload_off != 0 && payload_len > 0 && !(version & 1)) {
        switch (kind) {
        case CXL_XATTR_LMA:
            decode_lma_payload(base, pool_size, payload_off, payload_len, "          ");
            break;
        case CXL_XATTR_LOV:
            decode_lov_payload(base, pool_size, payload_off, payload_len, "          ");
            break;
        case CXL_XATTR_LMV:
            decode_lmv_payload(base, pool_size, payload_off, payload_len, "          ");
            break;
        default:
            break;
        }
    } else if (flags & CXL_XATTR_FL_DELETED) {
        printf("           (entry is deleted/invalidated; payload not decoded)\n");
    } else if (version & 1) {
        printf("           (entry version is odd: COW update in flight; "
               "payload may be torn)\n");
    }

    return hash_next;
}

/* ============================================================================
 * inspect_xattr_table - validate and walk the CXL xattr hash table.
 * @base:        start of the CXL mmap region
 * @pool_size:   total size of the CXL pool (for bounds checking)
 * @root_offset: CXL offset stored in hdr->xattr_table_root
 *
 * Reads the cxl_xattr_table magic/version to confirm the data is valid,
 * then iterates over all 1024 buckets and walks each non-empty chain.
 * ============================================================================ */
static void inspect_xattr_table(const void *base, size_t pool_size,
                                 size_t root_offset)
{
    uint32_t tbl_magic, tbl_version, tbl_entry_count;
    int bucket, entry_count = 0;
    int kind_counts[CXL_XATTR_MAX] = { 0, 0, 0 };
    /* Per-state counters */
    int live_count      = 0; /* VALID and not DELETED, even version */
    int deleted_count   = 0; /* DELETED flag set */
    int inflight_count  = 0; /* odd version, not DELETED (in-progress or crash) */
    int corrupt_count   = 0; /* bad magic or out-of-bounds offset */
    int pool_payload_ct = 0; /* entries with CXL_XATTR_FL_POOL_PAYLOAD */
    int populated_buckets = 0;
    int max_chain_len   = 0;
    size_t tbl_size;

    /* Table header occupies XATTR_TABLE_OFF_BUCKETS + 1024 × sizeof(size_t) */
    tbl_size = (size_t)XATTR_TABLE_SIZE;

    if (pool_size < tbl_size ||
        root_offset == 0 ||
        root_offset > pool_size - tbl_size) {
        printf("    (xattr_table_root 0x%zx is outside pool bounds)\n",
               root_offset);
        return;
    }

    tbl_magic       = read_u32(base, root_offset + XATTR_TABLE_OFF_MAGIC);
    tbl_version     = read_u32(base, root_offset + XATTR_TABLE_OFF_VERSION);
    tbl_entry_count = read_u32(base, root_offset + XATTR_TABLE_OFF_ENTRY_COUNT);

    if (tbl_magic != CXL_XATTR_TABLE_MAGIC) {
        printf("    magic:   0x%08x (MISMATCH - expected 0x%08x)\n",
               tbl_magic, CXL_XATTR_TABLE_MAGIC);
        printf("    --> Table is CORRUPT or from an incompatible version\n");
        return;
    }

    printf("    magic:        0x%08x (valid)\n", tbl_magic);
    printf("    version:      %u %s\n", tbl_version,
           tbl_version == CXL_XATTR_TABLE_VERSION ? "(current)" :
           "(mismatch - expected 1)");
    printf("    entry_count:  %u (live entries per header)\n", tbl_entry_count);
    printf("    table_offset: 0x%zx\n", root_offset);
    printf("    buckets:      %u (hash bits = 10)\n", CXL_XATTR_HASH_SIZE);
    printf("    reserved:     0x%08x (was cxt_lock; must be zero in "
           "current kernel)\n",
           read_u32(base, root_offset + XATTR_TABLE_OFF_RESERVED));
    printf("\n    Walking %u buckets...\n", CXL_XATTR_HASH_SIZE);

    for (bucket = 0; bucket < CXL_XATTR_HASH_SIZE; bucket++) {
        size_t bucket_off_in_tbl;
        size_t chain_off;
        int chain_len = 0;

        /* Read bucket slot (size_t at root_offset + XATTR_TABLE_OFF_BUCKETS
         * + bucket * sizeof(size_t)) */
        bucket_off_in_tbl = root_offset + (size_t)XATTR_TABLE_OFF_BUCKETS +
                            (size_t)bucket * sizeof(size_t);
        chain_off = read_u64(base, bucket_off_in_tbl);
        if (chain_off == 0)
            continue; /* empty bucket */

        populated_buckets++;
        printf("\n    --- bucket %4d ---\n", bucket);

        while (chain_off != 0 &&
               entry_count < XATTR_MAX_DISPLAY_ENTRIES &&
               chain_len < XATTR_CHAIN_LOOP_LIMIT) {
            uint32_t kind, flags;
            uint64_t version;
            size_t next_off;

            /*
             * Safety: if chain_off is out of bounds or zero, stop.
             * inspect_xattr_entry() will print an error and return 0.
             */
            next_off = inspect_xattr_entry(base, pool_size, chain_off,
                                           entry_count);

            /*
             * Accumulate per-state and per-kind statistics by re-reading
             * the discriminating fields.  We only do this when the entry
             * passed the bounds and magic checks (next_off != 0 OR the
             * entry's magic is valid).
             */
            if (pool_size >= XATTR_ENTRY_SIZE &&
                chain_off != 0 &&
                chain_off <= pool_size - XATTR_ENTRY_SIZE) {
                uint32_t entry_magic = read_u32(base,
                    chain_off + XATTR_ENTRY_OFF_MAGIC);
                if (entry_magic == CXL_XATTR_ENTRY_MAGIC) {
                    kind    = read_u32(base, chain_off + XATTR_ENTRY_OFF_KIND);
                    flags   = read_u32(base, chain_off + XATTR_ENTRY_OFF_FLAGS);
                    version = read_u64(base, chain_off + XATTR_ENTRY_OFF_VERSION);

                    if (flags & CXL_XATTR_FL_DELETED) {
                        deleted_count++;
                    } else if (version & 1) {
                        inflight_count++;
                    } else {
                        live_count++;
                    }
                    if (flags & CXL_XATTR_FL_POOL_PAYLOAD)
                        pool_payload_ct++;
                    if (kind < (uint32_t)CXL_XATTR_MAX)
                        kind_counts[kind]++;
                } else {
                    corrupt_count++;
                }
            } else {
                corrupt_count++;
            }

            chain_off = next_off;
            chain_len++;
            entry_count++;
        }

        if (chain_len >= XATTR_CHAIN_LOOP_LIMIT) {
            printf("      [!WARN: chain length reached limit %d — "
                   "possible loop or corrupt next pointer]\n",
                   XATTR_CHAIN_LOOP_LIMIT);
            corrupt_count++;
        } else if (entry_count >= XATTR_MAX_DISPLAY_ENTRIES && chain_off != 0) {
            printf("      ... (display limit %d reached; "
                   "remaining entries not shown)\n",
                   XATTR_MAX_DISPLAY_ENTRIES);
        }

        if (chain_len > max_chain_len)
            max_chain_len = chain_len;
    }

    printf("\n    ---- Xattr table summary ----\n");
    printf("    Populated buckets:  %d / %d\n", populated_buckets, CXL_XATTR_HASH_SIZE);
    printf("    Max chain length:   %d\n", max_chain_len);
    printf("    Total entries seen: %d\n", entry_count);
    printf("      Live (valid, stable):  %d\n", live_count);
    printf("      Deleted/tombstoned:    %d\n", deleted_count);
    printf("      In-flight/odd version: %d\n", inflight_count);
    printf("      Corrupt (bad magic):   %d\n", corrupt_count);
    printf("    Pool-payload entries:    %d (payload from g_payload_pool)\n",
           pool_payload_ct);
    printf("    Per-kind counts (LMA=%d  LOV=%d  LMV=%d)\n",
           kind_counts[0], kind_counts[1], kind_counts[2]);

    /* Validate cxt_entry_count against actual live count */
    if ((unsigned int)live_count != tbl_entry_count) {
        printf("    [!WARN: header entry_count=%u but walked live count=%d — "
               "mismatch (normal if entries deleted/reclaimed since last flush, "
               "or if cxt_entry_count is stale)]\n",
               tbl_entry_count, live_count);
    } else {
        printf("    Header entry_count matches live walk count (%u) -- OK\n",
               tbl_entry_count);
    }

    if (entry_count == 0)
        printf("    (No xattr entries found in CXL -- "
               "run llmount.sh and create some files first)\n");

    /* Pre-allocation pool usage note */
    printf("\n    NOTE: g_entry_pool (%d × %d bytes) and g_payload_pool\n",
           CXL_XATTR_ENTRY_POOL_CAP, XATTR_ENTRY_SIZE);
    printf("    (%d × %d bytes) are pre-allocated from the CXL arena at\n",
           CXL_XATTR_PAYLOAD_POOL_CAP, CXL_XATTR_SMALL_PAYLOAD);
    printf("    mount time. Pool objects NOT in any bucket chain are\n");
    printf("    invisible to this walk (pool metadata is in kernel DRAM).\n");
    printf("    Pool-payload entries above indicate g_payload_pool is in use.\n");
}

/*
 * inspect_fld_cache - validate and display the persistent FLD cache.
 * @base:        start of the CXL mmap region
 * @pool_size:   total size of the CXL pool (for bounds checking)
 * @root_offset: CXL offset stored in hdr->fld_cache_root
 *
 * Reads the fld_cache magic/version to confirm the data is valid, then
 * walks the sorted-entry linked list and prints each cached seq range.
 * Returns 1 if magic/version are valid, 0 otherwise.
 */
static int inspect_fld_cache(const void *base, size_t pool_size,
                              size_t root_offset)
{
    uint64_t magic;
    uint32_t version;
    size_t entries_head, entries_tail, lru_head, lru_tail;
    size_t cur;
    int count = 0;

    if (pool_size < FLD_CACHE_READABLE_SIZE ||
        root_offset > pool_size - FLD_CACHE_READABLE_SIZE) {
        printf("    (offset 0x%zx is outside pool bounds)\n", root_offset);
        return 0;
    }

    magic   = read_u64(base, root_offset + FLD_CACHE_OFF_MAGIC);
    version = read_u32(base, root_offset + FLD_CACHE_OFF_VERSION);

    if (magic != FLD_CACHE_MAGIC || version != FLD_CACHE_VERSION) {
        printf("    magic:   0x%llx %s\n",
               (unsigned long long)magic,
               magic == FLD_CACHE_MAGIC ? "(ok)" : "(MISMATCH - expected 0x464c4443414348)");
        printf("    version: %u %s\n", version,
               version == FLD_CACHE_VERSION ? "(ok)" : "(MISMATCH - expected 2)");
        return 0;
    }

    printf("    magic:         0x%llx (\"FLDCACH\" - valid)\n",
           (unsigned long long)magic);
    printf("    version:       %u (current)\n", version);

    entries_head = read_u64(base, root_offset + FLD_CACHE_OFF_ENTRIES_HEAD);
    entries_tail = read_u64(base, root_offset + FLD_CACHE_OFF_ENTRIES_TAIL);
    lru_head     = read_u64(base, root_offset + FLD_CACHE_OFF_LRU_HEAD);
    lru_tail     = read_u64(base, root_offset + FLD_CACHE_OFF_LRU_TAIL);

    printf("    entries_head:  0x%zx%s\n", entries_head,
           entries_head == 0 ? " (empty)" : "");
    printf("    entries_tail:  0x%zx\n", entries_tail);
    printf("    lru_head:      0x%zx\n", lru_head);
    printf("    lru_tail:      0x%zx\n", lru_tail);

    if (entries_head == 0) {
        printf("    entries: (none)\n");
        printf("    FLD entry pre-alloc pool: %d slots x %d bytes = %d bytes "
               "reserved in CXL at mount\n",
               FLD_ENTRY_POOL_CAP, FLD_ENTRY_SIZE,
               FLD_ENTRY_POOL_CAP * FLD_ENTRY_SIZE);
        return 1;
    }

    printf("    entries (sorted by lsr_start):\n");
    cur = entries_head;
    while (cur != 0 && count < FLD_CACHE_MAX_DISPLAY) {
        size_t fce_next, fce_prev, fce_data;

        if (pool_size < FLD_ENTRY_SIZE ||
            cur > pool_size - FLD_ENTRY_SIZE) {
            printf("      [%d] (corrupt: entry offset 0x%zx out of bounds)\n",
                   count, cur);
            break;
        }

        fce_next = read_u64(base, cur + FLD_ENTRY_OFF_NEXT);
        fce_prev = read_u64(base, cur + FLD_ENTRY_OFF_PREV);
        fce_data = read_u64(base, cur + FLD_ENTRY_OFF_DATA);

        printf("      [%d] offset=0x%zx  prev=0x%zx  next=0x%zx  "
               "seq_range: ",
               count, cur, fce_prev, fce_next);
        if (fce_data == 0 || pool_size < SEQ_RANGE_SIZE ||
            fce_data > pool_size - SEQ_RANGE_SIZE) {
            printf("(invalid data offset 0x%zx)\n", fce_data);
        } else {
            inspect_seq_range(base, pool_size, fce_data, "");
        }

        count++;
        cur = fce_next;
    }
    if (count == 0)
        printf("      (none)\n");
    else if (cur != 0 && count >= FLD_CACHE_MAX_DISPLAY)
        printf("      ... (truncated at %d entries)\n", FLD_CACHE_MAX_DISPLAY);

    printf("    FLD entry pre-alloc pool: %d slots x %d bytes = %d bytes "
           "reserved in CXL at mount\n",
           FLD_ENTRY_POOL_CAP, FLD_ENTRY_SIZE, FLD_ENTRY_POOL_CAP * FLD_ENTRY_SIZE);

    return 1;
}

/*
 * print_header - display the CXL allocator header and inspect root structures.
 * @label:    title string for this header dump
 * @hdr:      pointer to the mapped cxl_alloc_header
 * @dax_addr: start of the full CXL mmap (needed to dereference root offsets)
 */
static void print_header(const char *label, struct cxl_alloc_header *hdr,
                         void *dax_addr)
{
    int fld_valid = 0;

    printf("%s:\n", label);
    printf("  magic:            0x%llx %s\n",
           (unsigned long long)hdr->magic,
           hdr->magic == CXL_ALLOC_MAGIC ? "(valid)" : "(INVALID)");
    printf("  version:          %u %s\n",
           hdr->version,
           hdr->version == CXL_ALLOC_VERSION ? "(current)" : "(mismatch)");
    printf("  pool_size:        %zu bytes (%.2f MB)\n",
           hdr->pool_size, (double)hdr->pool_size / (1024*1024));
    printf("  next_free_offset: %zu (0x%zx)",
           hdr->next_free_offset, hdr->next_free_offset);
    /* Pool footprint note: at mount time the allocator pre-populates several
     * pools by consuming CXL arena space.  A next_free_offset near
     * CXL_POOL_FOOTPRINT_ESTIMATE (~224KB) right after mount with no user
     * activity is expected and does NOT mean that much live data was written.
     * Sources: cxl_xattr.c (g_entry_pool 1024x68, g_payload_pool 512x256,
     *          xattr_table 8208B), fld_cache.c (g_fld_entry_pool 512x40). */
    if (hdr->magic == CXL_ALLOC_MAGIC && hdr->pool_size > 0 &&
        hdr->next_free_offset > 0) {
        size_t live_data = hdr->next_free_offset;
        size_t pool_min  = CXL_POOL_FOOTPRINT_ESTIMATE;
        if (live_data <= pool_min) {
            printf(" (pool pre-alloc only; ~%zuB above header baseline)",
                   live_data);
        } else {
            printf(" (pool pre-alloc ~%uKB + ~%zuKB live data)",
                   (unsigned)(pool_min / 1024),
                   (live_data - pool_min) / 1024);
        }
    }
    printf("\n");
    printf("  free_list_head:   %zu\n", hdr->free_list_head);
    printf("  lock:             %d\n", hdr->lock);
    printf("  seq_lock:         %d\n", hdr->seq_lock);

    /* fld_cache_root: validate and inspect */
    if (hdr->fld_cache_root == 0) {
        printf("  fld_cache_root:   (empty)\n");
    } else if (hdr->magic != CXL_ALLOC_MAGIC || hdr->pool_size == 0) {
        /* Header itself is invalid; can't safely dereference root offsets */
        printf("  fld_cache_root:   %zu (0x%zx) (header invalid, cannot inspect)\n",
               hdr->fld_cache_root, hdr->fld_cache_root);
    } else {
        printf("  fld_cache_root:   %zu (0x%zx) -- inspecting...\n",
               hdr->fld_cache_root, hdr->fld_cache_root);
        fld_valid = inspect_fld_cache(dax_addr, hdr->pool_size,
                                      hdr->fld_cache_root);
        if (!fld_valid)
            printf("    --> CORRUPT or incompatible layout "
                   "(run --all --force to reset)\n");
    }

    /* seq_ctrl_root: display the persisted lu_seq_range */
    if (hdr->seq_ctrl_root == 0) {
        printf("  seq_ctrl_root:    (empty)\n");
    } else if (hdr->magic != CXL_ALLOC_MAGIC || hdr->pool_size == 0) {
        printf("  seq_ctrl_root:    %zu (0x%zx) (header invalid, cannot inspect)\n",
               hdr->seq_ctrl_root, hdr->seq_ctrl_root);
    } else {
        printf("  seq_ctrl_root:    %zu (0x%zx) -- seq range: ",
               hdr->seq_ctrl_root, hdr->seq_ctrl_root);
        inspect_seq_range(dax_addr, hdr->pool_size, hdr->seq_ctrl_root, "");
    }

    /* xattr_table_root: validate and walk the xattr hash table.
     * Guard: only read offset 64 if the mapped region covers the full
     * struct (CXL_HEADER_MIN_SIZE_V2 = 72 bytes).  This protects against
     * a hypothetical old allocator image whose struct did not yet include
     * this field — reading past the end of a smaller struct would return
     * undefined (but mapped) data.  Since the CXL DAX map is always 2 MB,
     * this guard is mainly documentation; the magic check inside
     * inspect_xattr_table() is the real correctness barrier. */
    if (DAX_MAP_SIZE < CXL_HEADER_MIN_SIZE_V2) {
        printf("  xattr_table_root: (map too small to read; skipping)\n");
    } else if (hdr->xattr_table_root == 0) {
        printf("  xattr_table_root: (empty -- xattr cache not initialized)\n");
    } else if (hdr->magic != CXL_ALLOC_MAGIC || hdr->pool_size == 0) {
        printf("  xattr_table_root: %zu (0x%zx) "
               "(header invalid, cannot inspect)\n",
               hdr->xattr_table_root, hdr->xattr_table_root);
    } else {
        printf("  xattr_table_root: %zu (0x%zx) -- inspecting xattr table...\n",
               hdr->xattr_table_root, hdr->xattr_table_root);
        inspect_xattr_table(dax_addr, hdr->pool_size,
                            hdr->xattr_table_root);
    }
}

static void print_usage(const char *prog)
{
    printf("Usage: %s [options] [dax_device_path]\n", prog);
    printf("\nInspects and optionally resets the Lustre CXL/DAX shared memory region.\n");
    printf("Default device: %s\n", DEFAULT_DAX_PATH);
    printf("\nOptions:\n");
    printf("  -h, --help    Show this help\n");
    printf("  -f, --force   Skip confirmation prompt\n");
    printf("  -s, --show    Show header and inspect FLD/seq/xattr data without modifying\n");
    printf("  -a, --all     Zero entire 2MB region (not just header)\n");
    printf("                Use this if llmount still hangs after normal reset\n");
    printf("\nThe --show mode decodes:\n");
    printf("  - Allocator header (magic, version, pool usage, locks)\n");
    printf("  - Pre-allocation pool footprint note (~224KB used at mount time)\n");
    printf("  - FLD cache: persistent seq ranges, sorted+LRU list roots\n");
    printf("  - FLD entry pool: pre-allocated FLD entry slots (%d x %d bytes)\n",
           FLD_ENTRY_POOL_CAP, FLD_ENTRY_SIZE);
    printf("  - Sequence controller range\n");
    printf("  - Xattr hash table: LMA / LOV / LMV entries per FID\n");
    printf("    - Flags decoded include: VALID DIRTY UPDATING DELETED POOL_PAYLOAD\n");
    printf("    - POOL_PAYLOAD: payload served from g_payload_pool (%d x %d bytes)\n",
           CXL_XATTR_PAYLOAD_POOL_CAP, CXL_XATTR_SMALL_PAYLOAD);
    printf("    - Summary: live / deleted / in-flight / corrupt entry counts\n");
    printf("    - Validation of header entry_count vs. actual walk count\n");
    printf("    - Per-bucket chain-length guard (loop detection at %d entries)\n",
           XATTR_CHAIN_LOOP_LIMIT);
    printf("\nPool pre-allocation summary (mounts with CXL/DRAM enabled):\n");
    printf("  g_entry_pool:   %d x %d bytes = %d bytes (xattr entry structs)\n",
           CXL_XATTR_ENTRY_POOL_CAP, XATTR_ENTRY_SIZE,
           CXL_XATTR_ENTRY_POOL_CAP * XATTR_ENTRY_SIZE);
    printf("  g_payload_pool: %d x %d bytes = %d bytes (small payload slots)\n",
           CXL_XATTR_PAYLOAD_POOL_CAP, CXL_XATTR_SMALL_PAYLOAD,
           CXL_XATTR_PAYLOAD_POOL_CAP * CXL_XATTR_SMALL_PAYLOAD);
    printf("  g_fld_entry_pool: %d x %d bytes = %d bytes (FLD entries)\n",
           FLD_ENTRY_POOL_CAP, FLD_ENTRY_SIZE, FLD_ENTRY_POOL_CAP * FLD_ENTRY_SIZE);
    printf("  Total pool footprint estimate: ~%d bytes (~%dKB)\n",
           CXL_POOL_FOOTPRINT_ESTIMATE, CXL_POOL_FOOTPRINT_ESTIMATE / 1024);
    printf("\nExamples:\n");
    printf("  %s --show              # Inspect FLD, seq, and xattr data\n", prog);
    printf("  %s --force             # Reset header only (quick)\n", prog);
    printf("  %s --all --force       # Full reset - zeros all CXL data\n", prog);
    printf("  %s /dev/dax1.0         # Use different device\n", prog);
    printf("\nValidation workflow after llmount.sh:\n");
    printf("  1. sudo %s --all --force  # Fresh reset before mount\n", prog);
    printf("  2. sudo .../llmount.sh    # Mount Lustre\n");
    printf("  3. sudo %s --show         # Verify xattr_table_root != 0,\n", prog);
    printf("                            #   next_free_offset ~224KB (pool pre-alloc)\n");
    printf("  4. Create files:  lfs mkdir -c 2 /lustre/testdir && "
           "touch /lustre/testdir/f{1..4}\n");
    printf("  5. sudo %s --show         # LMA/LOV entries appear; "
           "POOL_PAYLOAD entries expected\n", prog);
    printf("  6. Check: pool-payload count > 0 confirms g_payload_pool is active\n");
    printf("  7. Delete files, re-run: deleted_count should rise, "
           "live_count fall\n");
    printf("  8. Tombstoned entries with DELETED flag are eligible for reclaim\n");
    printf("     by populate(); they may disappear from chains in later inspections\n");
    printf("  9. dmesg | grep CXL_XATTR for populate/hit/invalidate counters\n");
}

/* ============================================================================
 * Main
 * ============================================================================ */

int main(int argc, char *argv[])
{
    const char *dax_path = DEFAULT_DAX_PATH;
    int fd;
    void *dax_addr;
    struct cxl_alloc_header *hdr;
    char confirm[16];
    int show_only = 0;
    int force = 0;
    int zero_all = 0;
    int i;

    /* Parse arguments */
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--show") == 0) {
            show_only = 1;
        } else if (strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--force") == 0) {
            force = 1;
        } else if (strcmp(argv[i], "-a") == 0 || strcmp(argv[i], "--all") == 0) {
            zero_all = 1;
        } else if (argv[i][0] != '-') {
            dax_path = argv[i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    printf("CXL Region Reset Tool\n");
    printf("=====================\n\n");
    printf("Target device: %s\n", dax_path);
    printf("Map size:      %d MB (DAX alignment)\n\n", DAX_MAP_SIZE / (1024*1024));

    /* 1. Open the DAX device */
    fd = open(dax_path, show_only ? O_RDONLY : O_RDWR);
    if (fd == -1) {
        perror("Error opening DAX device");
        fprintf(stderr, "Are you root? Does %s exist?\n", dax_path);
        return 1;
    }

    /* 2. Memory-map the DAX device (2MB aligned as required) */
    dax_addr = mmap(NULL, DAX_MAP_SIZE,
                    show_only ? PROT_READ : (PROT_READ | PROT_WRITE),
                    MAP_SHARED, fd, 0);
    if (dax_addr == MAP_FAILED) {
        perror("Error memory-mapping DAX device");
        close(fd);
        return 1;
    }

    hdr = (struct cxl_alloc_header *)dax_addr;

    /* 3. Show current header */
    print_header("Current CXL header", hdr, dax_addr);
    printf("\n");

    if (show_only) {
        printf("(Show-only mode - no changes made)\n");
        munmap(dax_addr, DAX_MAP_SIZE);
        close(fd);
        return 0;
    }

    /* 4. Confirm reset unless --force */
    if (!force) {
        if (zero_all) {
            printf("WARNING: This will COMPLETELY ERASE the entire %d MB CXL region!\n",
                   DAX_MAP_SIZE / (1024*1024));
            printf("All Lustre FLD cache, FID sequences, and other data will be lost!\n");
        } else {
            printf("WARNING: This will erase the Lustre CXL header.\n");
            printf("Note: Use --all to also clear FLD cache data if llmount still hangs.\n");
        }
        printf("Type 'yes' to confirm: ");
        fflush(stdout);

        if (fgets(confirm, sizeof(confirm), stdin) == NULL ||
            strncmp(confirm, "yes", 3) != 0) {
            printf("Aborted.\n");
            munmap(dax_addr, DAX_MAP_SIZE);
            close(fd);
            return 1;
        }
    }

    /* 5. Zero out the memory */
    if (zero_all) {
        printf("\nZeroing ENTIRE CXL region (%d MB)...\n", DAX_MAP_SIZE / (1024*1024));
        memset(dax_addr, 0, DAX_MAP_SIZE);

        /* 6. Flush to ensure persistence - do in chunks for large region */
        printf("Flushing to persistent memory...\n");
        flush_region_and_sfence(dax_addr, DAX_MAP_SIZE);
    } else {
        printf("\nZeroing CXL allocator header (%zu bytes)...\n",
               sizeof(struct cxl_alloc_header));
        memset(hdr, 0, sizeof(struct cxl_alloc_header));

        /* 6. Flush to ensure persistence */
        flush_region_and_sfence(hdr, sizeof(struct cxl_alloc_header));
    }

    printf("Done!\n\n");

    /* 7. Show zeroed header */
    print_header("CXL header after reset", hdr, dax_addr);

    if (zero_all) {
        printf("\nFULL CXL region reset complete (%d MB zeroed).\n", DAX_MAP_SIZE / (1024*1024));
    } else {
        printf("\nCXL header reset complete.\n");
        printf("Tip: If llmount still hangs, try: %s --all --force\n", argv[0]);
    }
    printf("Next Lustre module load will initialize fresh CXL structures.\n");

    /* 8. Cleanup */
    if (munmap(dax_addr, DAX_MAP_SIZE) == -1) {
        perror("Error unmapping memory");
    }
    if (close(fd) == -1) {
        perror("Error closing DAX device");
    }

    return 0;
}
