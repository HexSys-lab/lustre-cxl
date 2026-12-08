/*
 * Simple CXL Probe for S7 - Verifies Lustre CXL Shared Memory
 *
 * A minimal read-only tool to check if S6's Lustre is using CXL memory.
 *
 * Build:  gcc -O2 -Wall -o cxl_simple_probe cxl_simple_probe.c
 * Usage:  sudo ./cxl_simple_probe [/dev/dax0.0]
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <ctype.h>

/* Lustre CXL constants */
#define CXL_ALLOC_MAGIC   0xC71F1DA110CULL
#define CXL_ALLOC_VERSION 1
#define MAP_SIZE          (4 * 1024 * 1024)  /* 4MB - enough for header + data */

/* Cache line invalidation for reading fresh data */
static inline void invalidate(volatile void *ptr, size_t size) {
    volatile char *p = (volatile char *)ptr;
    for (size_t i = 0; i < size; i += 64) {
        __asm__ __volatile__("clflushopt %0" : "+m" (*(p + i)));
    }
    __asm__ __volatile__("lfence" ::: "memory");
}

/* CXL Allocator Header (offset 0) */
struct cxl_header {
    uint64_t magic;
    uint32_t version;
    uint32_t _pad;
    uint64_t next_free;
    uint64_t free_list;
    uint64_t pool_size;
    int32_t  lock;
    uint32_t _pad2;
    uint64_t fld_cache_root;
    uint64_t seq_ctrl_root;
} __attribute__((packed));

/* Sequence Range */
struct seq_range {
    uint64_t start;
    uint64_t end;
    uint32_t index;
    uint32_t flags;
} __attribute__((packed));

/* FLD Stats */
struct fld_stats {
    uint64_t count;
    uint64_t cache_hits;
} __attribute__((packed));

/* Print hexdump of n bytes */
void hexdump(const void *data, size_t n, size_t offset) {
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i += 16) {
        printf("  %04zx: ", offset + i);
        for (size_t j = 0; j < 16 && i + j < n; j++)
            printf("%02x ", p[i + j]);
        printf(" |");
        for (size_t j = 0; j < 16 && i + j < n; j++)
            printf("%c", isprint(p[i + j]) ? p[i + j] : '.');
        printf("|\n");
    }
}

