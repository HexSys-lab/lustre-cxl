/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Per-MDT CXL write-ahead log for osd-zfs metadata synchronization.
 * Records contain an object FID, transaction group and attributes.
 * Committed ZFS transaction groups permit trimming the ring; pending
 * replay blocks append and trim until the replay driver finishes.
 */
#ifndef _OSD_CXL_WAL_H
#define _OSD_CXL_WAL_H

#include <linux/types.h>
#include <linux/atomic.h>
#include <lu_object.h>		/* struct lu_attr, struct lu_fid */

#define OSD_WAL_HDR_MAGIC	0x4F57414CU	/* 'OWAL' */
#define OSD_WAL_REC_MAGIC	0x5257414CU	/* 'RWAL' */
#define OSD_WAL_VERSION		3		/* head/tail ring */
/*
 * Fixed record stride. osd_wal_rec_log_bytes controls the flushed byte
 * count; the record occupies OSD_WAL_REC_SIZE bytes.
 */
#define OSD_WAL_REC_SIZE	512u		/* slot stride (also on-stack rec
						 * size -- keep <= 512 to stay well
						 * under -Wframe-larger-than) */
#define OSD_WAL_REC_HDR		116u		/* bytes before wr_payload (asserted) */
#define OSD_WAL_REC_LOG_DEFAULT	512u		/* realistic create footprint */
#define OSD_WAL_TOTAL		(64UL << 20)	/* 64 MiB region, per MDT */
/* each MDT owns a disjoint region; reserve this many at the
 * TOP of the CXL pool (away from the low-growing bump allocator). 8 x 64 MiB
 * = 512 MiB reserved. MDT index must be < OSD_WAL_MAX_MDT. */
#define OSD_WAL_MAX_MDT		8

/*
 * A record stores the object FID and attributes for metadata replay.
 * Initialization checks that the record fits OSD_WAL_REC_SIZE.
 */
struct osd_wal_rec {
	__u32		wr_magic;
	__u32		wr_len;
	__u64		wr_txg;
	struct lu_fid	wr_fid;
	__u64		wr_mode;
	__u64		wr_uid;
	__u64		wr_gid;
	__u64		wr_size;
	__u64		wr_blocks;
	__u64		wr_nlink;
	__u64		wr_flags;
	__s64		wr_atime;
	__s64		wr_mtime;
	__s64		wr_ctime;
	__u32		wr_csum;	/* crc32 over [0, wr_csum) */
	/*
	 * Reserved payload bytes, zeroed on append. The payload starts at
	 * OSD_WAL_REC_HDR, checked during initialization.
	 */
	__u8		wr_payload[OSD_WAL_REC_SIZE - OSD_WAL_REC_HDR];
};

/* At the base of the CXL region.
 * head/tail ring: live records are [wh_tail, wh_head).
 * head advances on append; tail advances on trim (when ZFS commits the txg).
 * Both are per-MDT/private and guarded by a per-MDS spinlock (not in CXL). */
struct osd_wal_hdr {
	__u32		wh_magic;
	__u32		wh_version;
	__u32		wh_mdt_index;	/* owning MDT (self-id) */
	__u32		wh_pad;
	__u64		wh_total;
	__u64		wh_nslots;
	__u64		wh_head;	/* append cursor (monotonic) */
	__u64		wh_tail;	/* oldest un-committed */
};

/* mdt_index selects this MDT's private region. */
int  osd_cxl_wal_init(int mdt_index);
void osd_cxl_wal_fini(void);
bool osd_cxl_wal_ready(void);
void osd_cxl_wal_note_fallback(void);
int  osd_cxl_wal_append(__u64 txg, const struct lu_fid *fid,
			const struct lu_attr *la);
/* trim records whose txg has committed to ZFS (GC). */
void osd_cxl_wal_trim(__u64 committed_txg);

/*
 * Recovery support.
 * When osd_cxl_wal_init() re-attaches to a ring that survived a crash (head >
 * tail), append and trim are BLOCKED (osd_cxl_wal_replay_pending() == true) so
 * the un-replayed records are neither overwritten nor GC'd; osd_object_sync()
 * falls back to txg_wait_synced meanwhile. The osd-zfs replay driver walks the
 * live records with _peek(), re-applies each, then calls _replay_done() to
 * drain the ring and re-enable append.
 */
bool  osd_cxl_wal_replay_pending(void);
__u64 osd_cxl_wal_live_count(void);
int   osd_cxl_wal_peek(__u64 i, struct osd_wal_rec *out);
void  osd_cxl_wal_replay_done(void);
/* record a replay run's outcome into the persistent counters / osd_wal_status */
void  osd_cxl_wal_account_replay(__u64 applied, __u64 skipped,
				 __u64 lost, __u64 bad);

#endif /* _OSD_CXL_WAL_H */
