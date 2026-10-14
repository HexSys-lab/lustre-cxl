#pragma once

#include <linux/types.h>

/* Issue a full memory fence. */
static inline void memory_mfence(void) {
    __asm__ __volatile__("mfence" ::: "memory");
}

/* Issue a store fence. */
static inline void memory_sfence(void) {
    __asm__ __volatile__("sfence" ::: "memory");
}

/* Issue a load fence. */
static inline void memory_lfence(void) {
    __asm__ __volatile__("lfence" ::: "memory");
}

/* Flush the cachelines covered by the region using clflush. */
static inline void flush_region_internal(void *ptr, size_t size) {
    char *p = (char *)ptr;
    const size_t cache_line_size = 64;
    size_t i;
    for (i = 0; i < size; i += cache_line_size) {
        __asm__ __volatile__("clflush %0" : "+m" (*(volatile char *)(p + i)));
    }
}

/* Flush the region, then issue a store fence. */
static inline void flush_region_and_sfence(void *ptr, size_t size) {
    flush_region_internal(ptr, size);
	memory_sfence();
}

/* Flush reader cachelines, then issue lfence before subsequent loads. */
static inline void invalidate_region(void *ptr, size_t size) {
    char *p = (char *)ptr;
    const size_t cache_line_size = 64;
    size_t i;
    for (i = 0; i < size; i += cache_line_size) {
        __asm__ __volatile__("clflush %0" : "+m" (*(volatile char *)(p + i)));
    }
    __asm__ __volatile__("lfence" ::: "memory");
}

/* Flush the region, then issue a full memory fence. */
static inline void flush_region_and_mfence(void *ptr, size_t size) {
    flush_region_internal(ptr, size);
	memory_mfence();
}
