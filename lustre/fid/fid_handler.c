// SPDX-License-Identifier: GPL-2.0

/*
 * Copyright (c) 2007, 2010, Oracle and/or its affiliates. All rights reserved.
 * Use is subject to license terms.
 *
 * Copyright (c) 2011, 2017, Intel Corporation.
 */

/*
 * This file is part of Lustre, http://www.lustre.org/
 *
 * Lustre Sequence Manager
 *
 * Author: Yury Umanets <umka@clusterfs.com>
 */

#define DEBUG_SUBSYSTEM S_FID

#include <libcfs/libcfs.h>
#include <linux/module.h>
#include <obd.h>
#include <obd_class.h>
#include <dt_object.h>
#include <obd_support.h>
#include <lustre_req_layout.h>
#include <lustre_fid.h>
#include <lustre_fld.h>	/* [cxl-direct F1] fld_cxl_domain_lock/unlock */
#include <cacheline.h>
#include <fid_cxl_alloc.h>
#include "fid_internal.h"

/* Assigns client to sequence controller node. */
int seq_server_set_cli(const struct lu_env *env, struct lu_server_seq *seq,
		       struct lu_client_seq *cli)
{
	int rc = 0;
	ENTRY;

	/*
	 * Ask client for new range, assign that range to ->seq_space and write
	 * seq state to backing store should be atomic.
	 */
	mutex_lock(&seq->lss_mutex);

	if (!cli) {
		CDEBUG(D_INFO, "%s: Detached sequence client\n", seq->lss_name);
		seq->lss_cli = NULL;
		GOTO(out_up, rc = 0);
	}

	if (seq->lss_cli) {
		CDEBUG(D_HA, "%s: Sequence controller is already assigned\n",
		       seq->lss_name);
		GOTO(out_up, rc = -EEXIST);
	}

	CDEBUG(D_INFO, "%s: Attached sequence controller %s\n",
	       seq->lss_name, cli->lcs_name);

	seq->lss_cli = cli;
	cli->lcs_space.lsr_index = seq->lss_site->ss_node_id;
	EXIT;
out_up:
	mutex_unlock(&seq->lss_mutex);
	return rc;
}
EXPORT_SYMBOL(seq_server_set_cli);
/*
 * allocate \a w units of sequence from range \a from.
 */
static inline void range_alloc(struct lu_seq_range *to,
			       struct lu_seq_range *from,
			       __u64 width)
{
	width = min(lu_seq_range_space(from), width);
	to->lsr_start = from->lsr_start;
	to->lsr_end = from->lsr_start + width;
	from->lsr_start += width;
}

/**
 * __seq_server_alloc_super() - allocate new super sequence
 * @seq: server sequence from which the super sequence will be derived
 * @out: (Output Param) store the returned super seq range
 * @env: execution environment
 *
 * On controller node, allocate new super sequence for regular sequence server.
 * As this super sequence controller, this node suppose to maintain fld
 * and update index. @out range always has correct mds node number of requester
 * (Super sequence is pool of sequence number. Server sequence is a subset of
 *  sequence number allocated from super sequence pool)
 *
 * Return:
 * * %0: Success
 * * %negative: Failure
 */
