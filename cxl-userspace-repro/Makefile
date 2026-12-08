CC      ?= gcc
CFLAGS  ?= -g -O1 -Wall -Wextra -fsanitize=thread
LDFLAGS ?= -fsanitize=thread -lpthread

all: fld_two_writer_model

fld_two_writer_model: fld_two_writer_model.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

# F4 validation (docs/cxl-redesign/08): --fixed must be TSAN-clean with
# all invariants OK; --buggy must trip TSAN and/or the invariant checker
# (proves the model can catch the failure class).
check: fld_two_writer_model
	@echo "=== FIXED mode (must be clean) ==="
	./fld_two_writer_model --fixed 20000
	@echo "=== BUGGY mode (expected to trip; non-zero exit OK) ==="
	-./fld_two_writer_model --buggy 20000

clean:
	rm -f fld_two_writer_model

.PHONY: all check clean
