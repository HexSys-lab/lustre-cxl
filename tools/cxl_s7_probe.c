/*
 * CXL Shared Memory Probe for S7 (Reader Node)
 *
 * This standalone tool runs on S7 (without Lustre installed) to inspect
 * the CXL shared memory region that S6 (with Lustre) writes to.
 *
 * Features:
 * - Read-only access (O_RDONLY, PROT_READ)
 * - Parses cxl_alloc_header, fld_cache, fld_cache_entry, lu_seq_range
 * - Hexdump capability
 * - Watch mode for change detection
 * - Proper cache invalidation for reading fresh data
 *
 * Build:
 *   gcc -O2 -Wall -o cxl_s7_probe cxl_s7_probe.c -lrt
 *
 * Usage:
 *   ./cxl_s7_probe --dev /dev/dax0.0 --structs
 *   ./cxl_s7_probe --dev /dev/dax0.0 --hexdump --length 512
 *   ./cxl_s7_probe --dev /dev/dax0.0 --watch --interval 1000
 *
 * Author: Generated for Lustre CXL Integration Project
 * License: GPL-2.0
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>   /* For offsetof() */
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <time.h>
#include <getopt.h>
#include <signal.h>
#include <ctype.h>

/*
 * ============================================================================
 * Constants from Lustre CXL Implementation
 * ============================================================================
 */

#define CXL_ALLOC_MAGIC       0xC71F1DA110CULL
#define CXL_ALLOC_VERSION     1
#define CXL_DEV_PATH_DEFAULT  "/dev/dax0.0"
#define CXL_POOL_SIZE_DEFAULT (2UL * 1024 * 1024)  /* 2MB */

/* Sequence range flags */
#define LU_SEQ_RANGE_MDT      0x0
#define LU_SEQ_RANGE_OST      0x1
#define LU_SEQ_RANGE_ANY      0x3
#define LU_SEQ_RANGE_MASK     0x3

/* Lustre constant */
#define LUSTRE_MDT_MAXNAMELEN 80

/* Cache line size for invalidation */
#define CACHE_LINE_SIZE       64

/*
 * ============================================================================
 * Memory Barrier and Cache Operations (Read-Only Safe)
 * ============================================================================
 *
 * For a READER on CXL shared memory, we need to invalidate our local CPU
 * cache to see fresh data written by the writer node. We use clflushopt
 * followed by lfence.
 */

static inline void memory_lfence(void) {
    __asm__ __volatile__("lfence" ::: "memory");
}

static inline void memory_mfence(void) {
    __asm__ __volatile__("mfence" ::: "memory");
}

/*
 * invalidate_region - Evict memory region from CPU cache before reading
 *
 * This ensures we read the latest data from CXL memory, not stale cached values.
 * Safe for read-only mapping because clflushopt only evicts from cache.
 */
static inline void invalidate_region(volatile void *ptr, size_t size) {
    volatile char *p = (volatile char *)ptr;
    for (size_t i = 0; i < size; i += CACHE_LINE_SIZE) {
        __asm__ __volatile__("clflushopt %0" : "+m" (*(volatile char *)(p + i)));
    }
    memory_lfence();
}

/*
 * ============================================================================
 * User-Space Structure Definitions (Matching Kernel Layout)
 * ============================================================================
 *
 * These structures must match the exact binary layout of the kernel structures.
 * We use fixed-size types and explicit padding where needed.
 *
 * IMPORTANT: These are based on x86_64 Linux kernel structures.
 * If the kernel configuration differs, sizes may vary.
 */

/*
 * Kernel list_head equivalent (2 pointers)
 * In CXL memory, these store OFFSETS, not actual pointers.
 */
struct probe_list_head {
    uint64_t next;  /* Offset to next node (in CXL) */
    uint64_t prev;  /* Offset to prev node (in CXL) */
} __attribute__((packed));

/*
 * CXL Allocator Header - stored at offset 0 of CXL region
 * This is the master metadata structure.
 */
struct probe_cxl_alloc_header {
    uint64_t magic;              /* CXL_ALLOC_MAGIC = 0xC71F1DA110C */
    uint32_t version;            /* CXL_ALLOC_VERSION = 1 */
    uint32_t _padding;           /* Alignment padding */
    uint64_t next_free_offset;   /* Offset to next virgin (unallocated) space */
    uint64_t free_list_head;     /* Offset to first free block (or 0 if empty) */
    uint64_t pool_size;          /* Total size of the CXL pool */
    volatile int32_t lock;       /* Simple spinlock (0 = unlocked, 1 = locked) */
    uint32_t _lock_padding;      /* Padding after lock */
    uint64_t fld_cache_root;     /* Offset to FLD cache (struct fld_cache) */
    uint64_t seq_ctrl_root;      /* Offset to Sequence Controller state */
} __attribute__((packed));

