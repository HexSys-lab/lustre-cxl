# CXL S7 Probe - Shared Memory Reader for Lustre FID/FLD

A standalone user-space tool that runs on S7 (reader node, without Lustre installed) to inspect and monitor the CXL shared memory region that S6 (Lustre writer node) uses for FID/FLD metadata storage.

## Features

- **Read-Only Access**: Uses `O_RDONLY` and `PROT_READ` - completely safe
- **Structure Parsing**: Parses Lustre CXL data structures:
  - `cxl_alloc_header` - Pool metadata and root pointers
  - `fld_cache` - FID Location Database cache
  - `fld_cache_entry` - Individual cache entries
  - `lu_seq_range` - Sequence range metadata
- **Hexdump**: Raw memory inspection
- **Watch Mode**: Real-time change detection with timestamps
- **Cache Coherence**: Uses `clflushopt + lfence` for reading fresh data
- **Auto-Discovery**: Attempts to find DAX devices automatically

## Building

### On S7 (Linux x86_64)

```bash
cd tools/
make
```

Or manually:
```bash
gcc -O2 -Wall -o cxl_s7_probe cxl_s7_probe.c -lrt
```

### Debug Build

```bash
make debug
```

## Usage

### Basic Structure Inspection

```bash
# Auto-detect device and print structures
sudo ./cxl_s7_probe --structs

# Specify device explicitly
sudo ./cxl_s7_probe --dev /dev/dax0.0 --structs
```

### Hexdump

```bash
# Hexdump first 256 bytes
sudo ./cxl_s7_probe --hexdump

# Hexdump first 1KB
sudo ./cxl_s7_probe --hexdump --hexdump-len 1024

# Hexdump with offset
sudo ./cxl_s7_probe --hexdump --offset 0x100 --hexdump-len 256
```

### Watch Mode (Real-Time Monitoring)

```bash
# Watch for changes every 1 second
sudo ./cxl_s7_probe --watch

# Watch with faster polling (500ms)
sudo ./cxl_s7_probe --watch --interval 500

# Watch with structure output
sudo ./cxl_s7_probe --structs --watch
```

### Advanced Options

```bash
# Print raw header bytes
sudo ./cxl_s7_probe --raw-header

# Print free list details
sudo ./cxl_s7_probe --free-list

# Full inspection
sudo ./cxl_s7_probe --structs --free-list --hexdump --hexdump-len 512
```

### All Options

```
--dev <path>       CXL DAX device path (default: auto-detect or /dev/dax0.0)
--offset <bytes>   Start offset for mapping (default: 0)
--length <bytes>   Length to map (default: 2MB or auto-detect)
--structs          Parse and print known structures
--hexdump          Print hexdump of region
--hexdump-len <n>  Bytes to hexdump (default: 256)
--watch            Watch mode - poll for changes
--interval <ms>    Poll interval in milliseconds (default: 1000)
--raw-header       Print raw header bytes
--free-list        Print free list details
--quiet            Minimal output (errors only)
--help             Show help
```

## CXL Memory Layout

The tool parses the following CXL memory structures:

### Allocator Header (Offset 0x0)

```
+0x00: magic (8 bytes)            - 0xC71F1DA110C
+0x08: version (4 bytes)          - 1
+0x0C: _padding (4 bytes)
+0x10: next_free_offset (8 bytes) - Next allocation position
+0x18: free_list_head (8 bytes)   - First free block offset
+0x20: pool_size (8 bytes)        - Total pool size (usually 2MB)
+0x28: lock (4 bytes)             - Spinlock (0=unlocked)
+0x2C: _lock_padding (4 bytes)
+0x30: fld_cache_root (8 bytes)   - Offset to FLD cache
+0x38: seq_ctrl_root (8 bytes)    - Offset to sequence controller
```

### FLD Cache

```
fci_lock_raw          - rwlock state
fci_threshold         - Cache shrink threshold
fci_cache_size        - Maximum cache entries
fci_cache_count       - Current cache entry count
fci_lru               - LRU list head
fci_entries_head      - Sorted entries list head
fci_stat.fst_count    - Total lookup count
fci_stat.fst_cache    - Cache hit count
fci_name              - Cache name string
```

### FLD Cache Entry

```
fce_lru   - LRU list links
fce_list  - Sorted list links
fce_data  - OFFSET (not pointer) to lu_seq_range
```

### Sequence Range (lu_seq_range)

```
lsr_start  - Range start (FID sequence)
lsr_end    - Range end (exclusive)
lsr_index  - MDT/OST index
lsr_flags  - Type flags (MDT=0x0, OST=0x1, ANY=0x3)
```

## Validation Recipe

### Step 1: Start Lustre Test on S6

On S6 (with Lustre installed):
```bash
# Set up test filesystem
sudo MDSCOUNT=2 OSTCOUNT=1 FSTYPE=zfs /usr/lib64/lustre/tests/llmount.sh

# Run FLD-intensive test
./lustre/tests/auster -v sanity --only 1
```

### Step 2: Monitor on S7

On S7 (with probe tool):
```bash
# Initial inspection
sudo ./cxl_s7_probe --structs

# Watch for changes during test
sudo ./cxl_s7_probe --watch --interval 500
```

### Expected Changes During Lustre Activity

- `next_free_offset` increases as memory is allocated
- `fci_cache_count` changes as entries are added/removed
- `fci_stat.fst_count` increases with each FLD lookup
- `fci_stat.fst_cache` increases on cache hits
- New `fld_cache_entry` structures appear with sequence ranges

## Troubleshooting

### "Failed to open /dev/dax0.0"

- Check device exists: `ls -la /dev/dax*`
- Check permissions: need read access (may require sudo)
- Check if DAX device is configured: `cat /sys/bus/dax/devices/dax0.0/size`

### "Invalid CXL header magic"

- CXL region may not be initialized yet
- S6 may not have started Lustre with CXL enabled
- Use `--hexdump` to inspect raw bytes
- Verify physical address matches between S6 and S7

### Structure Layout Mismatch

- Tool assumes x86_64 Linux kernel without debug options
- If kernel has CONFIG_DEBUG_LOCK_ALLOC, rwlock_t is larger
- Use `--raw-header` and `--hexdump` to verify alignment

### No Changes Detected in Watch Mode

- Verify S6 is actively performing FLD operations
- Check that both nodes see the same physical memory
- Run `dmesg | grep CXL_FLD` on S6 for allocation logs

## Implementation Notes

### Cache Coherence

The tool uses explicit cache invalidation before each read:
```c
clflushopt %0   // Evict cache line
lfence          // Load fence - ensure fresh read
```

This is necessary because CXL.mem 1.0/1.1 devices may not provide full hardware cache coherence between nodes.

### Offset vs Pointer

In CXL memory, Lustre stores **offsets** (not pointers) in structures like `fce_data`. The probe tool converts:
```c
actual_ptr = cxl_base + stored_offset
```

### Safety

- Only `O_RDONLY` open flag
- Only `PROT_READ` mmap protection
- `clflushopt` only evicts from cache (doesn't write)
- No atomic operations that could modify memory

## License

GPL-2.0 (matching Lustre)
