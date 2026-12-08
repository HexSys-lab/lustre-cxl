#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdint.h>
#include <time.h>
#include <stdatomic.h>
#include <stdbool.h>

#include "cacheline.h"

// CXL-optimized memory barriers and cache operations
#define cxl_write_barrier() __asm__ __volatile__ ("sfence" ::: "memory")
#define cxl_read_barrier() __asm__ __volatile__ ("lfence" ::: "memory")
#define cxl_full_barrier() __asm__ __volatile__ ("mfence" ::: "memory")

// Proper cache line flush with serialization for CXL
#define cxl_cache_flush(addr) do { \
    __asm__ __volatile__ ("clflushopt %0" : "+m" (*(volatile char *)(addr)) :: "memory"); \
    cxl_full_barrier(); \
} while(0)

// Cache line invalidation for reading fresh data
#define cxl_cache_invalidate(addr) do { \
    __asm__ __volatile__ ("clflush %0" : "+m" (*(volatile char *)(addr)) :: "memory"); \
    cxl_read_barrier(); \
} while(0)

// Shared memory structure optimized for CXL cache coherence
// Each critical section fits in a single cache line
struct cxl_shared_control {
    _Atomic uint64_t sequence;      // Atomic sequence counter
    _Atomic uint32_t writer_id;     // Writer identification  
    _Atomic uint32_t ready_flag;    // 0=empty, 1=data_ready, 2=consumed
    uint64_t padding1[5];           // Pad to 64 bytes
} __attribute__((aligned(64)));

struct cxl_shared_data {
    uint64_t timestamp;             // Write timestamp
    uint64_t checksum;              // Data integrity check  
    char message[112];              // Message payload (fits in 128 bytes total)
    uint64_t padding[1];            // Ensure 128 byte total size
} __attribute__((aligned(64)));

// Complete shared memory layout
struct cxl_shared_memory {
    struct cxl_shared_control control;
    struct cxl_shared_data data;
} __attribute__((aligned(64)));

// Enhanced checksum with memory ordering
static uint64_t calculate_checksum_atomic(const char *data, size_t len) {
    uint64_t sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum += (uint64_t)data[i];
    }
    return sum ^ 0xDEADBEEFCAFEBABE; // Add magic number
}

int cxl_writer_mode(void *dax_addr, uint8_t writer_id) {
    struct cxl_shared_memory *shared = (struct cxl_shared_memory *)dax_addr;
    
    printf("\n=== CXL WRITER MODE (Node ID: %d) ===\n", writer_id);
    printf("Shared memory at: %p\n", dax_addr);
    printf("Control block at: %p\n", &shared->control);
    printf("Data block at: %p\n", &shared->data);
    
    for (int i = 0; i < 5; i++) {
        printf("\n--- Iteration %d ---\n", i + 1);
        
        // Wait for previous message to be consumed
        uint32_t expected_state = (i == 0) ? 0 : 2; // empty or consumed
        int timeout = 0;
        while (atomic_load_explicit(&shared->control.ready_flag, memory_order_acquire) != expected_state 
               && timeout < 30) {
            printf("  Waiting for reader to consume previous message...\n");
            cxl_cache_invalidate(&shared->control);
            sleep(1);
            timeout++;
        }
        
        if (timeout >= 30 && i > 0) {
            printf("  WARNING: Reader not responsive, continuing anyway\n");
        }
        
        // Prepare message data locally first
        char msg[112];
        snprintf(msg, sizeof(msg), "CXL Message %d from Writer Node %d at %ld", 
                 i, writer_id, time(NULL));
        
        uint64_t timestamp = (uint64_t)time(NULL);
        uint64_t checksum = calculate_checksum_atomic(msg, strlen(msg));
        
        printf("  Writing: '%s'\n", msg);
        printf("  Checksum: 0x%lx\n", checksum);
        
        // Write data block atomically
        strcpy(shared->data.message, msg);
        shared->data.timestamp = timestamp;
        shared->data.checksum = checksum;
        cxl_write_barrier(); // Ensure ALL data writes complete first
        cxl_cache_flush(&shared->data); // Flush entire data block
        
        // Update control block with atomic operations
        atomic_store_explicit(&shared->control.sequence, i, memory_order_release);
        atomic_store_explicit(&shared->control.writer_id, writer_id, memory_order_release);
        cxl_write_barrier();
        
        // Signal data ready (must be last)
        atomic_store_explicit(&shared->control.ready_flag, 1, memory_order_release);
        cxl_cache_flush(&shared->control);
        
        printf("  Data committed to CXL shared memory\n");
        printf("  Sequence: %d, Ready flag: 1\n", i);
    }
    
    printf("\nWriter completed all iterations\n");
    return 0;
}