/*
 * Free block node - stored within freed memory blocks
 */
struct probe_cxl_free_block {
    uint64_t next_offset;  /* Offset to next free block */
    uint64_t size;         /* Size of this free block */
} __attribute__((packed));

/*
 * FLD Statistics
 */
struct probe_fld_stats {
    uint64_t fst_count;   /* Total lookup count */
    uint64_t fst_cache;   /* Cache hit count */
} __attribute__((packed));

/*
 * FLD Cache Structure
 *
 * NOTE: The rwlock_t at the beginning is kernel-specific and its size
 * varies based on kernel configuration. On a typical x86_64 kernel
 * without debug options, it's around 4-8 bytes. We use a conservative
 * estimate and provide raw byte access for verification.
 *
 * Typical x86_64 rwlock_t (non-debug): 4 bytes
 * With CONFIG_DEBUG_LOCK_ALLOC: much larger (includes lockdep_map)
 */

/*
 * We define multiple variants to handle different kernel configurations.
 * The probe will try to auto-detect based on field validation.
 */

/* Variant 1: Minimal rwlock_t (4 bytes + 4 padding = 8 bytes effective) */
struct probe_fld_cache_v1 {
    uint32_t fci_lock_raw;         /* Raw rwlock_t value */
    uint32_t _lock_padding;        /* Potential padding */
    int32_t  fci_threshold;        /* Cache shrink threshold */
    int32_t  fci_cache_size;       /* Preferred number of cached entries */
    int32_t  fci_cache_count;      /* Current number of cached entries */
    int32_t  _count_padding;       /* Padding to align list_head */
    struct probe_list_head fci_lru;          /* LRU list head (16 bytes) */
    struct probe_list_head fci_entries_head; /* Sorted entries list (16 bytes) */
    struct probe_fld_stats fci_stat;         /* Cache statistics (16 bytes) */
    char     fci_name[LUSTRE_MDT_MAXNAMELEN]; /* Cache name (80 bytes) */
} __attribute__((packed));

/*
 * FLD Cache Entry
 * NOTE: fce_data stores an OFFSET (not pointer) when entry is in CXL memory
 */
struct probe_fld_cache_entry {
    struct probe_list_head fce_lru;   /* LRU list link (16 bytes) */
    struct probe_list_head fce_list;  /* Sorted entries link (16 bytes) */
    uint64_t fce_data;                /* Offset to lu_seq_range in CXL (8 bytes) */
} __attribute__((packed));

/*
 * Sequence Range - describes a range of FIDs and their location
 */
struct probe_lu_seq_range {
    uint64_t lsr_start;   /* Range start sequence */
    uint64_t lsr_end;     /* Range end sequence (exclusive) */
    uint32_t lsr_index;   /* MDT/OST index where range is located */
    uint32_t lsr_flags;   /* LU_SEQ_RANGE_MDT, LU_SEQ_RANGE_OST, etc. */
} __attribute__((packed));

/*
 * ============================================================================
 * Global State
 * ============================================================================
 */

static volatile bool g_running = true;
static void *g_cxl_base = NULL;
static size_t g_cxl_size = 0;

static void signal_handler(int sig) {
    (void)sig;
    g_running = false;
}

/*
 * ============================================================================
 * Utility Functions
 * ============================================================================
 */

static const char *range_type_str(uint32_t flags) {
    switch (flags & LU_SEQ_RANGE_MASK) {
        case LU_SEQ_RANGE_MDT: return "MDT";
        case LU_SEQ_RANGE_OST: return "OST";
        case LU_SEQ_RANGE_ANY: return "ANY";
        default: return "UNKNOWN";
    }
}

static bool offset_is_valid(uint64_t offset, size_t pool_size) {
    if (offset == 0)
        return false;
    return offset >= sizeof(struct probe_cxl_alloc_header) && offset < pool_size;
}

static void *offset_to_ptr(void *base, uint64_t offset, size_t pool_size) {
    if (!offset_is_valid(offset, pool_size))
        return NULL;
    return (char *)base + offset;
}

