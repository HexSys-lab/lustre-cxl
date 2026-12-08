# Makefile for CXL S7 Probe Tools
#
# Build standalone tools for S7 (no Lustre dependency)

CC ?= gcc
CFLAGS = -O2 -Wall -Wextra -Wno-unused-parameter -std=gnu11
LDFLAGS = -lrt

# Debug build
DEBUG_CFLAGS = -O0 -g -DDEBUG -Wall -Wextra -std=gnu11

TARGETS = cxl_s7_probe cxl_simple_probe cxl_reset

.PHONY: all clean debug install help simple full reset

all: $(TARGETS)

# Simple probe - minimal, quick verification
cxl_simple_probe: cxl_simple_probe.c
	$(CC) $(CFLAGS) -o $@ $<
	@echo "Built: $@ (simple version)"

# Full probe - all features
cxl_s7_probe: cxl_s7_probe.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)
	@echo "Built: $@ (full version)"

# CXL reset tool - wipes CXL header to fix corruption
cxl_reset: cxl_reset.c
	$(CC) $(CFLAGS) -o $@ $<
	@echo "Built: $@ (CXL header reset tool)"

simple: cxl_simple_probe
	@echo "Run with: sudo ./cxl_simple_probe [/dev/dax0.0]"

full: cxl_s7_probe
	@echo "Run with: sudo ./cxl_s7_probe --help"

reset: cxl_reset
	@echo "Run with: sudo ./cxl_reset [/dev/dax0.0]"
	@echo "  -s, --show  : Show header without modifying"
	@echo "  -f, --force : Skip confirmation prompt"
	@echo "  -a, --all   : Zero entire 2MB region (fixes persistent hangs)"

dram: dram_probe
	@echo "Run with: ./dram_probe --all"
	@echo "  --status  : Allocator mode (CXL/DRAM/OBD)"
	@echo "  --verify  : Prove structures are DRAM/CXL backed"
	@echo "  --fld     : FLD cache entries"
	@echo "  --seq     : Sequence server/client state"

debug: cxl_s7_probe.c
	$(CC) $(DEBUG_CFLAGS) -o cxl_s7_probe_debug $< $(LDFLAGS)
	@echo "Built debug version: cxl_s7_probe_debug"

clean:
	rm -f $(TARGETS) cxl_s7_probe_debug

install: $(TARGETS)
	install -m 755 $(TARGETS) /usr/local/bin/
	@echo "Installed to /usr/local/bin/"

help:
	@echo "CXL Tools Build Options:"
	@echo "  make         - Build all tools"
	@echo "  make simple  - Build simple probe only (~150 lines)"
	@echo "  make full    - Build full probe only (~800 lines)"
	@echo "  make reset   - Build CXL reset tool (wipes header)"
	@echo "  make debug   - Build with debug symbols"
	@echo "  make clean   - Remove built files"
	@echo "  make install - Install to /usr/local/bin (needs root)"
	@echo ""
	@echo "Quick start:"
	@echo "  make simple && sudo ./cxl_simple_probe"
	@echo ""
	@echo "To fix CXL corruption/stale data:"
	@echo "  make reset && sudo ./cxl_reset --all --force"