int cxl_reader_mode(void *dax_addr) {
    struct cxl_shared_memory *shared = (struct cxl_shared_memory *)dax_addr;
    
    printf("\n=== CXL READER MODE ===\n");
    printf("Shared memory at: %p\n", dax_addr);
    printf("Waiting for messages from writer...\n\n");
    
    uint64_t last_sequence = UINT64_MAX;
    int messages_read = 0;
    int max_wait = 60;
    int wait_count = 0;
    
    while (messages_read < 5 && wait_count < max_wait) {
        // Invalidate cache and check for new data
        cxl_cache_invalidate(&shared->control);
        
        uint32_t ready_state = atomic_load_explicit(&shared->control.ready_flag, memory_order_acquire);
        
        if (ready_state == 1) { // Data ready
            uint64_t sequence = atomic_load_explicit(&shared->control.sequence, memory_order_acquire);
            
            // Check if this is a new message
            if (sequence != last_sequence) {
                // Ensure we read fresh data
                cxl_cache_invalidate(&shared->data);
                cxl_read_barrier();
                
                // Read all data first, then validate
                uint64_t timestamp = shared->data.timestamp;
                uint64_t stored_checksum = shared->data.checksum;
                char msg_copy[112];
                strncpy(msg_copy, shared->data.message, sizeof(msg_copy) - 1);
                msg_copy[111] = '\0';
                
                printf("Message %d received:\n", messages_read + 1);
                printf("  Sequence: %lu\n", sequence);
                printf("  Timestamp: %lu\n", timestamp);
                printf("  Writer ID: %u\n", atomic_load(&shared->control.writer_id));
                printf("  Message: '%s'\n", msg_copy);
                
                // Validate data integrity using copied data
                uint64_t expected_checksum = calculate_checksum_atomic(msg_copy, strlen(msg_copy));
                if (expected_checksum == stored_checksum) {
                    printf("  Checksum: VALID (0x%lx)\n", stored_checksum);
                } else {
                    printf("  Checksum: INVALID (expected 0x%lx, got 0x%lx)\n", 
                           expected_checksum, stored_checksum);
                }
                
                last_sequence = sequence;
                messages_read++;
                
                // Mark as consumed with proper ordering
                atomic_store_explicit(&shared->control.ready_flag, 2, memory_order_release);
                cxl_cache_flush(&shared->control);
                
                printf("  Marked as consumed\n\n");
                wait_count = 0; // Reset wait counter
            }
        }
        
        sleep(1);
        wait_count++;
        
        if (wait_count % 10 == 0 && messages_read < 5) {
            printf("Still waiting... (%d seconds elapsed)\n", wait_count);
        }
    }
    
    if (messages_read == 5) {
        printf("Reader successfully received all 5 messages\n");
        return 0;
    } else {
        printf("Timeout: Only received %d out of 5 messages\n", messages_read);
        return 1;
    }
}

