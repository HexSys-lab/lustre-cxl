// SPDX-License-Identifier: GPL-2.0
/*
 * [durable-wal 0.1] CXL durable write-ahead log for osd-zfs metadata sync.
 *
 * Phase 0 (perf-only, NOT crash-safe).  See
 * docs/cxl-redesign/11-durable-wal.md.  The append path replaces the
 * txg_wait_synced blocking wait in osd_object_sync() with a single
 * CXL record append + flush, to learn the real per-append cost and confirm
 * it does not eat the durability-ceiling win.  No recovery, no trim: the ring
 * overwrites old slots.  Recovery + per-txg trim are Phase 1.
 */
#define DEBUG_SUBSYSTEM S_OSD

#include <linux/module.h>
#include <linux/atomic.h>
// #include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/crc32.h>
#include <linux/string.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <libcfs/libcfs.h>
#include <lu_object.h>
#include <lustre_fid.h>			/* DFID / PFID */
#include <fid_cxl_alloc.h>		/* allocator + cacheline.h flush helpers */
#include "osd_cxl_wal.h"

/* Module-global WAL (this MDT's PRIVATE region; [durable-wal 2a]). */
static struct osd_wal_hdr	*osd_wal;
static u64			 osd_wal_nslots;
static int			 osd_wal_mdt_index = -1;  /* [durable-wal 2a] */
static u64			 osd_wal_region_off;	  /* offset in CXL pool */
/* [durable-wal 1] set when init RE-ATTACHED to a ring that survived a crash and
 * still holds un-committed records. While true, append and trim are blocked so
 * the records are neither overwritten nor GC'd before the recovery driver
 * replays them; osd_object_sync() falls back to txg_wait_synced. */
static bool			 osd_wal_replay_pending;
static DEFINE_MUTEX(osd_wal_init_lock);
/* [durable-wal 2c] per-MDS (DRAM, NOT in CXL) lock guarding the head/tail ring
 * for append (producer) vs trim (consumer). Append rate is low, so the short
 * hold (memcpy + flush) is not a bottleneck. */
static DEFINE_SPINLOCK(osd_wal_lock);

/* Observability counters (read via the ro module params below). */
static atomic64_t osd_wal_c_appends   = ATOMIC64_INIT(0);
static atomic64_t osd_wal_c_fallback  = ATOMIC64_INIT(0);
static atomic64_t osd_wal_c_append_ns = ATOMIC64_INIT(0);
/* [durable-wal 2c] ring/trim observability: did the ring fill, is trim keeping
 * up, what was the worst-case occupancy. */
static atomic64_t osd_wal_c_full      = ATOMIC64_INIT(0);  /* ring-full events */
static atomic64_t osd_wal_c_trimmed   = ATOMIC64_INIT(0);  /* records trimmed */
static atomic64_t osd_wal_c_trims     = ATOMIC64_INIT(0);  /* trim calls that did work */
static u64        osd_wal_used_max;			   /* live high-water (under lock) */
/* [durable-wal 1] recovery (Phase 1) observability. reattach>0 means a crash
 * was detected; replay_blocked counts fsyncs forced to the slow path during the
 * recovery window; the replay_* counts are the recovery outcome. */
static atomic64_t osd_wal_c_reattach       = ATOMIC64_INIT(0); /* crash re-attaches */
static atomic64_t osd_wal_c_replay_blocked = ATOMIC64_INIT(0); /* appends blocked, pending */
static atomic64_t osd_wal_c_replay_calls   = ATOMIC64_INIT(0); /* replay driver runs */
static atomic64_t osd_wal_c_replayed       = ATOMIC64_INIT(0); /* records re-applied */
static atomic64_t osd_wal_c_replay_skipped = ATOMIC64_INIT(0); /* already-durable skips */
static atomic64_t osd_wal_c_replay_lost    = ATOMIC64_INIT(0); /* unrecoverable records */
static atomic64_t osd_wal_c_replay_bad     = ATOMIC64_INIT(0); /* torn/invalid slots */