static int __seq_server_alloc_super(struct lu_server_seq *seq,
				    struct lu_seq_range *out,
				    const struct lu_env *env)
{
	struct lu_seq_range *space = &seq->lss_space;
	bool cxl_path = (!seq->lss_dev && seq->lss_obj);
	int rc;
	ENTRY;

	/*
	 * CXL path: super-sequence allocation on the on-CXL lsr_start
	 * cursor, serialised under the FLD domain lock ([cxl-direct F1]).
	 *
	 * History: v1 serialised the whole refresh -> range_alloc ->
	 * seq_store_update sequence under cxl_seq_lock; v2 (4af60c593)
	 * replaced that with a bare cmpxchg loop, which is NOT atomic
	 * between hosts on this non-coherent CXL part (28-50% lost CAS
	 * measured) — two live writers could reserve overlapping ranges.
	 * v3 (this code) advances the cursor inside one short
	 * gate -> grant -> TAS hold; the cross-node grant provides what
	 * the hardware CAS cannot.  lsr_end is treated as immutable here;
	 * refill remains a separately-serialised cold path.
	 *
	 * On the non-CXL path (lss_dev != NULL) — currently -EOPNOTSUPP
	 * in seq_store_update — the legacy refresh-then-range_alloc flow
	 * is preserved in case future work resurrects DT-backed storage.
	 */
	if (cxl_path) {
		struct lu_seq_range *obj_le =
			(struct lu_seq_range *)seq->lss_obj;
		__u64 end_fixed;
		__u64 old_start, new_end;
		bool is_cxl;
		u64 t0;

		is_cxl = (fid_cxl_base() != NULL) && fid_cxl_device_present();

		/*
		 * NOTE: lsr_index / lsr_flags on @out are the REQUESTER's
		 * identity (caller sets them before entry):
		 *  - RPC path: seq_handler() copies them from the client
		 *    request (tmp->lsr_index / tmp->lsr_flags).
		 *  - LOCAL_SERVER path: seq_client_alloc_super() calls
		 *    fld_range_set_mdt/ost() on &seq->lcs_space, and
		 *    lsr_index was initialised from ss_site->ss_node_id by
		 *    seq_server_set_cli().
		 * We must NOT overwrite them from obj_le (seq_ctrl_root):
		 * doing so stamped every super-sequence as ":0:mdt" and
		 * broke FLD ownership for MDT1 and OSTs.
		 *
		 * lsr_flags == 0 is VALID: LU_SEQ_RANGE_MDT is wire-defined
		 * as 0x0.  [cxl-direct review fix] Validate BEFORE advancing
		 * the cursor — previously a bad-flags caller had already
		 * consumed (and leaked) a super-sequence slab by the time
		 * this check ran.
		 */
		if (out->lsr_flags != LU_SEQ_RANGE_MDT &&
		    out->lsr_flags != LU_SEQ_RANGE_OST) {
			atomic_long_inc(&seq_cxl_cursor_fail);
			CERROR("%s: __seq_server_alloc_super: caller passed unknown lsr_flags=0x%x for "DRANGE" (expected LU_SEQ_RANGE_MDT=0x%x or LU_SEQ_RANGE_OST=0x%x)\n",
			       seq->lss_name, out->lsr_flags, PRANGE(out),
			       (unsigned)LU_SEQ_RANGE_MDT,
			       (unsigned)LU_SEQ_RANGE_OST);
			RETURN(-EINVAL);
		}

		/*
		 * [cxl-direct F1] Cursor advance under the FLD domain lock
		 * (gate -> grant -> CXL TAS), replacing the bare cross-host
		 * cmpxchg loop introduced by 4af60c593.
		 *
		 * Why: the S6/S7 probe measured 28-50% LOST CAS between
		 * hosts on this non-coherent CXL part — two nodes can both
		 * "win" a CAS on their locally cached line and reserve
		 * overlapping super-sequences => duplicate FIDs.  With
		 * CXL_DIRECT enabled (a second live cursor writer) the bare
		 * CAS is a silent-corruption bug.  Super-sequence allocation
		 * is a cold, amortised path; a short bounded cross-node
		 * critical section is the correct trade.  See
		 * docs/cxl-redesign/08-write-coordination-target.md (F1/A1).
		 *
		 * The section below is non-sleeping (pure CXL loads/stores +
		 * flush), as the tier-1 gate spinlock requires.
		 */
		t0 = ktime_get_ns();
		fld_cxl_domain_lock();

		if (is_cxl)
			invalidate_region(obj_le, sizeof(*obj_le));

		end_fixed = le64_to_cpu(READ_ONCE(obj_le->lsr_end));
		old_start = le64_to_cpu(READ_ONCE(obj_le->lsr_start));

		if (!end_fixed || old_start > end_fixed) {
			fld_cxl_domain_unlock();
			atomic_long_inc(&seq_cxl_cursor_fail);
			CERROR("%s: super-sequence space is corrupt: start=%llu end=%llu\n",
			       seq->lss_name,
			       (unsigned long long)old_start,
			       (unsigned long long)end_fixed);
			RETURN(-EIO);
		}

		if (old_start >= end_fixed) {
			fld_cxl_domain_unlock();
			atomic_long_inc(&seq_cxl_cursor_fail);
			CERROR("%s: Sequences space is exhausted\n",
			       seq->lss_name);
			RETURN(-ENOSPC);
		}

		new_end = old_start + seq->lss_width;
		if (new_end > end_fixed)
			new_end = end_fixed;
		if (new_end <= old_start) {
			fld_cxl_domain_unlock();
			atomic_long_inc(&seq_cxl_cursor_fail);
			CERROR("%s: zero-width super-sequence at cursor %llu (end %llu)\n",
			       seq->lss_name,
			       (unsigned long long)old_start,
			       (unsigned long long)end_fixed);
			RETURN(-ENOSPC);
		}

		WRITE_ONCE(obj_le->lsr_start, cpu_to_le64(new_end));
		if (is_cxl)
			flush_region_and_sfence(&obj_le->lsr_start,
						sizeof(obj_le->lsr_start));

		/*
		 * Refresh lss_space from on-media state while still inside
		 * the domain hold so the snapshot is consistent with our own
		 * advance (previously this re-read raced with peers between
		 * the CAS and the read).
		 */
		if (is_cxl)
			invalidate_region(obj_le, sizeof(*obj_le));
		range_le_to_cpu(space, obj_le);

		fld_cxl_domain_unlock();

		atomic_long_add(ktime_get_ns() - t0,
				&seq_cxl_cursor_lock_held_ns);
		atomic_long_inc(&seq_cxl_server_cursor_advance);
		pr_info("[CXL_SEQ_AUDIT] super-alloc path=LOCAL_SERVER seq=%s node=%u old_start=%llu new_start=%llu end=%llu\n",
			seq->lss_name,
			seq->lss_site ? seq->lss_site->ss_node_id : (__u32)-1,
			(unsigned long long)old_start,
			(unsigned long long)new_end,
			(unsigned long long)end_fixed);

		out->lsr_start = old_start;
		out->lsr_end = new_end;
		/*
		 * lsr_index / lsr_flags on @out are the requester's
		 * identity and were validated BEFORE the cursor advance
		 * above; lss_space was refreshed inside the domain hold.
		 */
		goto fld_insert;
	}

	/* Non-CXL legacy path (kept for completeness; see seq_store_update). */
	if (!lu_seq_range_is_sane(space)) {
		CERROR("%s: super-sequence space is corrupt: "DRANGE"\n",
		       seq->lss_name, PRANGE(space));
		RETURN(-EIO);
	}

	if (lu_seq_range_is_exhausted(space)) {
		CERROR("%s: Sequences space is exhausted\n",
		       seq->lss_name);
		RETURN(-ENOSPC);
	}

	range_alloc(out, space, seq->lss_width);
	rc = seq_store_update(env, seq, out, 1 /* sync */);
	if (rc)
		RETURN(rc);

fld_insert:
	LCONSOLE_INFO("%s: super-sequence " DRANGE " allocated\n",
		      seq->lss_name, PRANGE(out));

	{
		struct lu_server_fld *fld = seq->lss_site->ss_server_fld;

		if (fld) {
			int rc2;

			pr_info("[CXL_FID]: Inserting super-sequence into FLD %s: "DRANGE" (requester idx=%u flags=0x%x)\n",
				fld->lsf_name, PRANGE(out),
				out->lsr_index, out->lsr_flags);
			mutex_lock(&fld->lsf_lock);
			rc2 = fld_insert_entry(env, fld, out);
			mutex_unlock(&fld->lsf_lock);
			if (rc2) {
				CERROR("%s: Failed to insert super-sequence into FLD: rc = %d\n",
				       seq->lss_name, rc2);
				RETURN(rc2);
			}
		} else {
			CERROR("%s: No server FLD available to insert super-sequence\n",
			       seq->lss_name);
			RETURN(-ENODEV);
		}
	}

	RETURN(0);
}

