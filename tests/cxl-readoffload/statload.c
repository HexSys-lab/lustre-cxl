/*
 * statload.c -- fork-free metadata stat load generator.
 *
 * N threads loop calling stat() on files f1..f<nfiles> in a directory, as fast
 * as the MDS will serve them (no per-op process spawn). Prints the aggregate
 * client stat/s.
 *
 *   ./statload <dir> <nfiles> <threads> <secs>
 *
 * For the read-offload BEAT case use nfiles=1: every thread stats the SAME
 * single inode (dir/f1), which striping cannot distribute across MDTs -- only
 * request routing can.
 *
 *   cc -O2 -pthread -o statload statload.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <stdatomic.h>

static const char *g_dir;
static long  g_nfiles;
static atomic_int  g_stop = 0;
static atomic_long g_total = 0;

static void *worker(void *arg)
{
	unsigned long seed = (unsigned long)arg * 2654435761UL + 1;
	char path[4096];
	struct stat st;
	long n = 0;

	while (!g_stop) {
		/* xorshift PRNG -> a file index in [1, nfiles] */
		seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
		long idx = (long)(seed % (unsigned long)g_nfiles) + 1;
		snprintf(path, sizeof(path), "%s/f%ld", g_dir, idx);
		if (stat(path, &st) == 0)
			n++;
	}
	atomic_fetch_add(&g_total, n);
	return NULL;
}

int main(int argc, char **argv)
{
	if (argc < 5) {
		fprintf(stderr, "usage: %s <dir> <nfiles> <threads> <secs>\n", argv[0]);
		return 2;
	}
	g_dir = argv[1];
	g_nfiles = atol(argv[2]);
	int nt = atoi(argv[3]);
	long secs = atol(argv[4]);
	if (g_nfiles < 1 || nt < 1 || secs < 1) { fprintf(stderr, "bad args\n"); return 2; }

	pthread_t *th = calloc(nt, sizeof(*th));
	if (!th) { perror("calloc"); return 1; }
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (long i = 0; i < nt; i++)
		pthread_create(&th[i], NULL, worker, (void *)(i + 1));
	sleep(secs);
	g_stop = 1;
	for (int i = 0; i < nt; i++)
		pthread_join(th[i], NULL);
	clock_gettime(CLOCK_MONOTONIC, &t1);

	double el = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
	long tot = atomic_load(&g_total);
	printf("%ld stats in %.2fs = %.0f stat/s\n", tot, el, el > 0 ? tot / el : 0);
	free(th);
	return 0;
}