/* [durable-wal 2b] bytes actually logged + flushed per append. Default is a
 * realistic create durable footprint (attrs + room for layout/dir-entry), so
 * the append COST is honest -- not the 256B toy. Runtime-tunable to sweep the
 * cost-vs-size curve; clamped to [OSD_WAL_REC_HDR, OSD_WAL_REC_SIZE]. */
static unsigned int osd_wal_rec_log_bytes = OSD_WAL_REC_LOG_DEFAULT;
module_param(osd_wal_rec_log_bytes, uint, 0644);
MODULE_PARM_DESC(osd_wal_rec_log_bytes,
	"[durable-wal] bytes logged+flushed per WAL append (honest record size)");

#define OSD_WAL_STAT_PARAM(pname, var)					\
static int pname##_get(char *buf, const struct kernel_param *kp)		\
{									\
	return scnprintf(buf, PAGE_SIZE, "%lld\n",			\
			 (long long)atomic64_read(&var));		\
}									\
static const struct kernel_param_ops pname##_ops = { .get = pname##_get }; \
module_param_cb(pname, &pname##_ops, NULL, 0444)

OSD_WAL_STAT_PARAM(osd_wal_appends,         osd_wal_c_appends);
OSD_WAL_STAT_PARAM(osd_wal_fallback_full,   osd_wal_c_fallback);
OSD_WAL_STAT_PARAM(osd_wal_append_ns_total, osd_wal_c_append_ns);
OSD_WAL_STAT_PARAM(osd_wal_ring_full,       osd_wal_c_full);    /* [durable-wal 2c] */
OSD_WAL_STAT_PARAM(osd_wal_trimmed,         osd_wal_c_trimmed); /* [durable-wal 2c] */
OSD_WAL_STAT_PARAM(osd_wal_trims,           osd_wal_c_trims);   /* [durable-wal 2c] */
OSD_WAL_STAT_PARAM(osd_wal_reattach,        osd_wal_c_reattach);       /* [durable-wal 1] */
OSD_WAL_STAT_PARAM(osd_wal_replay_blocked,  osd_wal_c_replay_blocked); /* [durable-wal 1] */
OSD_WAL_STAT_PARAM(osd_wal_replay_calls,    osd_wal_c_replay_calls);   /* [durable-wal 1] */
OSD_WAL_STAT_PARAM(osd_wal_replayed,        osd_wal_c_replayed);       /* [durable-wal 1] */
OSD_WAL_STAT_PARAM(osd_wal_replay_skipped,  osd_wal_c_replay_skipped); /* [durable-wal 1] */
OSD_WAL_STAT_PARAM(osd_wal_replay_lost,     osd_wal_c_replay_lost);    /* [durable-wal 1] */
OSD_WAL_STAT_PARAM(osd_wal_replay_bad,      osd_wal_c_replay_bad);     /* [durable-wal 1] */

/* [durable-wal 0.1] One-shot status line for the smoke test: is the WAL up,
 * how big, how far has the cursor gone, did the ring wrap (records lost),
 * and the mean per-append cost (ns) -- the number Phase 0 exists to learn. */
static int osd_wal_status_get(char *buf, const struct kernel_param *kp)
{
	struct osd_wal_hdr *w = smp_load_acquire(&osd_wal);
	u64 head    = w ? READ_ONCE(w->wh_head) : 0;
	u64 tail    = w ? READ_ONCE(w->wh_tail) : 0;
	u64 appends = (u64)atomic64_read(&osd_wal_c_appends);
	u64 ns      = (u64)atomic64_read(&osd_wal_c_append_ns);

	/* [durable-wal 2c] The trim health signals:
	 *  used      = head-tail = live (un-committed) records right now
	 *  used_max  = worst-case occupancy ever (must stay well below nslots)
	 *  trimmed   = total records GC'd (proves trim is firing)
	 *  ring_full = times an append hit a full ring -> fell back (want 0)
	 * If used/used_max climb toward nslots and ring_full>0, trim is behind. */
	/* [durable-wal 1] recovery state, inline so one read of osd_wal_status is
	 * fully diagnostic: replay_pending=1 means a crash was detected and the
	 * fast path is blocked until wal_replay runs; reattach/replayed/lost are
	 * the cumulative recovery outcome. */
	return scnprintf(buf, PAGE_SIZE,
		"ready=%d mdt=%d region_off=0x%llx nslots=%llu head=%llu tail=%llu used=%llu used_max=%llu trimmed=%llu ring_full=%llu appends=%llu fallback=%llu avg_append_ns=%llu replay_pending=%d reattach=%llu replay_calls=%llu replayed=%llu replay_skipped=%llu replay_lost=%llu replay_bad=%llu replay_blocked=%llu\n",
		w != NULL, osd_wal_mdt_index, (unsigned long long)osd_wal_region_off,
		osd_wal_nslots, head, tail, head - tail,
		(unsigned long long)READ_ONCE(osd_wal_used_max),
		(u64)atomic64_read(&osd_wal_c_trimmed),
		(u64)atomic64_read(&osd_wal_c_full),
		appends,
		(u64)atomic64_read(&osd_wal_c_fallback),
		appends ? ns / appends : 0,
		(int)READ_ONCE(osd_wal_replay_pending),
		(u64)atomic64_read(&osd_wal_c_reattach),
		(u64)atomic64_read(&osd_wal_c_replay_calls),
		(u64)atomic64_read(&osd_wal_c_replayed),
		(u64)atomic64_read(&osd_wal_c_replay_skipped),
		(u64)atomic64_read(&osd_wal_c_replay_lost),
		(u64)atomic64_read(&osd_wal_c_replay_bad),
		(u64)atomic64_read(&osd_wal_c_replay_blocked));
}
static const struct kernel_param_ops osd_wal_status_ops = {
	.get = osd_wal_status_get,
};
module_param_cb(osd_wal_status, &osd_wal_status_ops, NULL, 0444);

static inline void *osd_wal_slot(u64 slot)
{
	return (char *)osd_wal + sizeof(struct osd_wal_hdr) +
	       slot * OSD_WAL_REC_SIZE;
}

static inline __u32 osd_wal_csum(const struct osd_wal_rec *r)
{
	return crc32(~0U, (const unsigned char *)r,
		     offsetof(struct osd_wal_rec, wr_csum));
}

static inline u64 osd_wal_time_ns(void)
{
	// return ktime_get_mono_fast_ns();
	struct timespec64 ts;

	ktime_get_raw_ts64(&ts);
	return timespec64_to_ns(&ts);
}

/*
 * Idempotent and safe to call repeatedly. The CXL pool may not be ready at
 * osd module load (it is created when the filesystem mounts), so the
 * osd_object_sync() hook calls this lazily on first use; we just return 0
 * (WAL stays off) until the pool is up, then initialize once.
 */
int osd_cxl_wal_init(int mdt_index)
{
	struct cxl_alloc_header *poolhdr;
	struct osd_wal_hdr *region;
	size_t total = OSD_WAL_TOTAL;
	size_t pool_size, wal_area, off;
	int rc = 0;

	/* [durable-wal 2b] the record must exactly fill the slot so the tunable
	 * memcpy/flush of osd_wal_rec_log_bytes can never over-read the rec. */
	BUILD_BUG_ON(sizeof(struct osd_wal_rec) != OSD_WAL_REC_SIZE);
	BUILD_BUG_ON(offsetof(struct osd_wal_rec, wr_payload) != OSD_WAL_REC_HDR);

	if (READ_ONCE(osd_wal) != NULL)
		return 0;

	/* [durable-wal 2a] each MDT must land in its own slot of the reserved
	 * WAL area; an out-of-range index would alias another MDT's region. */
	if (mdt_index < 0 || mdt_index >= OSD_WAL_MAX_MDT) {
		CWARN("osd_cxl_wal: MDT index %d out of [0,%d); WAL off\n",
		      mdt_index, OSD_WAL_MAX_MDT);
		return -EINVAL;
	}

	mutex_lock(&osd_wal_init_lock);
	if (osd_wal != NULL)
		goto out;

	if (!fid_cxl_device_present() || !fid_cxl_ready()) {
		CDEBUG(D_OTHER,
		       "osd_cxl_wal: CXL device/pool not ready; WAL off\n");
		goto out;
	}

	poolhdr = (struct cxl_alloc_header *)fid_cxl_base();
	if (poolhdr == NULL) {
		CWARN("osd_cxl_wal: fid_cxl_base() NULL; WAL off\n");
		goto out;
	}
	pool_size = poolhdr->pool_size;

	/* [durable-wal 2a] Deterministic, DISJOINT per-MDT region near the TOP
	 * of the pool. Each MDT computes its own offset from its index -- no
	 * shared allocator, no cross-host atomic. This replaces the Phase-0
	 * fid_cxl_alloc() that handed both MDTs the SAME region (the 75%
	 * lost-cursor corruption; see docs/cxl-redesign/13). */
	if (pool_size < (size_t)OSD_WAL_MAX_MDT * total) {
		CWARN("osd_cxl_wal: pool %zu B < %d x %zu B WAL area; WAL off\n",
		      pool_size, OSD_WAL_MAX_MDT, total);
		rc = -ENOSPC;
		goto out;
	}
	wal_area = pool_size - (size_t)OSD_WAL_MAX_MDT * total;
	off = wal_area + (size_t)mdt_index * total;

	/* Collision guard: the low-growing bump allocator must not have reached
	 * the WAL area. If it has, the pool is over-subscribed -- refuse rather
	 * than corrupt allocator data. */
	if ((size_t)poolhdr->next_free_offset > wal_area) {
		CWARN("osd_cxl_wal: bump next_free=%zu overlaps WAL area start=%zu; WAL off\n",
		      (size_t)poolhdr->next_free_offset, wal_area);
		rc = -ENOSPC;
		goto out;
	}

	region = (struct osd_wal_hdr *)((char *)poolhdr + off);
	osd_wal_nslots     = (total - sizeof(struct osd_wal_hdr)) / OSD_WAL_REC_SIZE;
	osd_wal_mdt_index  = mdt_index;
	osd_wal_region_off = off;

	/* [durable-wal 1] Re-attach instead of blindly resetting. If a valid
	 * header from a previous boot is still present (the ring survived a
	 * crash), KEEP head/tail; if there are live (un-committed) records, mark
	 * replay_pending so append/trim are blocked until the recovery driver
	 * drains them. Only a fresh or mismatched region is (re)initialized
	 * empty. invalidate first so we read the real CXL bytes, not a stale
	 * cacheline (matters for a peer that never wrote this region). */
	invalidate_region(region, sizeof(*region));
	if (region->wh_magic     == OSD_WAL_HDR_MAGIC &&
	    region->wh_version    == OSD_WAL_VERSION &&
	    region->wh_mdt_index  == (__u32)mdt_index &&
	    region->wh_nslots     == osd_wal_nslots &&
	    region->wh_head       >= region->wh_tail &&
	    region->wh_head - region->wh_tail <= osd_wal_nslots) {
		if (region->wh_head > region->wh_tail) {
			WRITE_ONCE(osd_wal_replay_pending, true);
			atomic64_inc(&osd_wal_c_reattach);
		}
		CWARN("osd_cxl_wal: MDT%d RE-ATTACH head=%llu tail=%llu live=%llu replay_pending=%d\n",
		      mdt_index,
		      (unsigned long long)region->wh_head,
		      (unsigned long long)region->wh_tail,
		      (unsigned long long)(region->wh_head - region->wh_tail),
		      (int)READ_ONCE(osd_wal_replay_pending));
	} else {
		region->wh_magic     = OSD_WAL_HDR_MAGIC;
		region->wh_version   = OSD_WAL_VERSION;
		region->wh_mdt_index = mdt_index;
		region->wh_pad       = 0;
		region->wh_total     = total;
		region->wh_nslots    = osd_wal_nslots;
		region->wh_head      = 0;	/* [durable-wal 2c] empty ring */
		region->wh_tail      = 0;
		flush_region_and_sfence(region, sizeof(*region));
	}
	/* publish last, so osd_cxl_wal_ready() never sees a half-built header */
	smp_store_release(&osd_wal, region);

	/* [durable-wal 2a] DEBUG: log this MDT's region so a cross-MDT run can
	 * confirm S6 and S7 got DIFFERENT offsets (the fix), and detect any
	 * overlap. Compare osd_wal_status across MDS. */
	CWARN("osd_cxl_wal: MDT%d region @ pool+0x%zx (%p) %llu slots x %uB; pool=%zuMiB next_free=%zu\n",
	      mdt_index, off, region, osd_wal_nslots, OSD_WAL_REC_SIZE,
	      pool_size >> 20, (size_t)poolhdr->next_free_offset);
out:
	mutex_unlock(&osd_wal_init_lock);
	return rc;
}

void osd_cxl_wal_fini(void)
{
	mutex_lock(&osd_wal_init_lock);
	/* [durable-wal 2a] the region is a fixed pool offset, NOT allocator-
	 * owned, so do NOT fid_cxl_free() it -- that would corrupt the
	 * allocator's free list. Just drop our reference. */
	osd_wal = NULL;
	osd_wal_nslots = 0;
	osd_wal_mdt_index = -1;
	osd_wal_region_off = 0;
	mutex_unlock(&osd_wal_init_lock);
}

bool osd_cxl_wal_ready(void)
{
	return smp_load_acquire(&osd_wal) != NULL;
}

/* Bumped when the WAL is enabled but the op still took the real
 * txg_wait_synced (pool not ready yet, or an append failed). */
void osd_cxl_wal_note_fallback(void)
{
	atomic64_inc(&osd_wal_c_fallback);
}

int osd_cxl_wal_append(__u64 txg, const struct lu_fid *fid,
		       const struct lu_attr *la)
{
	struct osd_wal_hdr *w = osd_wal;
	struct osd_wal_rec rec;
	void *slotp;
	u64 h, t, slot, t0;
	unsigned int logsz;

	if (w == NULL)
		return -ENODEV;

	/* [durable-wal 1] a crash left un-replayed records in this ring; do NOT
	 * append over them. Return non-zero so osd_object_sync() falls back to
	 * txg_wait_synced (still durable) until the recovery driver runs. */
	if (READ_ONCE(osd_wal_replay_pending)) {
		atomic64_inc(&osd_wal_c_replay_blocked);
		return -EAGAIN;
	}

	/* build the record OUTSIDE the lock (touches no shared state) */
	memset(&rec, 0, sizeof(rec));
	rec.wr_magic  = OSD_WAL_REC_MAGIC;
	rec.wr_len    = sizeof(rec);
	rec.wr_txg    = txg;
	rec.wr_fid    = *fid;
	rec.wr_mode   = la->la_mode;
	rec.wr_uid    = la->la_uid;
	rec.wr_gid    = la->la_gid;
	rec.wr_size   = la->la_size;
	rec.wr_blocks = la->la_blocks;
	rec.wr_nlink  = la->la_nlink;
	rec.wr_flags  = la->la_flags;
	rec.wr_atime  = la->la_atime;
	rec.wr_mtime  = la->la_mtime;
	rec.wr_ctime  = la->la_ctime;
	rec.wr_csum   = osd_wal_csum(&rec);

	/* [durable-wal 2b] how many bytes to actually log+flush (read once,
	 * clamped). The rec is zero-padded to OSD_WAL_REC_SIZE, so this is a
	 * safe in-bounds copy; the cost reflects a realistic record size. */
	logsz = READ_ONCE(osd_wal_rec_log_bytes);
	if (logsz < OSD_WAL_REC_HDR)
		logsz = OSD_WAL_REC_HDR;
	else if (logsz > OSD_WAL_REC_SIZE)
		logsz = OSD_WAL_REC_SIZE;

	/* [durable-wal 2c] head/tail ring. Claim a slot ONLY if there is room;
	 * if full (un-committed records would be overwritten), return -ENOSPC so
	 * the caller falls back to txg_wait_synced. The spinlock serializes
	 * append vs trim, so trim never sees a half-written slot. */
	spin_lock(&osd_wal_lock);
	h = w->wh_head;
	t = w->wh_tail;
	if (h - t >= osd_wal_nslots) {
		spin_unlock(&osd_wal_lock);
		atomic64_inc(&osd_wal_c_full);	/* [durable-wal 2c] ring full */
		return -ENOSPC;		/* ring full -> caller does the real wait */
	}
	slot  = h % osd_wal_nslots;
	slotp = osd_wal_slot(slot);

	t0 = osd_wal_time_ns();
	memcpy(slotp, &rec, logsz);			/* [durable-wal 2b] */
	flush_region_and_sfence(slotp, logsz);		/* [durable-wal 2b] */
	atomic64_add(osd_wal_time_ns() - t0, &osd_wal_c_append_ns);

	w->wh_head = h + 1;		/* publish AFTER the record is written */
	/* [durable-wal 1] the cursor itself must be durable + cross-host visible
	 * BEFORE this fsync is acked: a crash or a peer takeover that did not see
	 * the advanced head would miss the record we just promised. Flush the
	 * head cacheline under the same lock (clflush+sfence, non-sleeping). */
	flush_region_and_sfence(&w->wh_head, sizeof(w->wh_head));
	if (h + 1 - t > osd_wal_used_max)	/* [durable-wal 2c] occupancy hwm */
		osd_wal_used_max = h + 1 - t;
	spin_unlock(&osd_wal_lock);

	atomic64_inc(&osd_wal_c_appends);

	/* maskable per-append trace (no cost unless D_INFO is enabled) */
	CDEBUG(D_INFO, "[CXL_WAL] append fid="DFID" txg=%llu slot=%llu\n",
	       PFID(fid), (unsigned long long)txg, (unsigned long long)slot);
	return 0;
}

/*
 * [durable-wal 2c] GC: advance the tail past every record whose txg has
 * committed to ZFS. Called from osd_trans_commit_cb() when a txg syncs.
 * ZFS commits txgs in order and records are appended in roughly-increasing
 * txg order, so we stop at the first record whose txg is not yet committed
 * (conservative -- any committable records beyond it are reclaimed on the
 * next commit). This is what keeps the log BOUNDED to the in-flight window.
 */
void osd_cxl_wal_trim(__u64 committed_txg)
{
	struct osd_wal_hdr *w = smp_load_acquire(&osd_wal);
	struct osd_wal_rec *rec;
	u64 t, t_old, h;

	if (w == NULL)
		return;

	/* [durable-wal 1] never GC records the recovery driver has not replayed
	 * yet -- they are the only durable copy of those un-committed ops. */
	if (READ_ONCE(osd_wal_replay_pending))
		return;

	spin_lock(&osd_wal_lock);
	t_old = w->wh_tail;
	t = t_old;
	h = w->wh_head;
	while (t < h) {
		rec = (struct osd_wal_rec *)osd_wal_slot(t % osd_wal_nslots);
		if (rec->wr_txg > committed_txg)
			break;
		t++;
	}
	w->wh_tail = t;
	/* [durable-wal 1] flush the tail too: re-attach after a crash reads it to
	 * size the live window, so the device copy must track the real tail (else
	 * head-tail can appear > nslots and the re-attach check rejects a valid
	 * ring). Trim runs ~once per txg commit, so the extra flush is free. */
	if (t != t_old)
		flush_region_and_sfence(&w->wh_tail, sizeof(w->wh_tail));
	spin_unlock(&osd_wal_lock);

	/* [durable-wal 2c] DEBUG: prove trim is firing and bounding the ring. */
	if (t != t_old) {
		atomic64_add(t - t_old, &osd_wal_c_trimmed);
		atomic64_inc(&osd_wal_c_trims);
		CDEBUG(D_INFO,
		       "[CXL_WAL] trim txg<=%llu: tail %llu->%llu (+%llu) used_now=%llu\n",
		       (unsigned long long)committed_txg,
		       (unsigned long long)t_old, (unsigned long long)t,
		       (unsigned long long)(t - t_old),
		       (unsigned long long)(h - t));
	}
}

/* [durable-wal 1] ---- Phase 1 recovery support ------------------------------
 *
 * These run from the osd-zfs replay driver (process context, single-threaded
 * via the sysfs trigger). While replay_pending is true, append and trim are
 * blocked, so head/tail are stable and _peek() needs no lock.
 */

bool osd_cxl_wal_replay_pending(void)
{
	return READ_ONCE(osd_wal_replay_pending);
}

__u64 osd_cxl_wal_live_count(void)
{
	struct osd_wal_hdr *w = smp_load_acquire(&osd_wal);

	if (w == NULL)
		return 0;
	return w->wh_head - w->wh_tail;
}

/*
 * Copy the i-th live record (i == 0 is the oldest, at tail) out of CXL, with an
 * invalidate first so a recovering restart/peer reads the real bytes rather
 * than a stale cacheline. Validates magic + csum and returns -EBADF/-EBADMSG on
 * a torn or never-written slot so the caller can skip it.
 */
int osd_cxl_wal_peek(__u64 i, struct osd_wal_rec *out)
{
	struct osd_wal_hdr *w = smp_load_acquire(&osd_wal);
	struct osd_wal_rec *rec;
	u64 live, slot;

	if (w == NULL)
		return -ENODEV;
	live = w->wh_head - w->wh_tail;
	if (i >= live)
		return -ERANGE;

	slot = (w->wh_tail + i) % osd_wal_nslots;
	rec  = (struct osd_wal_rec *)osd_wal_slot(slot);
	invalidate_region(rec, OSD_WAL_REC_SIZE);
	memcpy(out, rec, sizeof(*out));

	if (out->wr_magic != OSD_WAL_REC_MAGIC)
		return -EBADF;
	if (osd_wal_csum(out) != out->wr_csum)
		return -EBADMSG;
	return 0;
}

/*
 * The recovery driver finished re-applying every live record: drain the ring
 * (tail = head), flush the cursor, and re-enable append + trim.
 */
void osd_cxl_wal_replay_done(void)
{
	struct osd_wal_hdr *w = smp_load_acquire(&osd_wal);

	if (w != NULL) {
		spin_lock(&osd_wal_lock);
		w->wh_tail = w->wh_head;
		flush_region_and_sfence(&w->wh_tail, sizeof(w->wh_tail));
		spin_unlock(&osd_wal_lock);
	}
	WRITE_ONCE(osd_wal_replay_pending, false);
	CWARN("osd_cxl_wal: replay_done; ring drained, append re-enabled\n");
}

/*
 * [durable-wal 1] Record a replay run's outcome into the persistent counters
 * (visible via osd_wal_status and the osd_wal_replay* params). Called once per
 * driver run, even on a partial/aborted pass, so the recovery outcome survives
 * dmesg rotation -- the loud CWARN summary alone would not.
 */
void osd_cxl_wal_account_replay(__u64 applied, __u64 skipped,
				__u64 lost, __u64 bad)
{
	atomic64_inc(&osd_wal_c_replay_calls);
	atomic64_add(applied, &osd_wal_c_replayed);
	atomic64_add(skipped, &osd_wal_c_replay_skipped);
	atomic64_add(lost,    &osd_wal_c_replay_lost);
	atomic64_add(bad,     &osd_wal_c_replay_bad);
}