int seq_server_alloc_super(struct lu_server_seq *seq,
			   struct lu_seq_range *out,
			   const struct lu_env *env)
{
	int rc;
	ENTRY;

	mutex_lock(&seq->lss_mutex);
	rc = __seq_server_alloc_super(seq, out, env);
	mutex_unlock(&seq->lss_mutex);

	RETURN(rc);
}

/**
 * seq_server_push_reserve - push one pre-fetched super-seq range into the
 * per-MDT reservation ring.
 *
 * Called by mount-time code (e.g. mdt_handler.c) after obtaining a range
 * via seq_server_alloc_super() so that future lss_space exhaustions are
 * served from the ring without contacting the controller again.
 *
 * The caller must hold seq->lss_mutex.  Returns 0 on success, -ENOSPC if
 * the ring is full.
 */
int seq_server_push_reserve(struct lu_server_seq *seq,
			    const struct lu_seq_range *range)
{
	int tail;

	if (!seq || !range || !lu_seq_range_is_sane(range))
		return -EINVAL;

	if (READ_ONCE(seq->lss_reserve_count) >= LSS_RESERVE_DEPTH)
		return -ENOSPC;

	tail = seq->lss_reserve_tail;
	seq->lss_reserve[tail] = *range;
	WRITE_ONCE(seq->lss_reserve_tail, (tail + 1) % LSS_RESERVE_DEPTH);
	WRITE_ONCE(seq->lss_reserve_count, seq->lss_reserve_count + 1);

	CDEBUG(D_INFO, "%s: pushed reserve "DRANGE" (count=%d)\n",
	       seq->lss_name, PRANGE(range),
	       READ_ONCE(seq->lss_reserve_count));
	return 0;
}
EXPORT_SYMBOL(seq_server_push_reserve);

int seq_server_alloc_spec(struct lu_server_seq *seq,
			  struct lu_seq_range *spec,
			  const struct lu_env *env)
{
	struct lu_seq_range *space = &seq->lss_space;
	int rc = -ENOSPC;
	ENTRY;

	/*
	 * In some cases (like recovery after a disaster)
	 * we may need to allocate sequences manually
	 * Notice some sequences can be lost if requested
	 * range doesn't start at the beginning of current
	 * free space. Also notice it's not possible now
	 * to allocate sequences out of natural order.
	 */
	if (spec->lsr_start >= spec->lsr_end)
		RETURN(-EINVAL);
	if (spec->lsr_flags != LU_SEQ_RANGE_MDT &&
	    spec->lsr_flags != LU_SEQ_RANGE_OST)
		RETURN(-EINVAL);

	mutex_lock(&seq->lss_mutex);
	if (spec->lsr_start >= space->lsr_start) {
		space->lsr_start = spec->lsr_end;
		rc = seq_store_update(env, seq, spec, 1 /* sync */);

		LCONSOLE_INFO("%s: "DRANGE" sequences allocated: rc = %d \n",
			      seq->lss_name, PRANGE(spec), rc);
	}
	mutex_unlock(&seq->lss_mutex);

	RETURN(rc);
}

static int __seq_set_init(const struct lu_env *env,
			  struct lu_server_seq *seq)
{
	struct lu_seq_range *space = &seq->lss_space;
	int rc;

	range_alloc(&seq->lss_lowater_set, space, seq->lss_set_width);
	range_alloc(&seq->lss_hiwater_set, space, seq->lss_set_width);

	rc = seq_store_update(env, seq, NULL, 1);

	return rc;
}

/*
 * This function implements new seq allocation algorithm using async
 * updates to seq file on disk. ref bug 18857 for details.
 * there are four variable to keep track of this process
 *
 * lss_space; - available lss_space
 * lss_lowater_set; - lu_seq_range for all seqs before barrier, i.e. safe to use
 * lss_hiwater_set; - lu_seq_range after barrier, i.e. allocated but may be
 *                    not yet committed
 *
 * when lss_lowater_set reaches the end it is replaced with hiwater one and
 * a write operation is initiated to allocate new hiwater range.
 * if last seq write opearion is still not committed, current operation is
 * flaged as sync write op.
 */
static int range_alloc_set(const struct lu_env *env,
			   struct lu_seq_range *out,
			   struct lu_server_seq *seq)
{
	struct lu_seq_range *space = &seq->lss_space;
	struct lu_seq_range *loset = &seq->lss_lowater_set;
	struct lu_seq_range *hiset = &seq->lss_hiwater_set;
	int rc = 0;