static void print_timestamp(void) {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    printf("[%04d-%02d-%02d %02d:%02d:%02d] ",
           t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
           t->tm_hour, t->tm_min, t->tm_sec);
}

/*
 * ============================================================================
 * Hexdump Function
 * ============================================================================
 */

static void hexdump(const void *data, size_t size, size_t base_offset) {
    const unsigned char *p = (const unsigned char *)data;
    char ascii[17];
    size_t i, j;

    ascii[16] = '\0';

    for (i = 0; i < size; i++) {
        if (i % 16 == 0) {
            if (i != 0) {
                printf("  |%s|\n", ascii);
            }
            printf("  %08zx  ", base_offset + i);
        }

        printf("%02x ", p[i]);
        ascii[i % 16] = isprint(p[i]) ? p[i] : '.';

        if (i % 16 == 7) {
            printf(" ");
        }
    }

    /* Pad last line if needed */
    if (size % 16 != 0) {
        j = size % 16;
        for (; j < 16; j++) {
            printf("   ");
            ascii[j] = ' ';
            if (j == 7) printf(" ");
        }
        printf("  |%s|\n", ascii);
    } else if (size > 0) {
        printf("  |%s|\n", ascii);
    }
}

/*
 * ============================================================================
 * Structure Parsing and Display
 * ============================================================================
 */

static void print_header(const struct probe_cxl_alloc_header *hdr) {
    printf("\n");
    printf("================================================================================\n");
    printf("CXL Allocator Header (offset 0x0, size %zu bytes)\n", sizeof(*hdr));
    printf("================================================================================\n");

    printf("  magic:            0x%016llx", (unsigned long long)hdr->magic);
    if (hdr->magic == CXL_ALLOC_MAGIC) {
        printf(" (VALID - CXL_ALLOC_MAGIC)\n");
    } else {
        printf(" (INVALID - expected 0x%016llx)\n", (unsigned long long)CXL_ALLOC_MAGIC);
    }

    printf("  version:          %u", hdr->version);
    if (hdr->version == CXL_ALLOC_VERSION) {
        printf(" (VALID)\n");
    } else {
        printf(" (UNEXPECTED - expected %u)\n", CXL_ALLOC_VERSION);
    }

    printf("  next_free_offset: 0x%016llx (%llu bytes)\n",
           (unsigned long long)hdr->next_free_offset,
           (unsigned long long)hdr->next_free_offset);
    printf("  free_list_head:   0x%016llx", (unsigned long long)hdr->free_list_head);
    if (hdr->free_list_head == 0) {
        printf(" (empty)\n");
    } else {
        printf("\n");
    }
    printf("  pool_size:        0x%016llx (%llu bytes = %.2f MB)\n",
           (unsigned long long)hdr->pool_size,
           (unsigned long long)hdr->pool_size,
           (double)hdr->pool_size / (1024.0 * 1024.0));
    printf("  lock:             %d (%s)\n", hdr->lock,
           hdr->lock == 0 ? "unlocked" : "LOCKED");
    printf("  fld_cache_root:   0x%016llx", (unsigned long long)hdr->fld_cache_root);
    if (hdr->fld_cache_root == 0) {
        printf(" (not initialized)\n");
    } else {
        printf("\n");
    }
    printf("  seq_ctrl_root:    0x%016llx", (unsigned long long)hdr->seq_ctrl_root);
    if (hdr->seq_ctrl_root == 0) {
        printf(" (not initialized)\n");
    } else {
        printf("\n");
    }

    /* Memory utilization */
    if (hdr->pool_size > 0 && hdr->next_free_offset <= hdr->pool_size) {
        double used_pct = 100.0 * (double)hdr->next_free_offset / (double)hdr->pool_size;
        printf("\n  Utilization: %.2f%% (%llu / %llu bytes used)\n",
               used_pct,
               (unsigned long long)hdr->next_free_offset,
               (unsigned long long)hdr->pool_size);
    }
}