int main(int argc, char **argv) {
    const char *dev = (argc > 1) ? argv[1] : "/dev/dax0.0";

    printf("=== CXL Simple Probe ===\n");
    printf("Device: %s\n\n", dev);

    /* Open read-only */
    int fd = open(dev, O_RDONLY);
    if (fd < 0) {
        perror("open");
        return 1;
    }

    /* Map read-only */
    void *base = mmap(NULL, MAP_SIZE, PROT_READ, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return 1;
    }

    printf("Mapped at %p\n\n", base);

    /* Read and validate header */
    struct cxl_header *hdr = (struct cxl_header *)base;
    invalidate(hdr, sizeof(*hdr));

    printf("--- CXL Header ---\n");
    printf("Magic:      0x%llx %s\n",
           (unsigned long long)hdr->magic,
           hdr->magic == CXL_ALLOC_MAGIC ? "(VALID)" : "(INVALID!)");
    printf("Version:    %u %s\n",
           hdr->version,
           hdr->version == CXL_ALLOC_VERSION ? "(OK)" : "(unexpected)");
    printf("Pool size:  %llu bytes (%.2f MB)\n",
           (unsigned long long)hdr->pool_size,
           hdr->pool_size / (1024.0 * 1024.0));
    printf("Next free:  0x%llx (%llu bytes used)\n",
           (unsigned long long)hdr->next_free,
           (unsigned long long)hdr->next_free);
    printf("Lock:       %d (%s)\n", hdr->lock, hdr->lock ? "LOCKED" : "unlocked");
    printf("FLD cache:  0x%llx\n", (unsigned long long)hdr->fld_cache_root);
    printf("Seq ctrl:   0x%llx\n", (unsigned long long)hdr->seq_ctrl_root);

    /* Verify magic */
    if (hdr->magic != CXL_ALLOC_MAGIC) {
        printf("\n*** CXL NOT INITIALIZED or WRONG REGION ***\n");
        printf("\nFirst 64 bytes:\n");
        hexdump(base, 64, 0);
        goto done;
    }

    printf("\n*** CXL IS ACTIVE - Lustre using shared memory ***\n");

    /* Show utilization */
    if (hdr->pool_size > 0) {
        double pct = 100.0 * hdr->next_free / hdr->pool_size;
        printf("Utilization: %.2f%% (%llu / %llu bytes)\n",
               pct, (unsigned long long)hdr->next_free,
               (unsigned long long)hdr->pool_size);
    }

    /* Parse Sequence Controller if present */
    if (hdr->seq_ctrl_root && hdr->seq_ctrl_root < hdr->pool_size) {
        struct seq_range *sr = (struct seq_range *)((char *)base + hdr->seq_ctrl_root);
        invalidate(sr, sizeof(*sr));

        printf("\n--- Sequence Controller (offset 0x%llx) ---\n",
               (unsigned long long)hdr->seq_ctrl_root);
        printf("Range:  0x%llx - 0x%llx\n",
               (unsigned long long)sr->start, (unsigned long long)sr->end);
        printf("Index:  %u\n", sr->index);
        printf("Type:   %s (%u)\n",
               (sr->flags & 0x3) == 0 ? "MDT" :
               (sr->flags & 0x3) == 1 ? "OST" : "ANY",
               sr->flags);
    }

    /* Parse FLD Cache header if present */
    if (hdr->fld_cache_root && hdr->fld_cache_root < hdr->pool_size) {
        /*
         * FLD Cache layout (approximate, depends on kernel config):
         *   +0x00: rwlock_t (4-8 bytes)
         *   +0x08: threshold (int)
         *   +0x0c: cache_size (int)
         *   +0x10: cache_count (int)
         *   ... list_heads ...
         *   +0x38: fld_stats (16 bytes)
         *   +0x48: name[80]
         *
         * We'll read key fields at known offsets.
         */
        char *cache = (char *)base + hdr->fld_cache_root;
        invalidate(cache, 256);

        printf("\n--- FLD Cache (offset 0x%llx) ---\n",
               (unsigned long long)hdr->fld_cache_root);

        /* Read integers at expected offsets */
        int32_t threshold   = *(int32_t *)(cache + 0x08);
        int32_t cache_size  = *(int32_t *)(cache + 0x0c);
        int32_t cache_count = *(int32_t *)(cache + 0x10);

        printf("Threshold:   %d\n", threshold);
        printf("Cache size:  %d\n", cache_size);
        printf("Cache count: %d\n", cache_count);

        /* Stats are after the list_heads - try offset 0x38 */
        struct fld_stats *stats = (struct fld_stats *)(cache + 0x38);
        invalidate(stats, sizeof(*stats));

        printf("Lookups:     %llu\n", (unsigned long long)stats->count);
        printf("Cache hits:  %llu\n", (unsigned long long)stats->cache_hits);
        if (stats->count > 0) {
            printf("Hit rate:    %.1f%%\n",
                   100.0 * stats->cache_hits / stats->count);
        }

        /* Name is at offset 0x48 */
        char *name = cache + 0x48;
        printf("Name:        \"%.40s\"\n", name);

        /* Show raw bytes for debugging */
        printf("\nRaw FLD cache bytes:\n");
        hexdump(cache, 128, hdr->fld_cache_root);
    }

    printf("\n--- Summary ---\n");
    printf("CXL Status: ACTIVE\n");
    printf("S6 Lustre is using CXL shared memory for FID/FLD metadata.\n");

done:
    munmap(base, MAP_SIZE);
    close(fd);
    return 0;
}