	if (lu_seq_range_is_zero(loset))
		__seq_set_init(env, seq);

	if (CFS_FAIL_CHECK(OBD_FAIL_SEQ_ALLOC)) /* exhaust set */
		loset->lsr_start = loset->lsr_end;

	if (lu_seq_range_is_exhausted(loset)) {
		/* reached high water mark. */
		struct lu_device *dev = seq->lss_site->ss_lu->ls_top_dev;
		int obd_num_clients = dev->ld_obd->obd_num_exports;
		__u64 set_sz;

		/* calculate new seq width based on number of clients */
		set_sz = max(seq->lss_set_width,
			     obd_num_clients * seq->lss_width);
		set_sz = min(lu_seq_range_space(space), set_sz);

		/* Switch to hiwater range now */
		*loset = *hiset;
		/* allocate new hiwater range */
		range_alloc(hiset, space, set_sz);

		/* update ondisk seq with new *space */
		rc = seq_store_update(env, seq, NULL, seq->lss_need_sync);
	}

	LASSERTF(!lu_seq_range_is_exhausted(loset) ||
		 lu_seq_range_is_sane(loset),
		 DRANGE"\n", PRANGE(loset));

	if (rc == 0)
		range_alloc(out, loset, seq->lss_width);

	RETURN(rc);
}

/**
 * seq_server_check_and_alloc_super() - Check if the sequence server has
 * sequence available
 * @env: execution environment
 * @seq: server sequence
 *
 * Check if the sequence server has sequence available, if not, then
 * allocating super sequence from sequence manager (MDT0).
 *
 * Return:
 * * %0: if there is enough sequence or allocating new sequence succeeds
 * * %-ERRNO: if allocating new sequence fails
 */
int seq_server_check_and_alloc_super(const struct lu_env *env,
				     struct lu_server_seq *seq)
{
	struct lu_seq_range *space = &seq->lss_space;
	int rc = 0;

	ENTRY;

