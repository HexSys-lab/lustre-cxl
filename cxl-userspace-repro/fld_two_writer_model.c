/*
 * fld_two_writer_model.c — userspace model of the Lustre-CXL FLD
 * two-writer protocol (docs/cxl-redesign/08-write-coordination-target.md,
 * fix F4).
 *
 * Models, per "node" (thread group):
 *   - the seq_ctrl_root cursor advance (super-sequence reservation),
 *   - the shared FLD offset-linked chain insert + range-merge fixup,
 *   - the gate -> grant -> TAS writer stack (TraCT §4.2),
 *   - the seqcount reader protocol (TraCT §4.3).
 *
 * Two modes:
 *
 *   --buggy   pre-fix kernel shape:
 *               * cursor advance = plain (non-atomic) read-modify-write,
 *                 modelling the cross-host CAS that is NOT atomic between
 *                 hosts on non-coherent CXL (probe: 28-50% lost CAS);
 *               * insert = unlocked find-position walk, per-mutation
 *                 grant holds, fixup outside the splice's hold.
 *             EXPECTED: TSAN reports a data race on the cursor, and the
 *             end-of-run invariant checker reports overlapping reserved
 *             ranges and/or chain invariant violations.
 *
 *   --fixed   post-fix kernel shape (F1+F3):
 *               * cursor advance under one grant hold;
 *               * whole insert (walk + splice + fixup) under one grant
 *                 hold + one seqcount writer bracket.
 *             EXPECTED: TSAN-clean, all invariants pass.
 *
 * The grant handshake uses seq_cst C11 atomics, so TSAN establishes
 * happens-before through the ownership word exactly the way the kernel
 * relies on flush/invalidate + the grant protocol.  Chain fields are
 * accessed with relaxed atomics on both sides (modelling the kernel's
 * READ_ONCE/WRITE_ONCE + invalidate/flush discipline) so that the only
 * TSAN-visible races are the ones the model intends to expose.
 *
 * Build:  make            (requires gcc/clang with -fsanitize=thread)
 * Run:    ./fld_two_writer_model --fixed  [iters]   -> must be clean
 *         ./fld_two_writer_model --buggy  [iters]   -> must trip
 */

#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NNODES		2	/* writer "nodes" (hosts) */
#define NREADERS	2	/* lock-free readers */
#define OWNER_FREE	0xffffffffu
#define SUPER_WIDTH	1024	/* seq IDs per super-sequence */
/*
 * Bump allocator, no reuse (models the kernel's Patch-7F quarantine):
 * needs >= NNODES * iters entries.  resv_log bounds iters at 1<<20
 * per node (enforced in main()).
 */
#define POOL_CAP	(1u << 21)
#define MAX_CHAIN	(POOL_CAP + 16)
#define SEQ_SPACE_END	(1ull << 40)

static int opt_buggy;
static unsigned long opt_iters = 20000;

/* ---------------------------------------------------------------- *
 * "CXL arena": the shared state two hosts would map.
 * ---------------------------------------------------------------- */

/* fld_cache_entry, payload inlined (fce_data dereference elided —
 * the interleaving failure mode does not depend on the indirection). */
struct entry {
	_Atomic uint64_t start;
	_Atomic uint64_t end;
	_Atomic uint32_t index;		/* owning node of the range  */
	_Atomic uint32_t next;		/* chain offset, 0 = end     */
	_Atomic uint32_t in_use;
};

struct grant_table {			/* TraCT §4.2 */
	_Atomic uint32_t req[NNODES];
	_Atomic uint32_t owner;
};

static struct {
	/* seq_ctrl_root cursor.  "nc_" = intentionally non-coherent in
	 * buggy mode: plain (racy) accesses model a cross-host CAS that
	 * is not atomic between hosts. */
	uint64_t nc_cursor;			/* buggy-mode cursor   */
	_Atomic uint64_t cursor;		/* fixed-mode cursor   */

	_Atomic uint32_t chain_head;		/* FLD chain head off  */
	struct entry pool[POOL_CAP];		/* offset = index + 1  */
	_Atomic uint32_t pool_next;

