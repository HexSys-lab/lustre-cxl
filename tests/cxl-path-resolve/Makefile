CC      ?= cc

# Cross-MDT path-resolution probe (Phase 2 end-to-end).
# Links the installed liblustreapi on the client.
cxl_resolve_tool: cxl_resolve_tool.c
	$(CC) -O2 -Wall -o $@ $< -llustreapi

clean:
	rm -f cxl_resolve_tool

.PHONY: clean