	/* Check if available space ends and allocate new super seq */
	if (lu_seq_range_is_exhausted(space)) {
		if (!seq->lss_cli) {
			CERROR("%s: No sequence controller is attached.\n",
			       seq->lss_name);
			RETURN(-ENODEV);
		}

		/*
		 * Per-MDT local reservation ring: consume pre-fetched ranges
		 * instead of contacting the controller.
		 *
		 * The ring is populated at mount time (or by a helper that
		 * calls seq_server_alloc_super proactively before the hot
		 * path) via seq->lss_reserve[].  When the ring is non-empty
		 * we pop one slot, set lss_space, and fall through to the
		 * FLD-insertion and CXL-persist paths below.  This reduces
		 * global CXL seq-lock contention at mount time when multiple
		 * MDTs race for super-sequences.
		 *
		 * Ranges stored in the ring have NOT yet been inserted into
		 * the local FLD, so we must still do the FLD insertion here.
		 */
		if (READ_ONCE(seq->lss_reserve_count) > 0) {
			int head = seq->lss_reserve_head;

			*space = seq->lss_reserve[head];
			WRITE_ONCE(seq->lss_reserve_head,
				   (head + 1) % LSS_RESERVE_DEPTH);
			WRITE_ONCE(seq->lss_reserve_count,
				   seq->lss_reserve_count - 1);
			LASSERT(lu_seq_range_is_sane(space));
			/*
			 * [cxl-direct F2] Ring ranges were obtained via
			 * seq_server_alloc_super(), which FLD-registers them
			 * itself — they are never CXL_DIRECT.  This path
			 * bypasses seq_client_alloc_super(), so explicitly
			 * clear the provenance flag here: a stale 1 from an
			 * earlier CXL_DIRECT alloc would bypass the
			 * shared-cache skip-guard below and double-insert a
			 * controller-registered range (fld_fix_new_list
			 * LASSERT panic).
			 */
			if (seq->lss_cli)
				seq->lss_cli->lcs_super_from_cxl_direct = 0;
			/*
			 * [cxl-direct review round 4] Ring pops were
			 * invisible (CDEBUG only) — they silently absorb
			 * up to LSS_RESERVE_DEPTH exhaustion events that an
			 * operator expects to reach CXL_DIRECT/RPC.
			 */
			atomic_long_inc(&seq_cxl_reserve_ring_pops);
			CDEBUG(D_INFO,
			       "%s: consumed local reserve, "DRANGE
			       " (reserve_count=%d)\n",
			       seq->lss_name, PRANGE(space),
			       READ_ONCE(seq->lss_reserve_count));
			/* Fall through to persist_space and FLD insert below */
			goto persist_space;
		}

		rc = seq_client_alloc_super(seq->lss_cli, env);
		if (rc) {
			CDEBUG(D_HA,
			       "%s: Can't allocate super-sequence: rc = %d\n",
			       seq->lss_name, rc);
			RETURN(rc);
		}

		/* Saving new range to allocation space. */
		*space = seq->lss_cli->lcs_space;
		LASSERT(lu_seq_range_is_sane(space));

persist_space:
		/*
		 * Persist the newly obtained super-sequence range to CXL
		 * storage immediately.  __seq_server_alloc_meta may re-read
		 * lss_space from CXL (invalidate+memcpy path) to guard against
		 * concurrent updates from a peer node.  Without this write the
		 * CXL slot still holds the old exhausted range, causing that
		 * re-read to overwrite the in-memory lss_space with stale data
		 * and return a zero-width meta-sequence to the caller.  Under
		 * concurrent load this wastes one super-sequence chunk per
		 * request until the controller's space is exhausted.
		 *
		 * This only applies to the memory-backed (CXL or OBD_ALLOC)
		 * storage path where lss_dev is NULL; the traditional DT path
		 * persists via its own transaction mechanism.
		 */
		if (!seq->lss_dev && seq->lss_obj) {
			/* out=NULL: persist lss_space only; sync=0: no forced sync */
			rc = seq_store_update(env, seq, NULL, 0);
			if (rc) {
				CERROR("%s: Failed to persist new super-sequence to memory storage: rc = %d\n",
				       seq->lss_name, rc);
				RETURN(rc);
			}
		}

		/*
		 * Insert to local FLD only when super-sequence was allocated via
		 * remote path (no local controller bound to lcs_srv). If lcs_srv is
		 * set, local controller path already inserts in __seq_server_alloc_super().
		 */
		if (!seq->lss_cli->lcs_srv) {
			struct lu_server_fld *fld;
			bool from_direct =
				seq->lss_cli->lcs_super_from_cxl_direct;

			fld = seq->lss_site->ss_server_fld;
			if (fld) {
				/*
				 * Skip the local FLD insert when the server
				 * FLD cache lives in shared CXL memory AND
				 * the range came from the seq controller via
				 * RPC: in that flow MDT0 already inserted
				 * the range into the very same shared cache
				 * as part of __seq_server_alloc_super() on
				 * its side.  Re-inserting it here causes a
				 * double insert on a list already mutated by
				 * the controller and has been seen to trip
				 *   LASSERT(lu_seq_range_is_sane(c_range))
				 * inside fld_fix_new_list() (kernel panic).
				 *
				 * [cxl-direct F2] When the range was instead
				 * reserved by THIS node straight from the
				 * shared CXL cursor (CXL_DIRECT,
				 * lcs_super_from_cxl_direct), the controller
				 * never ran and nobody has registered the
				 * range yet — skipping here left every FID
				 * in the range unresolvable (the second
				 * Apr 23 failure, see docs/cxl-redesign/08).
				 * The allocating node is then the single
				 * registrar: exactly one insert per range,
				 * so the double-insert panic scenario does
				 * not apply.
				 *
				 * On non-CXL deployments fld->lsf_cache is a
				 * node-private DRAM structure, so
				 * fid_cxl_ptr_is_cxl() returns false and we
				 * fall through to the legacy insert path
				 * which is still required to populate the
				 * requester's own local FLD index.
				 */
				if (fld->lsf_cache &&
				    fid_cxl_ptr_is_cxl(fld->lsf_cache) &&
				    !from_direct) {
					pr_info("[CXL_SEQ_AUDIT] fld-register skip "DRANGE" on %s: shared CXL cache, controller already inserted\n",
						PRANGE(space), fld->lsf_name);
				} else {
					pr_info("[CXL_SEQ_AUDIT] fld-register insert "DRANGE" into FLD %s (path=%s, fld=%p, lsf_obj=%p)\n",
						PRANGE(space), fld->lsf_name,
						from_direct ? "CXL_DIRECT" :
							      "legacy",
						fld, fld->lsf_obj);
					mutex_lock(&fld->lsf_lock);
					rc = fld_insert_entry(env, fld, space);
					mutex_unlock(&fld->lsf_lock);
					pr_info("[CXL_SEQ_AUDIT] fld-register rc=%d for "DRANGE"\n",
						rc, PRANGE(space));
					if (from_direct) {
						if (rc == 0)
							atomic_long_inc(&seq_cxl_direct_fld_insert_ok);
						else
							atomic_long_inc(&seq_cxl_direct_fld_insert_fail);
					}
					/*
					 * Consume the provenance flag on BOTH
					 * outcomes.  On failure the
					 * CXL_DIRECT range stays unregistered
					 * (observable: direct_fld_insert_fail
					 * counter + CERROR + later lookup
					 * misses for the range) — that is
					 * strictly safer than leaving the
					 * flag set, which would force-insert
					 * the NEXT, possibly
					 * controller-registered, range and
					 * risk the double-insert panic.
					 */
					seq->lss_cli->lcs_super_from_cxl_direct = 0;
					if (rc != 0) {
						CERROR("%s: Failed to insert sequence "DRANGE
						       " into FLD: rc = %d%s\n",
						       seq->lss_name, PRANGE(space), rc,
						       from_direct ?
						       " (CXL_DIRECT range left UNREGISTERED)" :
						       "");
					}
				}
			} else {
				CERROR("%s: No server FLD available to insert super-sequence\n",
				       seq->lss_name);
				RETURN(-ENODEV);
			}
		}
	}

	if (lu_seq_range_is_zero(&seq->lss_lowater_set) && seq->lss_set_width)
		__seq_set_init(env, seq);

	RETURN(rc);
}
EXPORT_SYMBOL(seq_server_check_and_alloc_super);

