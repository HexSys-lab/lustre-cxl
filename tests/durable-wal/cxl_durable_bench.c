// SPDX-License-Identifier: GPL-2.0
/*
 * cxl_durable_bench -- latency/throughput of making a small record DURABLE.
 *
 * The point of this benchmark: CXL persistent memory does NOT compete with
 * DRAM (it is slower). It competes with the DISK / ZFS-ZIL sync path, which it
 * beats by 10-100x. Every prior CXL benchmark in this project measured reads
 * vs DRAM (the axis CXL loses). This measures durable writes vs disk (the axis
 * CXL wins).
 *
 * Four modes, one "make-one-record-durable" op each:
 *   --dram    write to volatile DRAM, no flush          -> the (non-durable) floor
 *   --cxl     write to /dev/dax0.0 + clflush + sfence    -> CXL persistent write
 *   --fsync   pwrite to a file + fdatasync               -> filesystem sync write
 *   --create  create a file (+optional fsync)            -> metadata create durability
 *
 * Two ways to use it:
 *
 * A) Microbench (the morale number), on an MDS with CXL + the backend FS:
 *      sudo ./cxl_durable_bench --cxl   --dev /dev/dax0.0      --size 256 --iters 200000
 *           ./cxl_durable_bench --fsync --path /POOL/dur.tmp   --size 256 --iters 200000
 *           ./cxl_durable_bench --dram                          --size 256 --iters 200000
 *    Expect: dram << cxl (durable) << fsync (durable). cxl-vs-fsync is the win.
 *
 * B) End-to-end on Lustre, same direction (the durability tax):
 *      ./cxl_durable_bench --create --sync   --path /mnt/lustre/dur --threads 8 --iters 80000
 *      ./cxl_durable_bench --create --nosync --path /mnt/lustre/dur --threads 8 --iters 80000
 *    The sync/nosync throughput ratio is the durability tax Lustre pays today,
 *    i.e. the headroom a CXL durable-metadata path could recover. The sync
 *    per-op latency should track the --fsync number; CXL's number (A) shows
 *    where it could go.
 *
 * Build: make
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <getopt.h>
#include <time.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <immintrin.h>

enum mode { M_DRAM, M_CXL, M_FSYNC, M_CREATE };

static struct cfg {
	enum mode mode;
	const char *dev;	/* cxl device */
	const char *path;	/* fsync: file path; create: parent dir */
	size_t size;		/* record size bytes */
	uint64_t iters;		/* total ops (rounded to threads) */
	int threads;
	int do_sync;		/* create: fsync the file+dir or not */
	uint64_t off;		/* cxl base offset */
	uint64_t maplen;	/* cxl map length */
	int keep;		/* create: keep the files */
	int readback;		/* cxl: read back the flushed line (true durability latency) */
} cfg = { M_DRAM, "/dev/dax0.0", NULL, 256, 200000, 1, 1, 0, 64u<<20, 0, 1 };

static void *cxl_map;
static uint64_t *g_lat;		/* size = iters_per * threads */
static uint64_t g_iters_per;
static volatile uint64_t g_sink;	/* defeat dead-store elimination of the read-back */

static inline uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
static void flush_range(volatile void *p, size_t n)
{
	uintptr_t a = (uintptr_t)p & ~(uintptr_t)63;
	uintptr_t e = (uintptr_t)p + n;
	for (; a < e; a += 64)
		_mm_clflush((const void *)a);
}

struct tctx {
	int tid;
	uint64_t n;
	uint64_t *lat;		/* slice into g_lat */
	void *dram;
	int fd;
	int dirfd;
	char name[4096];
};