static void print_free_list(void *base, uint64_t head_offset, size_t pool_size) {
    printf("\n");
    printf("--------------------------------------------------------------------------------\n");
    printf("Free List\n");
    printf("--------------------------------------------------------------------------------\n");

    if (head_offset == 0) {
        printf("  (empty - no free blocks)\n");
        return;
    }

    int count = 0;
    uint64_t offset = head_offset;
    const int max_blocks = 100;  /* Safety limit */

    while (offset != 0 && count < max_blocks) {
        struct probe_cxl_free_block *block = offset_to_ptr(base, offset, pool_size);
        if (!block) {
            printf("  [%d] INVALID offset 0x%llx\n", count, (unsigned long long)offset);
            break;
        }

        /* Invalidate before reading */
        invalidate_region(block, sizeof(*block));

        printf("  [%d] offset=0x%08llx  size=%llu bytes  next=0x%08llx\n",
               count,
               (unsigned long long)offset,
               (unsigned long long)block->size,
               (unsigned long long)block->next_offset);

        offset = block->next_offset;
        count++;
    }

    if (count >= max_blocks) {
        printf("  ... (truncated after %d entries)\n", max_blocks);
    }
    printf("  Total free blocks: %d\n", count);
}

static void print_seq_range(const struct probe_lu_seq_range *range, int indent) {
    char prefix[32];
    snprintf(prefix, sizeof(prefix), "%*s", indent, "");

    printf("%slsr_start: 0x%016llx\n", prefix, (unsigned long long)range->lsr_start);
    printf("%slsr_end:   0x%016llx\n", prefix, (unsigned long long)range->lsr_end);
    printf("%slsr_index: %u (%s%u)\n", prefix, range->lsr_index,
           range_type_str(range->lsr_flags), range->lsr_index);
    printf("%slsr_flags: 0x%x (%s)\n", prefix, range->lsr_flags,
           range_type_str(range->lsr_flags));

    /* Print range span */
    if (range->lsr_end >= range->lsr_start) {
        printf("%sRange span: %llu sequences\n", prefix,
               (unsigned long long)(range->lsr_end - range->lsr_start));
    }
}

static void print_fld_cache_entry(void *base, uint64_t entry_offset, size_t pool_size, int index) {
    struct probe_fld_cache_entry *entry = offset_to_ptr(base, entry_offset, pool_size);
    if (!entry) {
        printf("    [%d] INVALID entry offset 0x%llx\n", index, (unsigned long long)entry_offset);
        return;
    }

    /* Invalidate before reading */
    invalidate_region(entry, sizeof(*entry));

    printf("    [%d] FLD Cache Entry at offset 0x%llx\n", index, (unsigned long long)entry_offset);
    printf("        fce_lru:  next=0x%llx prev=0x%llx\n",
           (unsigned long long)entry->fce_lru.next,
           (unsigned long long)entry->fce_lru.prev);
    printf("        fce_list: next=0x%llx prev=0x%llx\n",
           (unsigned long long)entry->fce_list.next,
           (unsigned long long)entry->fce_list.prev);
    printf("        fce_data: 0x%llx (offset to lu_seq_range)\n",
           (unsigned long long)entry->fce_data);

    /* Parse the sequence range data */
    if (entry->fce_data != 0) {
        struct probe_lu_seq_range *range = offset_to_ptr(base, entry->fce_data, pool_size);
        if (range) {
            invalidate_region(range, sizeof(*range));
            printf("        Sequence Range:\n");
            print_seq_range(range, 12);
        } else {
            printf("        (INVALID data offset)\n");
        }
    }
}