static int __seq_server_alloc_meta(struct lu_server_seq *seq,
				   struct lu_seq_range *out,
				   const struct lu_env *env)
{
	struct lu_seq_range *space = &seq->lss_space;
	int rc = 0;

	ENTRY;

	if (!lu_seq_range_is_sane(space)) {
		CERROR("%s: meta-sequence space is corrupt: "DRANGE"\n",
		       seq->lss_name, PRANGE(space));
		RETURN(-EIO);
	}

restart:
	rc = seq_server_check_and_alloc_super(env, seq);
	if (rc < 0) {
		if (rc == -EINPROGRESS) {
			static int printed;

			if (printed++ % 8 == 0)
				LCONSOLE_INFO("%s: Waiting to contact MDT0000 to allocate super-sequence: rc = %d\n",
					      seq->lss_name, rc);
		} else {
			CERROR("%s: Allocated super-sequence failed: rc = %d\n",
			       seq->lss_name, rc);
		}
		RETURN(rc);
	}

	if (seq->lss_set_width) {
		rc = range_alloc_set(env, out, seq);
	} else {
		__u64 last_seq;

		/*
		 * CXL Storage Path: When using CXL shared memory for sequence
		 * storage, lss_dev is NULL (set in seq_store_init). In this case,
		 * we skip the dt_last_seq_get() call since there's no dt_device.
		 * The sequence state is maintained in CXL memory directly.
		 *
		 * DT Storage Path: When lss_dev is set, use traditional dt_device
		 * operations to get the last sequence from disk.
		 */
		if (seq->lss_dev) {
			/* Traditional DT storage path */
			rc = dt_last_seq_get(env, seq->lss_dev, &last_seq);
			if (!rc) {
				if (last_seq + 1 >= space->lsr_end) {
					LCONSOLE_INFO("%s: On disk last known sequence %#llx beyond super-sequence "
						      DRANGE", getting new super-sequence\n",
						      seq->lss_name, last_seq,
						      PRANGE(space));
					space->lsr_start = space->lsr_end;
					GOTO(restart, rc);
				}
				if (last_seq >= space->lsr_start) {
					LCONSOLE_INFO("%s: On disk last known sequence %#llx within super-sequence "
						      DRANGE", updating super-sequence\n",
						      seq->lss_name, last_seq,
						      PRANGE(space));
					space->lsr_start = last_seq + 1;
				}
			}
		} else if (seq->lss_obj) {
			struct lu_seq_range tmp_le;

			CDEBUG(D_INFO, "%s: Using CXL storage for sequence\n",
			       seq->lss_name);

			/*
			 * Invalidate the CPU cache lines for the CXL region,
			 * then copy the fresh bytes into a scratch buffer and
			 * convert to CPU byte-order.  Invalidating the cache
			 * alone is not sufficient; without the subsequent
			 * memcpy the stale in-memory lss_space would still be
			 * used by range_alloc(), potentially issuing sequence
			 * numbers that another node has already consumed via
			 * the shared CXL memory pool.
			 */
			invalidate_region((void *)seq->lss_obj,
					  sizeof(struct lu_seq_range));
			memcpy(&tmp_le, seq->lss_obj, sizeof(tmp_le));
			range_le_to_cpu(space, &tmp_le);
			if (!lu_seq_range_is_sane(space)) {
				CERROR("%s: CXL meta-sequence space is corrupt: "DRANGE"\n",
				       seq->lss_name, PRANGE(space));
				rc = -EIO;
			} else {
				rc = 0;
			}
		} else {
			CERROR("%s: Neither lss_dev nor lss_obj set\n",
			       seq->lss_name);
			rc = -EINVAL;
		}

		if (rc == 0) {
			range_alloc(out, space, seq->lss_width);
			rc = seq_store_update(env, seq, NULL, 1);
		}
	}

	if (rc != 0) {
		CERROR("%s: Allocated meta-sequence failed: rc = %d\n",
		       seq->lss_name, rc);
		RETURN(rc);
	}

	CDEBUG(D_INFO, "%s: Allocated meta-sequence " DRANGE"\n",
	       seq->lss_name, PRANGE(out));

	RETURN(rc);
}

int seq_server_alloc_meta(struct lu_server_seq *seq,
			  struct lu_seq_range *out,
			  const struct lu_env *env)
{
	int rc;
	ENTRY;

	mutex_lock(&seq->lss_mutex);
	rc = __seq_server_alloc_meta(seq, out, env);
	mutex_unlock(&seq->lss_mutex);

	RETURN(rc);
}
EXPORT_SYMBOL(seq_server_alloc_meta);

static int seq_server_handle(struct lu_site *site,
			     const struct lu_env *env,
			     __u32 opc, struct lu_seq_range *out)
{
	int rc;
	struct seq_server_site *ss_site;
	struct dt_device *dev;
	ENTRY;

	pr_info("[CXL_FID]: reached %s:%d\n", __func__, __LINE__);
	ss_site = lu_site2seq(site);

	switch (opc) {
	case SEQ_ALLOC_META:
		if (!ss_site->ss_server_seq) {
			rc = -EINVAL;
			CERROR("Sequence server is not initialized: rc = %d\n",
			       rc);
			RETURN(rc);
		}

		dev = ss_site->ss_server_seq->lss_dev;
		/* Skip read-only check if using CXL storage (lss_dev is NULL) */
		if (dev && dev->dd_rdonly)
			RETURN(-EROFS);

		rc = seq_server_alloc_meta(ss_site->ss_server_seq, out, env);
		break;
	case SEQ_ALLOC_SUPER:
		if (!ss_site->ss_control_seq) {
			rc = -EINVAL;
			CERROR("Sequence controller is not initialized: rc = %d\n",
			       rc);
			RETURN(rc);
		}

		dev = ss_site->ss_control_seq->lss_dev;
		/* Skip read-only check if using CXL storage (lss_dev is NULL) */
		if (dev && dev->dd_rdonly)
			RETURN(-EROFS);

		 rc = seq_server_alloc_super(ss_site->ss_control_seq, out, env);
		break;
	default:
		rc = -EINVAL;
		break;
	}

	RETURN(rc);
}