	struct grant_table grant;
	_Atomic uint32_t tas;			/* tier-3 TAS byte     */
	_Atomic uint64_t epoch;			/* §4.3 seqcount       */
} arena;

/* per-node tier-1 DRAM gate */
static pthread_mutex_t gate[NNODES];

/* ---------------------------------------------------------------- *
 * Diagnostics (mirrors fld_grant_stats / fld_insert_stats)
 * ---------------------------------------------------------------- */
static _Atomic unsigned long stat_grant_handoff, stat_grant_claim_free;
static _Atomic unsigned long stat_inserts, stat_fixup_merges,
	stat_fixup_deletes, stat_reader_retries, stat_reader_fallbacks,
	stat_alloc[NNODES];

/* per-node log of reserved [start,end) for the overlap invariant */
struct resv { uint64_t start, end; };
static struct resv resv_log[NNODES][1 << 20];
static unsigned long resv_n[NNODES];

/* ---------------------------------------------------------------- *
 * TraCT §4.2 grant: gate -> grant -> TAS  (faithful shape)
 * ---------------------------------------------------------------- */
static void domain_lock(unsigned node)
{
	pthread_mutex_lock(&gate[node]);

	atomic_store(&arena.grant.req[node], 1);
	for (;;) {
		uint32_t owner = atomic_load(&arena.grant.owner);

		if (owner == node) {
			atomic_fetch_add(&stat_grant_handoff, 1);
			break;
		}
		if (owner == OWNER_FREE) {
			uint32_t f = OWNER_FREE;

			if (atomic_compare_exchange_strong(&arena.grant.owner,
							   &f, node)) {
				atomic_fetch_add(&stat_grant_claim_free, 1);
				break;
			}
		}
	}
	atomic_store(&arena.grant.req[node], 0);

	/* tier-3 TAS backstop */
	while (atomic_exchange(&arena.tas, 1))
		;
}

static void domain_unlock(unsigned node)
{
	unsigned k;

	atomic_store(&arena.tas, 0);

	/* rotating-fairness handoff */
	for (k = 1; k < NNODES; k++) {
		unsigned n = (node + k) % NNODES;

		if (atomic_load(&arena.grant.req[n])) {
			atomic_store(&arena.grant.owner, n);
			goto out;
		}
	}
	atomic_store(&arena.grant.owner, OWNER_FREE);
out:
	pthread_mutex_unlock(&gate[node]);
}

/* §4.3 writer bracket */
static void writer_enter(void) { atomic_fetch_add(&arena.epoch, 1); }
static void writer_exit(void)  { atomic_fetch_add(&arena.epoch, 1); }

/* ---------------------------------------------------------------- *
 * Cursor advance (super-sequence reservation)
 * ---------------------------------------------------------------- */
static int cursor_advance(unsigned node, uint64_t *out_start,
			  uint64_t *out_end)
{
	uint64_t old, new;

	if (opt_buggy) {
		/*
		 * Pre-F1 shape: cross-host "CAS".  Between two hosts on
		 * non-coherent CXL the compare-and-swap degenerates to a
		 * plain read-modify-write of each host's cached line —
		 * modelled here literally.  TSAN flags this; the resv_log
		 * overlap check catches the resulting duplicate ranges.
		 */
		old = arena.nc_cursor;		/* racy read  */
		new = old + SUPER_WIDTH;
		arena.nc_cursor = new;		/* racy write */
	} else {
		/* F1: advance under the FLD domain lock. */
		domain_lock(node);
		old = atomic_load_explicit(&arena.cursor,
					   memory_order_relaxed);
		new = old + SUPER_WIDTH;
		atomic_store_explicit(&arena.cursor, new,
				      memory_order_relaxed);
		domain_unlock(node);
	}

	if (new > SEQ_SPACE_END)
		return -1;

	*out_start = old;
	*out_end = new;

	resv_log[node][resv_n[node]] =
		(struct resv){ .start = old, .end = new };
	resv_n[node]++;
	atomic_fetch_add(&stat_alloc[node], 1);
	return 0;
}

/* ---------------------------------------------------------------- *
 * FLD chain ops (offset-linked, sorted by start)
 * ---------------------------------------------------------------- */