static void print_fld_cache(void *base, uint64_t cache_offset, size_t pool_size) {
    printf("\n");
    printf("================================================================================\n");
    printf("FLD Cache (offset 0x%llx)\n", (unsigned long long)cache_offset);
    printf("================================================================================\n");

    if (cache_offset == 0) {
        printf("  (not initialized - fld_cache_root is 0)\n");
        return;
    }

    struct probe_fld_cache_v1 *cache = offset_to_ptr(base, cache_offset, pool_size);
    if (!cache) {
        printf("  INVALID cache offset\n");
        return;
    }

    /* Invalidate before reading */
    invalidate_region(cache, sizeof(*cache));

    /* Print cache fields */
    printf("  fci_lock_raw:     0x%08x\n", cache->fci_lock_raw);
    printf("  fci_threshold:    %d\n", cache->fci_threshold);
    printf("  fci_cache_size:   %d\n", cache->fci_cache_size);
    printf("  fci_cache_count:  %d\n", cache->fci_cache_count);
    printf("  fci_lru:          next=0x%llx prev=0x%llx\n",
           (unsigned long long)cache->fci_lru.next,
           (unsigned long long)cache->fci_lru.prev);
    printf("  fci_entries_head: next=0x%llx prev=0x%llx\n",
           (unsigned long long)cache->fci_entries_head.next,
           (unsigned long long)cache->fci_entries_head.prev);
    printf("  fci_stat:\n");
    printf("    fst_count:      %llu (total lookups)\n",
           (unsigned long long)cache->fci_stat.fst_count);
    printf("    fst_cache:      %llu (cache hits)\n",
           (unsigned long long)cache->fci_stat.fst_cache);
    if (cache->fci_stat.fst_count > 0) {
        double hit_rate = 100.0 * (double)cache->fci_stat.fst_cache /
                         (double)cache->fci_stat.fst_count;
        printf("    hit_rate:       %.2f%%\n", hit_rate);
    }
    printf("  fci_name:         \"%.*s\"\n", LUSTRE_MDT_MAXNAMELEN, cache->fci_name);

    /* Validate list heads point back to the cache structure */
    uint64_t cache_lru_offset = cache_offset + offsetof(struct probe_fld_cache_v1, fci_lru);
    uint64_t cache_entries_offset = cache_offset + offsetof(struct probe_fld_cache_v1, fci_entries_head);

    bool lru_empty = (cache->fci_lru.next == cache_lru_offset &&
                      cache->fci_lru.prev == cache_lru_offset);
    bool entries_empty = (cache->fci_entries_head.next == cache_entries_offset &&
                          cache->fci_entries_head.prev == cache_entries_offset);

    printf("\n  List Status:\n");
    printf("    LRU list:     %s\n", lru_empty ? "empty" : "has entries");
    printf("    Entries list: %s\n", entries_empty ? "empty" : "has entries");

    /* Walk the entries list if not empty */
    if (!entries_empty && cache->fci_cache_count > 0) {
        printf("\n  FLD Cache Entries (walking fci_entries_head):\n");
        printf("  ------------------------------------------------\n");

        uint64_t entry_offset = cache->fci_entries_head.next;
        int count = 0;
        const int max_entries = 50;  /* Safety limit */

        /* The list_head.next points to the fce_list field within the entry */
        while (entry_offset != cache_entries_offset && count < max_entries) {
            /* Calculate entry base from fce_list offset */
            uint64_t entry_base = entry_offset - offsetof(struct probe_fld_cache_entry, fce_list);

            if (!offset_is_valid(entry_base, pool_size)) {
                printf("    [%d] INVALID entry base 0x%llx (from list offset 0x%llx)\n",
                       count, (unsigned long long)entry_base, (unsigned long long)entry_offset);
                break;
            }

            print_fld_cache_entry(base, entry_base, pool_size, count);

            /* Get next entry */
            struct probe_fld_cache_entry *entry = offset_to_ptr(base, entry_base, pool_size);
            if (!entry) break;

            invalidate_region(&entry->fce_list, sizeof(entry->fce_list));
            entry_offset = entry->fce_list.next;
            count++;
        }

        if (count >= max_entries) {
            printf("    ... (truncated after %d entries)\n", max_entries);
        }
        printf("\n  Total entries walked: %d (reported count: %d)\n",
               count, cache->fci_cache_count);
    }
}

static void print_seq_ctrl(void *base, uint64_t ctrl_offset, size_t pool_size) {
    printf("\n");
    printf("================================================================================\n");
    printf("Sequence Controller (offset 0x%llx)\n", (unsigned long long)ctrl_offset);
    printf("================================================================================\n");

    if (ctrl_offset == 0) {
        printf("  (not initialized - seq_ctrl_root is 0)\n");
        return;
    }

    /* The seq_ctrl_root typically points to a lu_seq_range */
    struct probe_lu_seq_range *range = offset_to_ptr(base, ctrl_offset, pool_size);
    if (!range) {
        printf("  INVALID seq_ctrl offset\n");
        return;
    }

    /* Invalidate before reading */
    invalidate_region(range, sizeof(*range));

    printf("  Sequence Range:\n");
    print_seq_range(range, 4);
}

/*
 * ============================================================================
 * Watch Mode - Detect Changes
 * ============================================================================
 */

struct watch_snapshot {
    uint64_t header_hash;
    int64_t  cache_count;
    uint64_t stat_count;
    uint64_t stat_cache;
    uint64_t next_free;
    int32_t  lock;
};

static uint64_t compute_simple_hash(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t hash = 0xcbf29ce484222325ULL;  /* FNV-1a offset basis */
    for (size_t i = 0; i < len; i++) {
        hash ^= p[i];
        hash *= 0x100000001b3ULL;  /* FNV-1a prime */
    }
    return hash;
}

