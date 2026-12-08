CC     ?= cc
CFLAGS ?= -O2 -Wall -pthread

statload: statload.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f statload

.PHONY: clean