static void *worker(void *arg)
{
	struct tctx *t = arg;
	size_t sz = cfg.size;
	size_t bufsz = sz < 64 ? 64 : sz;
	char *buf = malloc(bufsz);
	uint64_t i;

	memset(buf, 0xAB, bufsz);

	/* per-thread setup */
	if (cfg.mode == M_DRAM) {
		t->dram = malloc(1u << 20);
		memset(t->dram, 0, 1u << 20);
	} else if (cfg.mode == M_FSYNC) {
		snprintf(t->name, sizeof t->name, "%s.t%d", cfg.path, t->tid);
		t->fd = open(t->name, O_RDWR | O_CREAT, 0644);
		if (t->fd < 0) { perror("open --fsync file"); free(buf); return (void *)1; }
		if (ftruncate(t->fd, 64ll << 20) != 0)
			perror("ftruncate (non-fatal)");
	} else if (cfg.mode == M_CREATE) {
		t->dirfd = open(cfg.path, O_RDONLY | O_DIRECTORY);
		if (t->dirfd < 0) { perror("open --path dir"); free(buf); return (void *)1; }
	} else if (cfg.mode == M_CXL) {
		/* Pre-fault this thread's CXL region so first-touch page faults
		 * do not land inside the timed loop and inflate the latency. */
		uint64_t region = cfg.maplen / cfg.threads;
		uint64_t base = cfg.off + (uint64_t)t->tid * region;
		volatile char *r = (volatile char *)cxl_map + base;
		uint64_t k;
		for (k = 0; k < region; k += 4096)
			r[k] = 0;
		flush_range(r, region);
		_mm_sfence();
	}

	for (i = 0; i < t->n; i++) {
		uint64_t t0, t1;

		switch (cfg.mode) {
		case M_DRAM: {
			volatile char *p = (volatile char *)t->dram +
				((i * 64) % ((1u << 20) - sz));
			t0 = now_ns();
			memcpy((void *)p, buf, sz);
			__asm__ __volatile__("" ::: "memory");
			t1 = now_ns();
			break;
		}
		case M_CXL: {
			uint64_t region = cfg.maplen / cfg.threads;
			uint64_t base = cfg.off + (uint64_t)t->tid * region;
			uint64_t span = region > sz ? region - sz : 1;
			volatile char *p = (volatile char *)cxl_map + base +
				((i * 64) % span);
			t0 = now_ns();
			memcpy((void *)p, buf, sz);
			flush_range(p, sz);
			_mm_sfence();
			/*
			 * memcpy+clflush+sfence are POSTED: they retire in ~20 ns
			 * without waiting for the store to reach the CXL device, so
			 * timing them alone measures issue latency, not durability
			 * latency (that was the misleading ~30 ns p50).  Force the
			 * just-written line to round-trip: invalidate it, lfence,
			 * then a dependent load.  The load cannot complete until the
			 * device returns the line, so the timed region now reflects
			 * the real store->device->reload cost.
			 */
			if (cfg.readback) {
				_mm_clflush((const void *)p);
				_mm_lfence();
				g_sink += (uint64_t)(unsigned char)*p;
			}
			t1 = now_ns();
			break;
		}
		case M_FSYNC: {
			off_t o = (off_t)((i * sz) % ((64ull << 20) - sz));
			t0 = now_ns();
			if (pwrite(t->fd, buf, sz, o) != (ssize_t)sz)
				perror("pwrite");
			fdatasync(t->fd);
			t1 = now_ns();
			break;
		}
		case M_CREATE: {
			int fd;
			snprintf(t->name, sizeof t->name, "%s/f_%d_%llu",
				 cfg.path, t->tid, (unsigned long long)i);
			t0 = now_ns();
			fd = open(t->name, O_WRONLY | O_CREAT | O_EXCL, 0644);
			if (fd < 0) { perror("create"); t->lat[i] = 0; continue; }
			if (cfg.do_sync)
				fsync(fd);
			close(fd);
			if (cfg.do_sync)
				fsync(t->dirfd);	/* make the dir entry durable */
			t1 = now_ns();
			break;
		}
		default:
			t0 = t1 = now_ns();
		}
		t->lat[i] = t1 - t0;
	}

	/* cleanup */
	if (cfg.mode == M_FSYNC) { close(t->fd); unlink(t->name); }
	if (cfg.mode == M_CREATE) {
		if (!cfg.keep)
			for (i = 0; i < t->n; i++) {
				snprintf(t->name, sizeof t->name, "%s/f_%d_%llu",
					 cfg.path, t->tid, (unsigned long long)i);
				unlink(t->name);
			}
		close(t->dirfd);
	}
	if (cfg.mode == M_DRAM)
		free(t->dram);
	free(buf);
	return NULL;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return (x > y) - (x < y);
}
static const char *mode_name(enum mode m)
{
	switch (m) {
	case M_DRAM:   return "dram";
	case M_CXL:    return "cxl";
	case M_FSYNC:  return "fsync";
	default:       return "create";
	}
}
static int mode_durable(enum mode m) { return m != M_DRAM; }