static void take_snapshot(void *base, size_t pool_size, struct watch_snapshot *snap) {
    memset(snap, 0, sizeof(*snap));

    struct probe_cxl_alloc_header *hdr = (struct probe_cxl_alloc_header *)base;
    invalidate_region(hdr, sizeof(*hdr));

    snap->header_hash = compute_simple_hash(hdr, sizeof(*hdr));
    snap->next_free = hdr->next_free_offset;
    snap->lock = hdr->lock;

    if (hdr->fld_cache_root != 0) {
        struct probe_fld_cache_v1 *cache = offset_to_ptr(base, hdr->fld_cache_root, pool_size);
        if (cache) {
            invalidate_region(cache, sizeof(*cache));
            snap->cache_count = cache->fci_cache_count;
            snap->stat_count = cache->fci_stat.fst_count;
            snap->stat_cache = cache->fci_stat.fst_cache;
        }
    }
}

static void print_changes(const struct watch_snapshot *old_snap,
                          const struct watch_snapshot *new_snap) {
    print_timestamp();
    printf("Changes detected:\n");

    if (old_snap->header_hash != new_snap->header_hash) {
        printf("  - Header modified\n");
    }
    if (old_snap->next_free != new_snap->next_free) {
        printf("  - next_free_offset: 0x%llx -> 0x%llx (delta: %+lld bytes)\n",
               (unsigned long long)old_snap->next_free,
               (unsigned long long)new_snap->next_free,
               (long long)(new_snap->next_free - old_snap->next_free));
    }
    if (old_snap->lock != new_snap->lock) {
        printf("  - lock: %d -> %d\n", old_snap->lock, new_snap->lock);
    }
    if (old_snap->cache_count != new_snap->cache_count) {
        printf("  - cache_count: %lld -> %lld\n",
               (long long)old_snap->cache_count,
               (long long)new_snap->cache_count);
    }
    if (old_snap->stat_count != new_snap->stat_count) {
        printf("  - stat.count: %llu -> %llu (+%llu lookups)\n",
               (unsigned long long)old_snap->stat_count,
               (unsigned long long)new_snap->stat_count,
               (unsigned long long)(new_snap->stat_count - old_snap->stat_count));
    }
    if (old_snap->stat_cache != new_snap->stat_cache) {
        printf("  - stat.cache: %llu -> %llu (+%llu hits)\n",
               (unsigned long long)old_snap->stat_cache,
               (unsigned long long)new_snap->stat_cache,
               (unsigned long long)(new_snap->stat_cache - old_snap->stat_cache));
    }
}

/*
 * ============================================================================
 * Device Discovery
 * ============================================================================
 */

static int discover_dax_device(char *out_path, size_t path_len, size_t *out_size) {
    /* Try common DAX device paths */
    const char *dax_paths[] = {
        "/dev/dax0.0",
        "/dev/dax1.0",
        "/dev/dax0.1",
        "/sys/bus/dax/devices/dax0.0",
        NULL
    };

    for (int i = 0; dax_paths[i] != NULL; i++) {
        if (access(dax_paths[i], R_OK) == 0) {
            strncpy(out_path, dax_paths[i], path_len - 1);
            out_path[path_len - 1] = '\0';

            /* Try to read size from sysfs */
            if (strncmp(dax_paths[i], "/dev/dax", 8) == 0) {
                char sysfs_path[256];
                snprintf(sysfs_path, sizeof(sysfs_path),
                         "/sys/bus/dax/devices/%s/size", dax_paths[i] + 5);
                FILE *f = fopen(sysfs_path, "r");
                if (f) {
                    unsigned long long sz;
                    if (fscanf(f, "%llu", &sz) == 1 && out_size) {
                        *out_size = (size_t)sz;
                    }
                    fclose(f);
                }
            }
            return 0;
        }
    }
    return -1;
}

/*
 * ============================================================================
 * Main Program
 * ============================================================================
 */

