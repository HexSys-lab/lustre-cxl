CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -msse2 -pthread

cxl_durable_bench: cxl_durable_bench.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f cxl_durable_bench

.PHONY: clean