#define E(off)	(&arena.pool[(off) - 1])

static uint32_t entry_alloc(void)
{
	uint32_t idx = atomic_fetch_add(&arena.pool_next, 1);

	if (idx >= POOL_CAP) {
		fprintf(stderr, "entry pool exhausted\n");
		exit(2);
	}
	atomic_store(&arena.pool[idx].in_use, 1);
	return idx + 1;
}

static void chain_splice_after(uint32_t prev, uint32_t off)
{
	if (prev == 0) {
		atomic_store_explicit(&E(off)->next,
			atomic_load_explicit(&arena.chain_head,
					     memory_order_relaxed),
			memory_order_relaxed);
		atomic_store_explicit(&arena.chain_head, off,
				      memory_order_relaxed);
	} else {
		atomic_store_explicit(&E(off)->next,
			atomic_load_explicit(&E(prev)->next,
					     memory_order_relaxed),
			memory_order_relaxed);
		atomic_store_explicit(&E(prev)->next, off,
				      memory_order_relaxed);
	}
}

static void chain_unlink_after(uint32_t prev, uint32_t off)
{
	uint32_t nxt = atomic_load_explicit(&E(off)->next,
					    memory_order_relaxed);

	if (prev == 0)
		atomic_store_explicit(&arena.chain_head, nxt,
				      memory_order_relaxed);
	else
		atomic_store_explicit(&E(prev)->next, nxt,
				      memory_order_relaxed);
	atomic_store_explicit(&E(off)->in_use, 0, memory_order_relaxed);
}

/*
 * fld_fix_new_list analogue: merge adjacent same-index ranges and kill
 * duplicates, restarting after every mutation (the multi-step
 * invariant-restoring pass that the Apr-23 interleave broke).
 *
 * Caller holds the domain in fixed mode; in buggy mode each mutation
 * takes its own hold (per-mutation locking, pre-F3 shape).
 */
static void fixup(unsigned node)
{
restart:
	{
		uint32_t prev = 0;
		uint32_t cur = atomic_load_explicit(&arena.chain_head,
						    memory_order_relaxed);
		unsigned long steps = 0;

		while (cur) {
			uint32_t nxt = atomic_load_explicit(&E(cur)->next,
							memory_order_relaxed);
			if (++steps > MAX_CHAIN) {
				fprintf(stderr,
					"FIXUP: chain cycle detected\n");
				exit(3);
			}
			if (!nxt)
				break;

			uint64_t c_end = atomic_load_explicit(&E(cur)->end,
							memory_order_relaxed);
			uint64_t n_start = atomic_load_explicit(
				&E(nxt)->start, memory_order_relaxed);
			uint32_t c_idx = atomic_load_explicit(&E(cur)->index,
							memory_order_relaxed);
			uint32_t n_idx = atomic_load_explicit(&E(nxt)->index,
							memory_order_relaxed);

			/* merge adjacent same-index: extend next down,
			 * delete cur — two separate mutations, exactly the
			 * window the kernel fixup exposes. */
			if (c_end == n_start && c_idx == n_idx) {
				if (opt_buggy)
					domain_lock(node);
				atomic_store_explicit(&E(nxt)->start,
					atomic_load_explicit(&E(cur)->start,
						memory_order_relaxed),
					memory_order_relaxed);
				if (opt_buggy) {
					domain_unlock(node);
					domain_lock(node);
				}
				chain_unlink_after(prev, cur);
				if (opt_buggy)
					domain_unlock(node);
				atomic_fetch_add(&stat_fixup_merges, 1);
				atomic_fetch_add(&stat_fixup_deletes, 1);
				goto restart;
			}

			/* kill exact duplicates */
			if (atomic_load_explicit(&E(cur)->start,
						 memory_order_relaxed) ==
				n_start &&
			    c_end == atomic_load_explicit(&E(nxt)->end,
						memory_order_relaxed)) {
				if (opt_buggy)
					domain_lock(node);
				chain_unlink_after(prev, cur);
				if (opt_buggy)
					domain_unlock(node);
				atomic_fetch_add(&stat_fixup_deletes, 1);
				goto restart;
			}

			prev = cur;
			cur = nxt;
		}
	}
}