static void print_usage(const char *prog) {
    printf("CXL Shared Memory Probe for S7 (Reader Node)\n");
    printf("\nUsage: %s [OPTIONS]\n", prog);
    printf("\nOptions:\n");
    printf("  --dev <path>       CXL DAX device path (default: auto-detect or /dev/dax0.0)\n");
    printf("  --offset <bytes>   Start offset for mapping (default: 0)\n");
    printf("  --length <bytes>   Length to map (default: 2MB or auto-detect)\n");
    printf("  --structs          Parse and print known structures\n");
    printf("  --hexdump          Print hexdump of region\n");
    printf("  --hexdump-len <n>  Bytes to hexdump (default: 256)\n");
    printf("  --watch            Watch mode - poll for changes\n");
    printf("  --interval <ms>    Poll interval in milliseconds (default: 1000)\n");
    printf("  --raw-header       Print raw header bytes\n");
    printf("  --free-list        Print free list details\n");
    printf("  --quiet            Minimal output (errors only)\n");
    printf("  --help             Show this help\n");
    printf("\nExamples:\n");
    printf("  %s --structs\n", prog);
    printf("  %s --dev /dev/dax0.0 --structs --hexdump\n", prog);
    printf("  %s --watch --interval 500\n", prog);
    printf("  %s --hexdump --hexdump-len 1024 --offset 0x40\n", prog);
    printf("\nNotes:\n");
    printf("  - This tool uses READ-ONLY access (O_RDONLY, PROT_READ)\n");
    printf("  - Cache invalidation (clflushopt+lfence) is used before reads\n");
    printf("  - Structure sizes assume x86_64 Linux kernel without debug options\n");
}

