/*
 * [cxl-resolve P2] End-to-end resolve probe.
 *
 * Calls llapi_file_lookup(dirfd, name) -- which issues IOC_MDC_LOOKUP ->
 * ll_get_fid_by_name() -> a single MDS_GETATTR_NAME RPC -- with a SLASH-PATH
 * ("a/b/c/file") as the name. With cxl_resolve_enable=1 on the MDS, that ONE
 * RPC resolves the whole path from shared CXL (cxl_resolve_path) instead of the
 * client doing N serial cross-MDT lookups. We time the round trip.
 *
 * This is the REAL end-to-end Phase-2 number (1 client->MDS RPC), and it needs
 * NO client change -- it just drives the existing ioctl with a slash-name. The
 * whole feature is MDS-side (obdclass cxl_resolve_path + mdt hook + knob).
 *
 *   cc -O2 -o cxl_resolve_tool cxl_resolve_tool.c -llustreapi
 *   ./cxl_resolve_tool <start_dir> <rel/path/under/it> [iters]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <lustre/lustreapi.h>

static long long now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int main(int argc, char **argv)
{
	const char *dir, *rel, *q;
	char relsep[4096];
	long long t0, t1, best = -1;
	int iters = 1, i, k, fd, rc, nc = 1;

	if (argc < 3) {
		fprintf(stderr,
			"usage: %s <start_dir> <rel/path> [iters]\n", argv[0]);
		return 2;
	}
	dir = argv[1];
	rel = argv[2];
	if (argc > 3)
		iters = atoi(argv[3]);
	if (iters < 1)
		iters = 1;
	for (q = rel; *q; q++)			/* component count = slashes + 1 */
		if (*q == '/')
			nc++;

	/* [cxl-resolve P2] A getattr-by-name cannot carry '/' (lu_name_is_valid
	 * rejects it -> -EINVAL before the MDS resolve hook). Encode the path
	 * with SOH (0x01) instead -- it passes name validation, and the MDS hook
	 * + cxl_resolve_path split on it. Must match CXL_PATH_SEP in
	 * lustre/include/cxl_xattr.h. We keep `rel` (human-readable) for output. */
	if (strlen(rel) >= sizeof(relsep)) {
		fprintf(stderr, "path too long (max %zu)\n", sizeof(relsep) - 1);
		return 2;
	}
	for (k = 0; rel[k] != '\0'; k++)
		relsep[k] = (rel[k] == '/') ? '\x01' : rel[k];
	relsep[k] = '\0';

	fd = open(dir, O_RDONLY | O_DIRECTORY);
	if (fd < 0) {
		fprintf(stderr, "open(%s): %s\n", dir, strerror(errno));
		return 1;
	}

	for (i = 0; i < iters; i++) {
		t0 = now_ns();
		rc = llapi_file_lookup(fd, relsep);	/* one getattr-by-name RPC (SOH-encoded) */
		t1 = now_ns();
		if (rc < 0) {
			fprintf(stderr,
				"resolve '%s' under '%s' FAILED: %s (rc=%d)\n"
				"  -> is cxl_resolve_enable=1 on the MDS, and the "
				"whole path published to CXL (cxl_dir_publish=1, "
				"and cxl_xattr_publish_enable=1 if striped)?\n",
				rel, dir, strerror(-rc), rc);
			close(fd);
			return 1;
		}
		if (best < 0 || (t1 - t0) < best)
			best = t1 - t0;
		printf("  iter %d: resolve OK in %lld ns (%.3f ms)\n",
		       i, t1 - t0, (t1 - t0) / 1e6);
	}
	close(fd);
	printf("RESOLVE best: %lld ns (%.3f ms)  for a %d-component path "
	       "(ONE RPC)\n", best, best / 1e6, nc);
	return 0;
}