int main(int argc, char **argv)
{
	static struct option opts[] = {
		{"dram",0,0,'D'}, {"cxl",0,0,'C'}, {"fsync",0,0,'F'}, {"create",0,0,'R'},
		{"dev",1,0,'d'}, {"path",1,0,'p'}, {"size",1,0,'s'}, {"iters",1,0,'n'},
		{"threads",1,0,'t'}, {"sync",0,0,'y'}, {"nosync",0,0,'Y'},
		{"off",1,0,'o'}, {"len",1,0,'l'}, {"keep",0,0,'k'},
		{"noverify",0,0,'V'}, {0,0,0,0}
	};
	int c, fd, modeset = 0;
	uint64_t total, i, sum = 0, wall0, wall1;
	pthread_t *th;
	struct tctx *ctx;
	double mean, wall_s, thr;

	while ((c = getopt_long(argc, argv, "DCFRd:p:s:n:t:yYo:l:kV", opts, NULL)) != -1) {
		switch (c) {
		case 'D': cfg.mode = M_DRAM;   modeset = 1; break;
		case 'C': cfg.mode = M_CXL;    modeset = 1; break;
		case 'F': cfg.mode = M_FSYNC;  modeset = 1; break;
		case 'R': cfg.mode = M_CREATE; modeset = 1; break;
		case 'd': cfg.dev = optarg; break;
		case 'p': cfg.path = optarg; break;
		case 's': cfg.size = strtoull(optarg, 0, 0); break;
		case 'n': cfg.iters = strtoull(optarg, 0, 0); break;
		case 't': cfg.threads = atoi(optarg); break;
		case 'y': cfg.do_sync = 1; break;
		case 'Y': cfg.do_sync = 0; break;
		case 'o': cfg.off = strtoull(optarg, 0, 0); break;
		case 'l': cfg.maplen = strtoull(optarg, 0, 0); break;
		case 'k': cfg.keep = 1; break;
		case 'V': cfg.readback = 0; break;
		default:
			fprintf(stderr,
			  "usage: %s (--dram|--cxl|--fsync|--create) [opts]\n"
			  "  --dev PATH      cxl device (default /dev/dax0.0)\n"
			  "  --path PATH     fsync: file path; create: parent dir\n"
			  "  --size N        record bytes (default 256)\n"
			  "  --iters N       total ops (default 200000)\n"
			  "  --threads N     concurrency (default 1)\n"
			  "  --sync|--nosync create: fsync the file+dir or not (default sync)\n"
			  "  --noverify      cxl: skip the read-back (measures issue latency only)\n"
			  "  --off N --len N cxl base offset / map length\n", argv[0]);
			return 2;
		}
	}
	if (!modeset) { fprintf(stderr, "pick one mode: --dram|--cxl|--fsync|--create\n"); return 2; }
	if (cfg.threads < 1) cfg.threads = 1;
	if ((cfg.mode == M_FSYNC || cfg.mode == M_CREATE) && !cfg.path) {
		fprintf(stderr, "--%s needs --path\n", mode_name(cfg.mode)); return 2;
	}

	if (cfg.mode == M_CXL) {
		fd = open(cfg.dev, O_RDWR);
		if (fd < 0) { perror("open --dev"); return 1; }
		cxl_map = mmap(NULL, cfg.maplen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (cxl_map == MAP_FAILED) { perror("mmap"); return 1; }
		close(fd);
	}
	if (cfg.mode == M_CREATE)
		mkdir(cfg.path, 0755);	/* best-effort; ignore EEXIST */

	g_iters_per = cfg.iters / cfg.threads;
	if (g_iters_per == 0) g_iters_per = 1;
	total = g_iters_per * cfg.threads;
	g_lat = calloc(total, sizeof(uint64_t));
	th = calloc(cfg.threads, sizeof(pthread_t));
	ctx = calloc(cfg.threads, sizeof(struct tctx));
	if (!g_lat || !th || !ctx) { perror("calloc"); return 1; }

	for (i = 0; i < (uint64_t)cfg.threads; i++) {
		ctx[i].tid = (int)i;
		ctx[i].n = g_iters_per;
		ctx[i].lat = g_lat + i * g_iters_per;
		ctx[i].fd = ctx[i].dirfd = -1;
	}

	printf("[run] mode=%s%s durable=%s size=%zu threads=%d ops=%llu%s\n",
	       mode_name(cfg.mode),
	       cfg.mode == M_CREATE ? (cfg.do_sync ? " (sync)" : " (nosync)") : "",
	       (mode_durable(cfg.mode) && !(cfg.mode == M_CREATE && !cfg.do_sync))
		       ? "yes" : "no",
	       cfg.size, cfg.threads, (unsigned long long)total,
	       cfg.mode == M_CXL ? (cfg.readback ? " readback=on" : " readback=off") : "");

	wall0 = now_ns();
	for (i = 0; i < (uint64_t)cfg.threads; i++)
		if (pthread_create(&th[i], NULL, worker, &ctx[i]) != 0) {
			perror("pthread_create"); return 1;
		}
	for (i = 0; i < (uint64_t)cfg.threads; i++)
		pthread_join(th[i], NULL);
	wall1 = now_ns();

	qsort(g_lat, total, sizeof(uint64_t), cmp_u64);
	for (i = 0; i < total; i++)
		sum += g_lat[i];
	mean = (double)sum / total;
	wall_s = (wall1 - wall0) / 1e9;
	thr = total / wall_s;

	printf("[res] throughput=%.0f ops/s  wall=%.3fs  wall_ns_per_op=%.0f\n",
	       thr, wall_s, wall_s * 1e9 / total);
	printf("[res] latency ns: mean=%.0f p50=%llu p99=%llu min=%llu max=%llu\n",
	       mean,
	       (unsigned long long)g_lat[total / 2],
	       (unsigned long long)g_lat[(uint64_t)(total * 0.99)],
	       (unsigned long long)g_lat[0],
	       (unsigned long long)g_lat[total - 1]);
	if (g_sink == 0xdeadbeefULL) fputc(' ', stderr);	/* keep g_sink live */

	if (cfg.mode == M_CXL)
		munmap(cxl_map, cfg.maplen);
	free(g_lat); free(th); free(ctx);
	return 0;
}