/*
 * fld_cache_insert_nolock analogue.
 */
static void fld_insert(unsigned node, uint64_t start, uint64_t end)
{
	uint32_t off = entry_alloc();

	atomic_store_explicit(&E(off)->start, start, memory_order_relaxed);
	atomic_store_explicit(&E(off)->end, end, memory_order_relaxed);
	atomic_store_explicit(&E(off)->index, node, memory_order_relaxed);
	atomic_store_explicit(&E(off)->next, 0, memory_order_relaxed);

	if (!opt_buggy) {
		/* F3: walk + splice + fixup under ONE hold + bracket. */
		domain_lock(node);
		writer_enter();
	}

	/* find-position walk (buggy mode: UNLOCKED — pre-F3 shape) */
	{
		uint32_t prev = 0;
		uint32_t cur = atomic_load_explicit(&arena.chain_head,
						    memory_order_relaxed);
		unsigned long steps = 0;

		while (cur) {
			if (++steps > MAX_CHAIN) {
				fprintf(stderr,
					"INSERT: chain cycle detected\n");
				exit(3);
			}
			if (end <= atomic_load_explicit(&E(cur)->start,
						memory_order_relaxed))
				break;
			prev = cur;
			cur = atomic_load_explicit(&E(cur)->next,
						   memory_order_relaxed);
		}

		if (opt_buggy) {
			/* pre-F3: splice under its own (too-late) hold —
			 * prev may already be stale. */
			domain_lock(node);
			writer_enter();
			chain_splice_after(prev, off);
			writer_exit();
			domain_unlock(node);
		} else {
			chain_splice_after(prev, off);
		}
	}

	fixup(node);

	if (!opt_buggy) {
		writer_exit();
		domain_unlock(node);
	}
	atomic_fetch_add(&stat_inserts, 1);
}

/* ---------------------------------------------------------------- *
 * Reader: §4.3 seqcount fast path with locked fallback
 * ---------------------------------------------------------------- */
static _Atomic int stop_readers;

static void *reader_main(void *arg)
{
	unsigned node = (uintptr_t)arg % NNODES;
	uint64_t found = 0;

	while (!stop_readers) {
		uint64_t e1 = atomic_load(&arena.epoch);
		bool ok = true;
		unsigned long steps = 0;

		if (e1 & 1) {
			atomic_fetch_add(&stat_reader_retries, 1);
			continue;
		}

		for (uint32_t cur = atomic_load_explicit(&arena.chain_head,
						memory_order_relaxed);
		     cur; cur = atomic_load_explicit(&E(cur)->next,
						memory_order_relaxed)) {
			uint64_t s = atomic_load_explicit(&E(cur)->start,
						memory_order_relaxed);
			uint64_t e = atomic_load_explicit(&E(cur)->end,
						memory_order_relaxed);

			if (++steps > MAX_CHAIN) {	/* torn chain */
				ok = false;
				break;
			}
			if (s < e)
				found++;
		}

		if (!ok || atomic_load(&arena.epoch) != e1) {
			atomic_fetch_add(&stat_reader_retries, 1);
			/* locked fallback (kernel: read_lock + slow path) */
			domain_lock(node);
			domain_unlock(node);
			atomic_fetch_add(&stat_reader_fallbacks, 1);
		}
	}
	return (void *)(uintptr_t)found;
}

/* ---------------------------------------------------------------- *
 * Writers: each node loops { reserve super range; insert; }
 * ---------------------------------------------------------------- */
static void *writer_main(void *arg)
{
	unsigned node = (uintptr_t)arg;
	uint64_t s, e;

	for (unsigned long i = 0; i < opt_iters; i++) {
		if (cursor_advance(node, &s, &e))
			break;
		fld_insert(node, s, e);
	}
	return NULL;
}

/* ---------------------------------------------------------------- *
 * End-of-run invariants
 * ---------------------------------------------------------------- */
static int cmp_resv(const void *a, const void *b)
{
	const struct resv *x = a, *y = b;

	return x->start < y->start ? -1 : x->start > y->start ? 1 : 0;
}