static int seq_handler(struct tgt_session_info *tsi)
{
	struct lu_seq_range	*out, *tmp;
	struct lu_site		*site;
	int			 rc;
	__u32			*opc;



	ENTRY;

	pr_info("[CXL_FID]: reached %s:%d\n", __func__, __LINE__);

	LASSERT(!(lustre_msg_get_flags(tgt_ses_req(tsi)->rq_reqmsg) & MSG_REPLAY));
	site = tsi->tsi_exp->exp_obd->obd_lu_dev->ld_site;
	LASSERT(site != NULL);

	opc = req_capsule_client_get(tsi->tsi_pill, &RMF_SEQ_OPC);
	if (opc) {
		out = req_capsule_server_get(tsi->tsi_pill, &RMF_SEQ_RANGE);
		if (!out)
			RETURN(err_serious(-EPROTO));

		tmp = req_capsule_client_get(tsi->tsi_pill, &RMF_SEQ_RANGE);

		/*
		 * seq client passed mdt id, we need to pass that using out
		 * range parameter
		 */
		out->lsr_index = tmp->lsr_index;
		out->lsr_flags = tmp->lsr_flags;
		rc = seq_server_handle(site, tsi->tsi_env, *opc, out);
	} else {
		rc = err_serious(-EPROTO);
	}

	RETURN(rc);
}

struct tgt_handler seq_handlers[] = {
TGT_SEQ_HDL(HAS_REPLY,	SEQ_QUERY,	seq_handler),
};
EXPORT_SYMBOL(seq_handlers);

/* context key constructor/destructor: seq_key_init, seq_key_fini */
LU_KEY_INIT_FINI(seq, struct seq_thread_info);

/* context key: seq_thread_key */
LU_CONTEXT_KEY_DEFINE(seq, LCT_MD_THREAD | LCT_DT_THREAD);

static void seq_server_debugfs_fini(struct lu_server_seq *seq)
{
	if (!seq)
		return;
		
	if (seq->lss_debugfs_entry)
		debugfs_remove_recursive(seq->lss_debugfs_entry);
}

static void seq_server_debugfs_init(struct lu_server_seq *seq)
{
	ENTRY;

	pr_info("[CXL_FID]: seq_server_debugfs_init for %s (seq=%p)\n", seq->lss_name, seq);

	seq->lss_debugfs_entry = debugfs_create_dir(seq->lss_name,
						    seq_debugfs_dir);

	pr_info("[CXL_FID]: Created debugfs entry at %p for %s\n", seq->lss_debugfs_entry, seq->lss_name);

	ldebugfs_add_vars(seq->lss_debugfs_entry,
			  seq_server_debugfs_list, seq);

	if (seq->lss_type == LUSTRE_SEQ_CONTROLLER)
		debugfs_create_file("fldb", 0644, seq->lss_debugfs_entry,
				    seq, &seq_fld_debugfs_seq_fops);
}