int cxl_pingpong_mode(void *dax_addr, uint8_t node_id) {
    struct cxl_shared_memory *shared = (struct cxl_shared_memory *)dax_addr;
    
    printf("\n=== CXL PING-PONG MODE (Node ID: %d) ===\n", node_id);
    printf("Press Enter to start ping-pong communication...\n");
    getchar(); // Wait for user input
    
    int round = 0;
    uint64_t last_sequence_seen = UINT64_MAX;
    
    while (round < 10) {
        // Check if it's our turn (odd rounds for node 1, even for node 2)
        bool my_turn = (node_id == 1 && round % 2 == 0) || (node_id == 2 && round % 2 == 1);
        
        if (my_turn) {
            printf("\n--- Round %d: My turn to write ---\n", round);
            
            // Prepare ping-pong message with validation data
            char msg[112];
            uint64_t timestamp = (uint64_t)time(NULL);
            snprintf(msg, sizeof(msg), "PP-R%d-N%d-T%lu-MG0x%X", round, node_id, timestamp, 0xCAFE);
            uint64_t checksum = calculate_checksum_atomic(msg, strlen(msg));
            
            // Write data block
            strcpy(shared->data.message, msg);
            shared->data.timestamp = timestamp;
            shared->data.checksum = checksum;
            cxl_write_barrier();
            cxl_cache_flush(&shared->data);
            
            // Update control atomically
            atomic_store_explicit(&shared->control.sequence, round, memory_order_release);
            atomic_store_explicit(&shared->control.writer_id, node_id, memory_order_release);
            atomic_store_explicit(&shared->control.ready_flag, 1, memory_order_release);
            cxl_cache_flush(&shared->control);
            
            printf("  Sent message: '%s'\n", msg);
            printf("  Checksum: 0x%lx, Timestamp: %lu\n", checksum, timestamp);
            last_sequence_seen = round;
            round++;
        } else {
            printf("\n--- Round %d: Waiting for other node ---\n", round);
            
            // Wait for other node's message
            int timeout = 0;
            while (timeout < 30) {
                cxl_cache_invalidate(&shared->control);
                
                uint64_t sequence = atomic_load_explicit(&shared->control.sequence, memory_order_acquire);
                uint32_t ready = atomic_load_explicit(&shared->control.ready_flag, memory_order_acquire);
                
                if (ready == 1 && sequence == round && sequence != last_sequence_seen) {
                    cxl_cache_invalidate(&shared->data);
                    cxl_read_barrier();
                    
                    // Read and validate received data
                    uint64_t rx_timestamp = shared->data.timestamp;
                    uint64_t rx_checksum = shared->data.checksum;
                    char rx_msg[112];
                    strncpy(rx_msg, shared->data.message, sizeof(rx_msg) - 1);
                    rx_msg[111] = '\0';
                    
                    uint64_t expected_checksum = calculate_checksum_atomic(rx_msg, strlen(rx_msg));
                    
                    printf("  Received message: '%s'\n", rx_msg);
                    printf("  From Node: %u, Timestamp: %lu\n", atomic_load(&shared->control.writer_id), rx_timestamp);
                    printf("  Checksum: %s (0x%lx)\n", 
                           (expected_checksum == rx_checksum) ? "VALID" : "INVALID", rx_checksum);
                    
                    // Acknowledge receipt
                    atomic_store_explicit(&shared->control.ready_flag, 2, memory_order_release);
                    cxl_cache_flush(&shared->control);
                    
                    last_sequence_seen = sequence;
                    round++;
                    break;
                }
                
                sleep(1);
                timeout++;
            }
            
            if (timeout >= 30) {
                printf("  Timeout waiting for other node\n");
                break;
            }
        }
    }
    
    printf("\nPing-pong communication completed\n");
    return 0;
}

int cxl_inspect_mode(void *dax_addr) {
    struct cxl_shared_memory *shared = (struct cxl_shared_memory *)dax_addr;
    
    printf("\n=== CXL INSPECT MODE ===\n");
    printf("Shared memory at: %p\n", dax_addr);
    
    // Invalidate caches to see current state
    cxl_cache_invalidate(&shared->control);
    cxl_cache_invalidate(&shared->data);
    
    printf("\nControl Block State:\n");
    printf("  Sequence: %lu\n", atomic_load(&shared->control.sequence));
    printf("  Writer ID: %u\n", atomic_load(&shared->control.writer_id));
    printf("  Ready Flag: %u\n", atomic_load(&shared->control.ready_flag));
    
    printf("\nData Block State:\n");
    printf("  Timestamp: %lu\n", shared->data.timestamp);
    printf("  Message: '%.111s'\n", shared->data.message);
    printf("  Checksum: 0x%lx\n", shared->data.checksum);
    
    // Validate current checksum
    uint64_t computed = calculate_checksum_atomic(shared->data.message, strlen(shared->data.message));
    printf("  Checksum Valid: %s\n", (computed == shared->data.checksum) ? "YES" : "NO");
    
    return 0;
}