static int check_invariants(void)
{
	int bad = 0;
	unsigned long total = 0, chain_len = 0;
	static struct resv all[NNODES * (1 << 20)];

	/* 1. No two reserved super-ranges may overlap (duplicate FIDs). */
	for (unsigned n = 0; n < NNODES; n++) {
		memcpy(all + total, resv_log[n],
		       resv_n[n] * sizeof(struct resv));
		total += resv_n[n];
	}
	qsort(all, total, sizeof(struct resv), cmp_resv);
	for (unsigned long i = 0; i + 1 < total; i++) {
		if (all[i + 1].start < all[i].end) {
			fprintf(stderr,
				"INVARIANT: overlapping reservations "
				"[%llu,%llu) vs [%llu,%llu)\n",
				(unsigned long long)all[i].start,
				(unsigned long long)all[i].end,
				(unsigned long long)all[i + 1].start,
				(unsigned long long)all[i + 1].end);
			bad++;
			if (bad > 5)
				break;
		}
	}

	/* 2. Chain sorted, sane, acyclic. */
	{
		uint64_t prev_start = 0;
		bool first = true;

		for (uint32_t cur = atomic_load(&arena.chain_head); cur;
		     cur = atomic_load(&E(cur)->next)) {
			uint64_t s = atomic_load(&E(cur)->start);
			uint64_t e = atomic_load(&E(cur)->end);

			if (++chain_len > MAX_CHAIN) {
				fprintf(stderr, "INVARIANT: chain cycle\n");
				return bad + 1;
			}
			if (s >= e) {
				fprintf(stderr,
					"INVARIANT: insane range [%llu,%llu)\n",
					(unsigned long long)s,
					(unsigned long long)e);
				bad++;
			}
			if (!first && s < prev_start) {
				fprintf(stderr,
					"INVARIANT: chain out of order\n");
				bad++;
			}
			prev_start = s;
			first = false;
		}
	}

	printf("reservations=%lu chain_len=%lu inserts=%lu merges=%lu "
	       "deletes=%lu grant_handoff=%lu grant_claim=%lu "
	       "reader_retries=%lu reader_fallbacks=%lu\n",
	       total, chain_len,
	       atomic_load(&stat_inserts),
	       atomic_load(&stat_fixup_merges),
	       atomic_load(&stat_fixup_deletes),
	       atomic_load(&stat_grant_handoff),
	       atomic_load(&stat_grant_claim_free),
	       atomic_load(&stat_reader_retries),
	       atomic_load(&stat_reader_fallbacks));
	return bad;
}

int main(int argc, char **argv)
{
	pthread_t wr[NNODES], rd[NREADERS];
	int bad;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--buggy"))
			opt_buggy = 1;
		else if (!strcmp(argv[i], "--fixed"))
			opt_buggy = 0;
		else
			opt_iters = strtoul(argv[i], NULL, 0);
	}
	if (opt_iters > (1ul << 20))
		opt_iters = 1ul << 20;	/* resv_log / pool capacity bound */

	atomic_store(&arena.grant.owner, OWNER_FREE);
	for (unsigned n = 0; n < NNODES; n++)
		pthread_mutex_init(&gate[n], NULL);

	printf("mode=%s nodes=%d readers=%d iters/node=%lu\n",
	       opt_buggy ? "BUGGY (pre-F1/F3)" : "FIXED (F1+F3)",
	       NNODES, NREADERS, opt_iters);

	for (unsigned r = 0; r < NREADERS; r++)
		pthread_create(&rd[r], NULL, reader_main,
			       (void *)(uintptr_t)r);
	for (unsigned n = 0; n < NNODES; n++)
		pthread_create(&wr[n], NULL, writer_main,
			       (void *)(uintptr_t)n);

	for (unsigned n = 0; n < NNODES; n++)
		pthread_join(wr[n], NULL);
	stop_readers = 1;
	for (unsigned r = 0; r < NREADERS; r++)
		pthread_join(rd[r], NULL);

	bad = check_invariants();
	printf("%s: %s\n", opt_buggy ? "BUGGY" : "FIXED",
	       bad ? "INVARIANT VIOLATIONS (expected for --buggy)"
		   : "all invariants OK");
	return bad ? 1 : 0;
}