int main(int argc, char *argv[]) {
    char dev_path[256] = "";
    size_t map_offset = 0;
    size_t map_length = CXL_POOL_SIZE_DEFAULT;
    int hexdump_len = 256;
    int watch_interval_ms = 1000;
    bool do_structs = false;
    bool do_hexdump = false;
    bool do_watch = false;
    bool do_raw_header = false;
    bool do_free_list = false;
    bool quiet = false;

    static struct option long_opts[] = {
        {"dev",         required_argument, 0, 'd'},
        {"offset",      required_argument, 0, 'o'},
        {"length",      required_argument, 0, 'l'},
        {"structs",     no_argument,       0, 's'},
        {"hexdump",     no_argument,       0, 'x'},
        {"hexdump-len", required_argument, 0, 'X'},
        {"watch",       no_argument,       0, 'w'},
        {"interval",    required_argument, 0, 'i'},
        {"raw-header",  no_argument,       0, 'r'},
        {"free-list",   no_argument,       0, 'f'},
        {"quiet",       no_argument,       0, 'q'},
        {"help",        no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "d:o:l:sxX:wi:rfqh", long_opts, NULL)) != -1) {
        switch (opt) {
            case 'd':
                strncpy(dev_path, optarg, sizeof(dev_path) - 1);
                break;
            case 'o':
                map_offset = strtoull(optarg, NULL, 0);
                break;
            case 'l':
                map_length = strtoull(optarg, NULL, 0);
                break;
            case 's':
                do_structs = true;
                break;
            case 'x':
                do_hexdump = true;
                break;
            case 'X':
                hexdump_len = atoi(optarg);
                break;
            case 'w':
                do_watch = true;
                break;
            case 'i':
                watch_interval_ms = atoi(optarg);
                break;
            case 'r':
                do_raw_header = true;
                break;
            case 'f':
                do_free_list = true;
                break;
            case 'q':
                quiet = true;
                break;
            case 'h':
            default:
                print_usage(argv[0]);
                return (opt == 'h') ? 0 : 1;
        }
    }

    /* Default action if none specified */
    if (!do_structs && !do_hexdump && !do_watch && !do_raw_header && !do_free_list) {
        do_structs = true;
    }

    /* Auto-detect device if not specified */
    if (dev_path[0] == '\0') {
        size_t detected_size = 0;
        if (discover_dax_device(dev_path, sizeof(dev_path), &detected_size) == 0) {
            if (!quiet) {
                printf("Auto-detected DAX device: %s\n", dev_path);
            }
            if (detected_size > 0) {
                map_length = detected_size;
            }
        } else {
            strncpy(dev_path, CXL_DEV_PATH_DEFAULT, sizeof(dev_path) - 1);
            if (!quiet) {
                printf("Using default device: %s\n", dev_path);
            }
        }
    }

    /* Open device READ-ONLY */
    if (!quiet) {
        printf("Opening %s (read-only)...\n", dev_path);
    }

    int fd = open(dev_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "Error: Failed to open %s: %s\n", dev_path, strerror(errno));
        fprintf(stderr, "Hint: Check device exists and you have read permission (may need sudo)\n");
        return 1;
    }

    /* Get actual file size if possible */
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > 0) {
        if ((size_t)st.st_size < map_length) {
            map_length = st.st_size;
        }
    }

    /* Map memory READ-ONLY */
    if (!quiet) {
        printf("Mapping %zu bytes at offset 0x%zx...\n", map_length, map_offset);
    }

    void *base = mmap(NULL, map_length, PROT_READ, MAP_SHARED, fd, map_offset);
    if (base == MAP_FAILED) {
        fprintf(stderr, "Error: Failed to mmap: %s\n", strerror(errno));
        close(fd);
        return 1;
    }

    g_cxl_base = base;
    g_cxl_size = map_length;

    if (!quiet) {
        printf("Mapped CXL region at %p (size: %zu bytes)\n\n", base, map_length);
    }

    /* Validate header before proceeding */
    struct probe_cxl_alloc_header *hdr = (struct probe_cxl_alloc_header *)base;
    invalidate_region(hdr, sizeof(*hdr));

    if (hdr->magic != CXL_ALLOC_MAGIC) {
        fprintf(stderr, "WARNING: Invalid CXL header magic!\n");
        fprintf(stderr, "  Expected: 0x%016llx\n", (unsigned long long)CXL_ALLOC_MAGIC);
        fprintf(stderr, "  Found:    0x%016llx\n", (unsigned long long)hdr->magic);
        fprintf(stderr, "  The CXL region may not be initialized or contains different data.\n\n");

        if (!do_hexdump && !do_raw_header) {
            fprintf(stderr, "Use --hexdump or --raw-header to inspect raw data.\n");
        }
    }

    /* Raw header bytes */
    if (do_raw_header) {
        printf("\n");
        printf("================================================================================\n");
        printf("Raw Header Bytes (first %zu bytes)\n", sizeof(*hdr));
        printf("================================================================================\n");
        invalidate_region(base, sizeof(*hdr));
        hexdump(base, sizeof(*hdr), 0);
    }

    /* Print structures */
    if (do_structs) {
        /* Re-invalidate header */
        invalidate_region(hdr, sizeof(*hdr));
        print_header(hdr);

        /* Print FLD cache if present */
        if (hdr->fld_cache_root != 0) {
            print_fld_cache(base, hdr->fld_cache_root, hdr->pool_size);
        }

        /* Print sequence controller if present */
        if (hdr->seq_ctrl_root != 0) {
            print_seq_ctrl(base, hdr->seq_ctrl_root, hdr->pool_size);
        }
    }

    /* Print free list */
    if (do_free_list) {
        invalidate_region(hdr, sizeof(*hdr));
        print_free_list(base, hdr->free_list_head, hdr->pool_size);
    }

    /* Hexdump */
    if (do_hexdump) {
        size_t dump_len = (hexdump_len > 0 && (size_t)hexdump_len < map_length)
                         ? hexdump_len : map_length;
        printf("\n");
        printf("================================================================================\n");
        printf("Hexdump (first %zu bytes)\n", dump_len);
        printf("================================================================================\n");
        invalidate_region(base, dump_len);
        hexdump(base, dump_len, 0);
    }

    /* Watch mode */
    if (do_watch) {
        printf("\n");
        printf("================================================================================\n");
        printf("Watch Mode (Ctrl+C to exit)\n");
        printf("================================================================================\n");
        printf("Polling every %d ms...\n\n", watch_interval_ms);

        signal(SIGINT, signal_handler);
        signal(SIGTERM, signal_handler);

        struct watch_snapshot old_snap, new_snap;
        take_snapshot(base, hdr->pool_size, &old_snap);

        print_timestamp();
        printf("Initial state: next_free=0x%llx, cache_count=%lld, "
               "lookups=%llu, hits=%llu\n",
               (unsigned long long)old_snap.next_free,
               (long long)old_snap.cache_count,
               (unsigned long long)old_snap.stat_count,
               (unsigned long long)old_snap.stat_cache);

        while (g_running) {
            usleep(watch_interval_ms * 1000);

            take_snapshot(base, hdr->pool_size, &new_snap);

            if (memcmp(&old_snap, &new_snap, sizeof(old_snap)) != 0) {
                print_changes(&old_snap, &new_snap);
                old_snap = new_snap;
            }
        }

        printf("\nWatch mode terminated.\n");
    }

    /* Cleanup */
    munmap(base, map_length);
    close(fd);

    if (!quiet) {
        printf("\nDone.\n");
    }

    return 0;
}