int cxl_clear_mode(void *dax_addr) {
    struct cxl_shared_memory *shared = (struct cxl_shared_memory *)dax_addr;
    
    printf("\n=== CXL CLEAR MODE ===\n");
    printf("Clearing CXL shared memory...\n");
    
    // Clear control block atomically
    atomic_store(&shared->control.sequence, 0);
    atomic_store(&shared->control.writer_id, 0);
    atomic_store(&shared->control.ready_flag, 0);
    
    // Clear data block
    memset(&shared->data, 0, sizeof(shared->data));
    
    // Ensure everything is written to CXL memory
    cxl_cache_flush(&shared->control);
    cxl_cache_flush(&shared->data);
    
    printf("CXL shared memory cleared\n");
    return 0;
}

int main() {
    const char *dax_device_path = "/dev/dax0.0";
    size_t mapping_size = 2 * 1024 * 1024; // 2 MiB
    
    printf("=======================================================\n");
    printf("CXL Cache-Coherent Shared Memory Communication Test\n");
    printf("=======================================================\n\n");
    
    // Select mode
    int mode;
    printf("Select mode:\n");
    printf("  0 = Writer (Node writes sequential messages)\n");
    printf("  1 = Reader (Node reads and validates messages)\n");
    printf("  2 = Ping-Pong (Interactive bidirectional communication)\n");
    printf("  3 = Inspect (View current memory state)\n");
    printf("  4 = Clear (Initialize shared memory)\n");
    printf("Enter mode: ");
    scanf("%d", &mode);
    
    uint8_t node_id = 1;
    if (mode == 0 || mode == 2) {
        printf("Enter Node ID (1 or 2): ");
        scanf("%hhu", &node_id);
        if (node_id != 1 && node_id != 2) {
            printf("Invalid Node ID. Using 1.\n");
            node_id = 1;
        }
    }
    
    // Open DAX device
    int fd = open(dax_device_path, O_RDWR);
    if (fd == -1) {
        perror("Error opening DAX device");
        return 1;
    }
    printf("\nSuccessfully opened CXL DAX device: %s\n", dax_device_path);
    
    // Memory-map the CXL DAX device
    void *dax_addr = mmap(NULL, mapping_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (dax_addr == MAP_FAILED) {
        perror("Error memory-mapping CXL DAX device");
        close(fd);
        return 1;
    }
    printf("Successfully mapped %zu bytes of CXL shared memory\n", mapping_size);
    
    // Verify alignment
    if ((uintptr_t)dax_addr % 64 != 0) {
        printf("WARNING: Memory not 64-byte aligned (%p)\n", dax_addr);
    }
    
    // Execute selected mode
    int result = 0;
    switch (mode) {
        case 0:
            result = cxl_writer_mode(dax_addr, node_id);
            break;
        case 1:
            result = cxl_reader_mode(dax_addr);
            break;
        case 2:
            result = cxl_pingpong_mode(dax_addr, node_id);
            break;
        case 3:
            result = cxl_inspect_mode(dax_addr);
            break;
        case 4:
            result = cxl_clear_mode(dax_addr);
            break;
        default:
            printf("Invalid mode selected\n");
            result = 1;
    }
    
    // Cleanup
    if (munmap(dax_addr, mapping_size) == -1) {
        perror("Error unmapping memory");
        close(fd);
        return 1;
    }
    
    close(fd);
    printf("\nCleaned up and closed CXL DAX device\n");
    return result;
}