int seq_server_init(const struct lu_env *env, struct lu_server_seq *seq,
		    struct dt_device *dev, const char *prefix,
		    enum lu_mgr_type type, struct seq_server_site *ss,
		    bool set_batch_width, bool is_mdt)
{
	int rc, is_srv = (type == LUSTRE_SEQ_SERVER);
	ENTRY;

	pr_info("[CXL_FID]: seq_server_init starting for %s (seq=%p, type=%d, role=%s)\n",
		prefix, seq, type, is_mdt ? "MDT" : "OST");

	LASSERT(dev != NULL);
	LASSERT(prefix != NULL);
	LASSERT(ss != NULL);
	LASSERT(ss->ss_lu != NULL);

	/*
	 * Check all lu_fid fields are converted in fid_cpu_to_le() and friends
	 * and that there is no padding added by compiler to the struct.
	 */
	{
		struct lu_fid tst;

		BUILD_BUG_ON(sizeof(tst) != sizeof(tst.f_seq) +
			     sizeof(tst.f_oid) + sizeof(tst.f_ver));
	}

	seq->lss_cli = NULL;
	seq->lss_type = type;
	seq->lss_site = ss;
	seq->lss_debugfs_entry = NULL; /* Explicitly initialize to NULL */
	lu_seq_range_init(&seq->lss_space);

	lu_seq_range_init(&seq->lss_lowater_set);
	lu_seq_range_init(&seq->lss_hiwater_set);
	seq->lss_set_width = set_batch_width ? LUSTRE_SEQ_BATCH_WIDTH : 0;

	mutex_init(&seq->lss_mutex);

	seq->lss_width = is_srv ?
		LUSTRE_SEQ_META_WIDTH : LUSTRE_SEQ_SUPER_WIDTH;

	snprintf(seq->lss_name, sizeof(seq->lss_name),
		 "%s-%s", (is_srv ? "srv" : "ctl"), prefix);

	rc = seq_store_init(seq, env, dev, is_mdt);
	if (rc)
		GOTO(out, rc);
	/* Request backing store for saved sequence info. */
	rc = seq_store_read(seq, env);
	if (rc == -ENODATA) {

		/* Nothing is read, init by default value. */
		seq->lss_space = is_srv ?
			LUSTRE_SEQ_ZERO_RANGE :
			LUSTRE_SEQ_SPACE_RANGE;

		seq->lss_space.lsr_index = ss->ss_node_id;
		LCONSOLE_INFO("%s: No data found on store. Initialize space.\n",
			      seq->lss_name);

		rc = seq_store_update(env, seq, NULL, 0);
		if (rc) {
			CERROR("%s: Can't write space data: rc = %d\n",
			       seq->lss_name, rc);
		}
	} else if (rc) {
		CERROR("%s: Can't read space data: rc = %d\n",
		       seq->lss_name, rc);
		GOTO(out, rc);
	} else if (is_srv && !lu_seq_range_is_zero(&seq->lss_space) &&
		   ss->ss_server_fld != NULL) {
		/*
		 * Valid sequence range was recovered from persistent CXL memory.
		 * The FLD cache may be empty (e.g. after a fresh format) even
		 * though CXL sequence data persists across reboots.  Re-insert
		 * the recovered range so that subsequent FLD lookups succeed.
		 * fld_insert_entry silently ignores -EEXIST, so calling it when
		 * the range is already present (non-fresh remount) is safe.
		 *
		 * ss_server_fld is set by mdt_fld_init before mdt_seq_init is
		 * called, and is not torn down until after seq_server_fini, so
		 * it remains valid for the duration of seq_server_init.
		 */
		struct lu_server_fld *fld = ss->ss_server_fld;
		struct lu_seq_range full_range;
		int fld_rc;

		/*
		 * lss_space.lsr_start may have been advanced by prior
		 * meta-sequence allocations — only the remaining (unconsumed)
		 * range is persisted.  For FLD re-registration we need the
		 * full original super-sequence bounds so that every FID whose
		 * sequence falls in this MDT's super-seq block is resolvable
		 * after recovery.  Align the start down to the super-sequence
		 * boundary and derive the correct end.
		 *
		 * LUSTRE_SEQ_SUPER_WIDTH must be a power of 2 for the
		 * bit-mask alignment below to be correct.
		 */
		BUILD_BUG_ON(!is_power_of_2(LUSTRE_SEQ_SUPER_WIDTH));
		full_range = seq->lss_space;
		full_range.lsr_start = seq->lss_space.lsr_start &
				       ~(LUSTRE_SEQ_SUPER_WIDTH - 1);
		full_range.lsr_end   = full_range.lsr_start +
				       LUSTRE_SEQ_SUPER_WIDTH;

		mutex_lock(&fld->lsf_lock);
		fld_rc = fld_insert_entry(env, fld, &full_range);
		mutex_unlock(&fld->lsf_lock);
		if (fld_rc)
			CWARN("%s: failed to re-register recovered FLD range "
			      DRANGE": rc = %d\n",
			      seq->lss_name, PRANGE(&full_range), fld_rc);
	}

	if (is_srv) {
		LASSERT(lu_seq_range_is_sane(&seq->lss_space));
	} else {
		LASSERT(!lu_seq_range_is_zero(&seq->lss_space) &&
			lu_seq_range_is_sane(&seq->lss_space));
	}

	pr_info("[CXL_FID]: About to initialize debugfs for %s\n", seq->lss_name);
	seq_server_debugfs_init(seq);
	pr_info("[CXL_FID]: seq_server_init completed successfully for %s\n", seq->lss_name);

	EXIT;
out:
	if (rc) {
		pr_info("[CXL_FID]: seq_server_init failed with rc=%d, calling fini\n", rc);
		seq_server_fini(seq, env);
	}
	return rc;
}
EXPORT_SYMBOL(seq_server_init);

void seq_server_fini(struct lu_server_seq *seq,
		     const struct lu_env *env)
{
	ENTRY;

	pr_info("[CXL_FID]: seq_server_fini called (seq=%p)\n", seq);

	if (!seq) {
		pr_warn("[CXL_FID]: seq_server_fini called with NULL seq!\n");
		return;
	}

	pr_info("[CXL_FID]: Calling seq_server_debugfs_fini for %s\n", seq->lss_name);
	seq_server_debugfs_fini(seq);
	
	pr_info("[CXL_FID]: Calling seq_store_fini for %s\n", seq->lss_name);
	seq_store_fini(seq, env);

	pr_info("[CXL_FID]: seq_server_fini completed for %s\n", seq->lss_name);
	EXIT;
}
EXPORT_SYMBOL(seq_server_fini);

int seq_site_fini(const struct lu_env *env, struct seq_server_site *ss)
{
	if (!ss)
		RETURN(0);

	if (ss->ss_server_seq) {
		seq_server_fini(ss->ss_server_seq, env);
		/* Hybrid free auto-detects CXL vs OBD memory */
		fid_cxl_free_hybrid(ss->ss_server_seq, sizeof(struct lu_server_seq));
		ss->ss_server_seq = NULL;
	}

	if (ss->ss_control_seq) {
		seq_server_fini(ss->ss_control_seq, env);
		/* Hybrid free auto-detects CXL vs OBD memory */
		fid_cxl_free_hybrid(ss->ss_control_seq, sizeof(struct lu_server_seq));
		ss->ss_control_seq = NULL;
	}

	if (ss->ss_client_seq) {
		seq_client_fini(ss->ss_client_seq);
		fid_cxl_free_hybrid(ss->ss_client_seq, sizeof(struct lu_client_seq));
		ss->ss_client_seq = NULL;
	}

	RETURN(0);
}
EXPORT_SYMBOL(seq_site_fini);

int fid_server_mod_init(void)
{
	LU_CONTEXT_KEY_INIT(&seq_thread_key);
	return lu_context_key_register(&seq_thread_key);
}

void fid_server_mod_exit(void)
{
	lu_context_key_degister(&seq_thread_key);
}
