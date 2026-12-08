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

#include <linux/err.h>
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <obd.h>
#include <obd_class.h>
#include <obd_support.h>
#include <lustre_fid.h>
#include <lustre_fld.h>	/* [cxl-direct F1] fld_cxl_domain_lock/unlock */
/* mdc RPC locks */
#include <lustre_mdc.h>

#include "fid_internal.h"
#include <fid_cxl_alloc.h>

struct dentry *seq_debugfs_dir;

/*
 * [cxl-direct] Debug counters for the CXL_DIRECT allocation path and the
 * domain-locked cursor advance (F1/F2 in
 * docs/cxl-redesign/08-write-coordination-target.md).  Exposed read-only
 * via the `seq_cxl_stats` module parameter below — same pattern as
 * fld_grant_stats / fld_lookup_stats in fld_cache.c.  Shared with
 * fid_handler.c through fid_internal.h (same module).
 */
atomic_long_t seq_cxl_direct_alloc_total     = ATOMIC_LONG_INIT(0);
atomic_long_t seq_cxl_direct_alloc_fail      = ATOMIC_LONG_INIT(0);
atomic_long_t seq_cxl_direct_gate_blocked    = ATOMIC_LONG_INIT(0);
atomic_long_t seq_cxl_reserve_ring_pops      = ATOMIC_LONG_INIT(0);
atomic_long_t seq_cxl_direct_fld_insert_ok   = ATOMIC_LONG_INIT(0);
atomic_long_t seq_cxl_direct_fld_insert_fail = ATOMIC_LONG_INIT(0);
atomic_long_t seq_cxl_server_cursor_advance  = ATOMIC_LONG_INIT(0);
atomic_long_t seq_cxl_client_cursor_advance  = ATOMIC_LONG_INIT(0);
atomic_long_t seq_cxl_cursor_fail            = ATOMIC_LONG_INIT(0);
atomic_long_t seq_cxl_cursor_lock_held_ns    = ATOMIC_LONG_INIT(0);
/*
 * [cxl-direct] Head-to-head allocation latency.  One cluster run yields
 * both averages (ns per super-sequence allocation), so the CXL-vs-RPC
 * comparison never needs a second run:
 *   CXL_DIRECT : direct_alloc_ns / direct_alloc_total
 *   RPC (base) : rpc_alloc_ns    / rpc_alloc_total
 * direct_alloc_ns times the WHOLE seq_client_alloc_super_cxl() call;
 * cursor_lock_held_ns (above) is just its domain-locked critical section,
 * so (direct_alloc_ns - cursor_lock_held_ns) is the flush/setup overhead.
 * rpc_alloc_ns is the full client-observed cost of the controller RPC —
 * the round-trip CXL_DIRECT eliminates.  Captured on whichever path the
 * eval drives (step 1 disabled => RPC; step 2 enabled => CXL_DIRECT).
 */
atomic_long_t seq_cxl_direct_alloc_ns        = ATOMIC_LONG_INIT(0);
atomic_long_t seq_cxl_rpc_alloc_total        = ATOMIC_LONG_INIT(0);
atomic_long_t seq_cxl_rpc_alloc_ns           = ATOMIC_LONG_INIT(0);

/*
 * [cxl-direct F2] Opt-in switch for direct CXL-backed super-sequence
 * allocation on non-controller MDTs.  Default 0: behaviour is identical
 * to the disabled state (RPC to the seq controller).  Set to 1 on a
 * node to let its metadata seq client reserve super-sequences straight
 * from the shared CXL cursor (under the FLD domain lock, F1) and
 * register them in the shared FLD itself (F2).
 */
unsigned int seq_cxl_direct_enable;
module_param(seq_cxl_direct_enable, uint, 0644);
MODULE_PARM_DESC(seq_cxl_direct_enable,
		 "Allow non-controller MDTs to allocate super-sequences "
		 "directly from shared CXL (CXL_DIRECT) instead of RPC to "
		 "the seq controller (default 0; see "
		 "docs/cxl-redesign/08-write-coordination-target.md)");

static int seq_cxl_stats_show(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE,
		"direct_alloc_total=%lu\n"
		"direct_alloc_fail=%lu\n"
		"direct_gate_blocked=%lu\n"
		"reserve_ring_pops=%lu\n"
		"direct_fld_insert_ok=%lu\n"
		"direct_fld_insert_fail=%lu\n"
		"server_cursor_advance=%lu\n"
		"client_cursor_advance=%lu\n"
		"cursor_fail=%lu\n"
		"cursor_lock_held_ns=%lu\n"
		"direct_alloc_ns=%lu\n"
		"rpc_alloc_total=%lu\n"
		"rpc_alloc_ns=%lu\n",
		atomic_long_read(&seq_cxl_direct_alloc_total),
		atomic_long_read(&seq_cxl_direct_alloc_fail),
		atomic_long_read(&seq_cxl_direct_gate_blocked),
		atomic_long_read(&seq_cxl_reserve_ring_pops),
		atomic_long_read(&seq_cxl_direct_fld_insert_ok),
		atomic_long_read(&seq_cxl_direct_fld_insert_fail),
		atomic_long_read(&seq_cxl_server_cursor_advance),
		atomic_long_read(&seq_cxl_client_cursor_advance),
		atomic_long_read(&seq_cxl_cursor_fail),
		atomic_long_read(&seq_cxl_cursor_lock_held_ns),
		atomic_long_read(&seq_cxl_direct_alloc_ns),
		atomic_long_read(&seq_cxl_rpc_alloc_total),
		atomic_long_read(&seq_cxl_rpc_alloc_ns));
}

static const struct kernel_param_ops seq_cxl_stats_ops = {
	.get = seq_cxl_stats_show,
};
module_param_cb(seq_cxl_stats, &seq_cxl_stats_ops, NULL, 0444);
MODULE_PARM_DESC(seq_cxl_stats,
		 "Read-only diagnostics for the CXL_DIRECT sequence "
		 "allocation path (cursor advances, FLD self-registration, "
		 "domain-lock hold time).");

static int seq_client_rpc(struct lu_client_seq *seq,
			  struct lu_seq_range *output, __u32 opc,
			  const char *opcname)
{
	struct obd_export     *exp = seq->lcs_exp;
	struct ptlrpc_request *req;
	struct lu_seq_range   *out, *in;
	__u32                 *op;
	unsigned int           debug_mask;
	int                    rc;
	ENTRY;

	LASSERT(exp != NULL && !IS_ERR(exp));
	req = ptlrpc_request_alloc_pack(class_exp2cliimp(exp), &RQF_SEQ_QUERY,
					LUSTRE_MDS_VERSION, SEQ_QUERY);
	if (IS_ERR(req))
		RETURN(PTR_ERR(req));

	/* Init operation code */
	op = req_capsule_client_get(&req->rq_pill, &RMF_SEQ_OPC);
	*op = opc;

	/* Zero out input range, this is not recovery yet. */
	in = req_capsule_client_get(&req->rq_pill, &RMF_SEQ_RANGE);
	lu_seq_range_init(in);

	ptlrpc_request_set_replen(req);

	in->lsr_index = seq->lcs_space.lsr_index;
	if (seq->lcs_type == LUSTRE_SEQ_METADATA)
		fld_range_set_mdt(in);
	else
		fld_range_set_ost(in);

	if (opc == SEQ_ALLOC_SUPER) {
		req->rq_request_portal = SEQ_CONTROLLER_PORTAL;
		req->rq_reply_portal = MDC_REPLY_PORTAL;
		/*
		 * During allocating super sequence for data object,
		 * the current thread might hold the export of MDT0(MDT0
		 * precreating objects on this OST), and it will send the
		 * request to MDT0 here, so we can not keep resending the
		 * request here, otherwise if MDT0 is failed(umounted),
		 * it can not release the export of MDT0
		 */
		if (seq->lcs_type == LUSTRE_SEQ_DATA) {
			req->rq_no_resend = 1;
			req->rq_no_delay = 1;
		}
		debug_mask = D_CONSOLE;
	} else {
		if (seq->lcs_type == LUSTRE_SEQ_METADATA) {
			req->rq_reply_portal = MDC_REPLY_PORTAL;
			req->rq_request_portal = SEQ_METADATA_PORTAL;
		} else {
			req->rq_reply_portal = OSC_REPLY_PORTAL;
			req->rq_request_portal = SEQ_DATA_PORTAL;
		}

		debug_mask = D_INFO;
	}

	/* Allow seq client RPC during recovery time. */
	req->rq_allow_replay = 1;

	ptlrpc_at_set_req_timeout(req);

	rc = ptlrpc_queue_wait(req);

	if (rc)
		GOTO(out_req, rc);

	out = req_capsule_server_get(&req->rq_pill, &RMF_SEQ_RANGE);
	*output = *out;

	if (!lu_seq_range_is_sane(output)) {
		CERROR("%s: Invalid range received from server: "
		       DRANGE"\n", seq->lcs_name, PRANGE(output));
		GOTO(out_req, rc = -EINVAL);
	}

	if (lu_seq_range_is_exhausted(output)) {
		CERROR("%s: Range received from server is exhausted: "
		       DRANGE"]\n", seq->lcs_name, PRANGE(output));
		GOTO(out_req, rc = -EINVAL);
	}

	CDEBUG_LIMIT(debug_mask, "%s: Allocated %s-sequence "DRANGE"]\n",
		     seq->lcs_name, opcname, PRANGE(output));

	EXIT;
out_req:
	ptlrpc_req_put(req);
	return rc;
}

static int seq_client_alloc_super_cxl(struct lu_client_seq *seq)
{
	struct cxl_alloc_header *header;
	struct lu_seq_range *ctrl_space_le;
	__u64 end_fixed;
	__u64 old_start, new_start, new_end;
	struct lu_seq_range out;
	u64 t0;
	int rc = 0;
	ENTRY;

	if (!fid_cxl_ready())
		RETURN(-EINPROGRESS);

	header = (struct cxl_alloc_header *)fid_cxl_base();
	if (!header)
		RETURN(-ENODEV);

	/*
	 * Read the controller-range pointer from the header.  This is a
	 * single 64-bit word written once at init and read-mostly
	 * thereafter; a READ_ONCE (after an invalidate on real CXL)
	 * suffices and avoids the cold-path cxl_seq_lock.
	 */
	if (fid_cxl_device_present())
		invalidate_region(&header->seq_ctrl_root,
				  sizeof(header->seq_ctrl_root));
	if (!READ_ONCE(header->seq_ctrl_root))
		RETURN(-EINPROGRESS);

	if (!fid_cxl_offset_is_valid(header->seq_ctrl_root)) {
		CERROR("%s: Invalid seq_ctrl_root offset %zu\n",
		       seq->lcs_name, header->seq_ctrl_root);
		RETURN(-EIO);
	}

	ctrl_space_le = (struct lu_seq_range *)
		fid_cxl_offset_to_ptr(header->seq_ctrl_root);
	if (!ctrl_space_le)
		RETURN(-EIO);

	if (seq->lcs_space.lsr_index == (__u32)-1)
		RETURN(-EINPROGRESS);

	/*
	 * [cxl-direct F1] Super-sequence reservation under the FLD domain
	 * lock (gate -> grant -> CXL TAS), replacing the bare cross-host
	 * cmpxchg loop.  See the matching change in
	 * __seq_server_alloc_super() and
	 * docs/cxl-redesign/08-write-coordination-target.md (F1/A1): the
	 * S6/S7 probe measured 28-50% lost CAS between hosts on this
	 * non-coherent CXL part, so two live cursor writers (the
	 * controller + this CXL_DIRECT path) must not use raw CAS.
	 *
	 * lsr_start is a 64-bit little-endian word at a fixed offset in
	 * the controller range struct.  lsr_end is treated as immutable
	 * for the life of the controller range; the cold-path refill must
	 * be serialised separately (left as-is; refill is orders of
	 * magnitude rarer than super-seq allocation).  If lsr_flags /
	 * lsr_index change mid-flight we don't care: they are not
	 * modified by the super-seq allocation step.
	 *
	 * The held section is non-sleeping (CXL loads/stores + flush
	 * only), as the tier-1 gate spinlock requires.
	 */
	t0 = ktime_get_ns();
	fld_cxl_domain_lock();

	if (fid_cxl_device_present())
		invalidate_region(ctrl_space_le, sizeof(*ctrl_space_le));

	end_fixed = le64_to_cpu(READ_ONCE(ctrl_space_le->lsr_end));
	old_start = le64_to_cpu(READ_ONCE(ctrl_space_le->lsr_start));

	if (old_start >= end_fixed) {
		fld_cxl_domain_unlock();
		atomic_long_inc(&seq_cxl_cursor_fail);
		CERROR("%s: CXL_DIRECT super-sequence space exhausted (start=%llu end=%llu)\n",
		       seq->lcs_name,
		       (unsigned long long)old_start,
		       (unsigned long long)end_fixed);
		rc = -ENOSPC;
		GOTO(out, rc);
	}

	new_end = old_start + LUSTRE_SEQ_SUPER_WIDTH;
	if (new_end > end_fixed)
		new_end = end_fixed;
	new_start = new_end;
	if (new_start <= old_start) {
		fld_cxl_domain_unlock();
		atomic_long_inc(&seq_cxl_cursor_fail);
		CERROR("%s: CXL_DIRECT zero-width super-sequence at cursor %llu (end %llu)\n",
		       seq->lcs_name,
		       (unsigned long long)old_start,
		       (unsigned long long)end_fixed);
		rc = -ENOSPC;
		GOTO(out, rc);
	}

	WRITE_ONCE(ctrl_space_le->lsr_start, cpu_to_le64(new_start));
	if (fid_cxl_device_present())
		flush_region_and_sfence(&ctrl_space_le->lsr_start,
					sizeof(ctrl_space_le->lsr_start));

	fld_cxl_domain_unlock();

	atomic_long_add(ktime_get_ns() - t0, &seq_cxl_cursor_lock_held_ns);
	atomic_long_inc(&seq_cxl_client_cursor_advance);
	pr_info("[CXL_SEQ_AUDIT] super-alloc path=CXL_DIRECT seq=%s node_idx=%u old_start=%llu new_start=%llu end=%llu\n",
		seq->lcs_name, seq->lcs_space.lsr_index,
		(unsigned long long)old_start,
		(unsigned long long)new_start,
		(unsigned long long)end_fixed);
	
	// now, is a stack variable
	// fld_range_set_mdt() / in LU_SEQ_RANGE_MDT == 0x0, so it can
	// never clear pre-existing stuff in lsr_flags.
	
	// the [0x00000002c0000400-0x0000000300000400]:1:ost seq in the kernel panic
	// was the trigger for the remount after step 6 pre panic in
	// fld_fix_new_list().  Zero the range before filling it.

	memset(&out, 0, sizeof(out)); // ensure no stale flags from the stack
	out.lsr_start = old_start;
	out.lsr_end = new_end;
	out.lsr_index = seq->lcs_space.lsr_index;
	if (seq->lcs_type == LUSTRE_SEQ_METADATA)
		fld_range_set_mdt(&out);
	else
		fld_range_set_ost(&out);
	
	// flags check if __seq_server_alloc_super()
	// never let a range with unknown lsr_flags
	// reach FLD self-registration / the persistent FLDB.
	if (out.lsr_flags != LU_SEQ_RANGE_MDT &&
	    out.lsr_flags != LU_SEQ_RANGE_OST) {
		atomic_long_inc(&seq_cxl_cursor_fail);
		CERROR("%s: CXL_DIRECT produced unknown lsr_flags=0x%x for "DRANGE" (expected LU_SEQ_RANGE_MDT=0x%x or LU_SEQ_RANGE_OST=0x%x)\n",
		       seq->lcs_name, out.lsr_flags, PRANGE(&out),
		       (unsigned int)LU_SEQ_RANGE_MDT,
		       (unsigned int)LU_SEQ_RANGE_OST);
		GOTO(out, rc = -EINVAL);
	}

	seq->lcs_space = out;

out:
	RETURN(rc);
}

/* Request sequence-controller node to allocate new super-sequence. */
/* This function is used to allocate a new super-sequence. */
int seq_client_alloc_super(struct lu_client_seq *seq,
			   const struct lu_env *env)
{
	const char *alloc_path = "UNSET";
	u64 t_alloc = 0, alloc_ns = 0;	/* [cxl-direct] per-alloc latency */
	int rc;
	ENTRY;

	pr_info("[CXL_FID]: reached %s:%d\n", __func__, __LINE__);
	pr_info("[CXL_FID]: seq_client_alloc_super\n");

	mutex_lock(&seq->lcs_mutex);
	// if seq->lcs_srv is not null, it means we are using the server
	if (seq->lcs_srv) {
		alloc_path = "LOCAL_SERVER";
		/* controller registers its own ranges; never CXL_DIRECT */
		seq->lcs_super_from_cxl_direct = 0;
#ifdef HAVE_SEQ_SERVER
		LASSERT(env != NULL);
		/*
		 * The server-side __seq_server_alloc_super() no longer
		 * clobbers out->lsr_index / out->lsr_flags with the shared
		 * seq_ctrl_root's values, so the caller must supply the
		 * correct requester identity here (same as the RPC path in
		 * seq_client_rpc()).  lsr_index was set by
		 * seq_server_set_cli() to ss_site->ss_node_id; we only need
		 * to set the range kind flags here.
		 */
		if (seq->lcs_type == LUSTRE_SEQ_METADATA)
			fld_range_set_mdt(&seq->lcs_space);
		else
			fld_range_set_ost(&seq->lcs_space);
		rc = seq_server_alloc_super(seq->lcs_srv, &seq->lcs_space, env);
#else
		rc = 0;
#endif
	} else {
		/*
		 * [cxl-direct F2] Direct CXL-backed super-sequence
		 * allocation (CXL_DIRECT) for non-controller MDTs —
		 * re-enabled behind seq_cxl_direct_enable (default 0: the
		 * RPC path below runs, identical to the disabled state).
		 *
		 * The Apr 23 2026 failure that originally disabled this path
		 * is analysed in docs/cxl-redesign/08-write-coordination-
		 * target.md.  Its three root causes are each addressed:
		 *   - FLD rwlock living in CXL memory (fixed by a4c756411);
		 *   - bare cross-host cursor CAS losing updates (F1: the
		 *     advance now runs under the FLD domain lock);
		 *   - the allocated range never registered in FLD (F2:
		 *     lcs_super_from_cxl_direct below + the refined guard in
		 *     seq_server_check_and_alloc_super()).
		 */
		/*
		 * Snapshot the switch once so the alloc decision and the
		 * provenance-flag handling cannot diverge if an operator
		 * toggles the param mid-flight.
		 */
		unsigned int direct_enable = READ_ONCE(seq_cxl_direct_enable);

		if (direct_enable) {
			/*
			 * [cxl-direct review round 4] Every reason the
			 * enabled path can still fall through to RPC must be
			 * countable and named: the first cluster run spent a
			 * debugging cycle on an all-zero counter set because
			 * the old compound condition failed SILENTLY.
			 */
			const char *blocked = NULL;

			if (seq->lcs_type != LUSTRE_SEQ_METADATA) {
				blocked = "not-metadata-seq";
			} else if (!fid_cxl_force_alloc_enabled()) {
				blocked = "force_cxl_alloc=0";
			} else {
				int cxl_rc = fid_cxl_init();

				if (!fid_cxl_device_present()) {
					blocked = "no-cxl-dax-device(vzalloc-fallback?)";
				} else {
					alloc_path = "CXL_DIRECT";
					if (cxl_rc != 0 && !fid_cxl_ready()) {
						atomic_long_inc(&seq_cxl_direct_alloc_fail);
						rc = cxl_rc;
						GOTO(out, rc);
					}
					t_alloc = ktime_get_ns();
					rc = seq_client_alloc_super_cxl(seq);
					if (rc == 0) {
						alloc_ns = ktime_get_ns() - t_alloc;
						atomic_long_add(alloc_ns,
								&seq_cxl_direct_alloc_ns);
						seq->lcs_super_from_cxl_direct = 1;
						atomic_long_inc(&seq_cxl_direct_alloc_total);
					} else {
						atomic_long_inc(&seq_cxl_direct_alloc_fail);
					}
					GOTO(out, rc);
				}
			}

			atomic_long_inc(&seq_cxl_direct_gate_blocked);
			pr_info_ratelimited("[CXL_SEQ_AUDIT] CXL_DIRECT enabled but BLOCKED (%s) seq=%s — falling back to RPC\n",
					    blocked, seq->lcs_name);
		}

		/*
		 * Check whether the connection to seq controller has been
		 * setup (lcs_exp != NULL)
		 */
		if (!seq->lcs_exp) {
			rc = -EINPROGRESS;
			GOTO(out, rc);
		}
		alloc_path = "RPC";
		seq->lcs_super_from_cxl_direct = 0;
		t_alloc = ktime_get_ns();
		rc = seq_client_rpc(seq, &seq->lcs_space,
				    SEQ_ALLOC_SUPER, "super");
		if (rc == 0) {
			alloc_ns = ktime_get_ns() - t_alloc;
			atomic_long_add(alloc_ns, &seq_cxl_rpc_alloc_ns);
			atomic_long_inc(&seq_cxl_rpc_alloc_total);
		}
	}
out:
	if (rc == 0) {
		pr_info("[CXL_FID]: seq_client_alloc_super path=%s rc=0 alloc_ns=%llu "DRANGE"\n",
			alloc_path, (unsigned long long)alloc_ns,
			PRANGE(&seq->lcs_space));
	} else {
		pr_info("[CXL_FID]: seq_client_alloc_super path=%s rc=%d\n",
			alloc_path, rc);
	}
	mutex_unlock(&seq->lcs_mutex);
	RETURN(rc);
}

/* Request sequence-controller node to allocate new meta-sequence. */
/* This function is used to allocate a new meta-sequence. */
static int seq_client_alloc_meta(const struct lu_env *env,
				 struct lu_client_seq *seq)
{
	int rc;
	ENTRY;

	pr_info("[CXL_FID]: reached %s:%d\n", __func__, __LINE__);
	pr_info("[CXL_FID]: seq_client_alloc_meta\n");

	// if seq->lcs_srv is not null, it means we are using the server
	if (seq->lcs_srv) {
#ifdef HAVE_SEQ_SERVER
		LASSERT(env);
		rc = seq_server_alloc_meta(seq->lcs_srv, &seq->lcs_space, env);
#else
		rc = 0;
#endif
	} else {
		/*
		 * Do not allocate meta-sequences via direct CXL fast path here.
		 * Keep allocation on the existing RPC/server path so FLD entries
		 * remain synchronized with allocated ranges.
		 */

		do {
			/*
			 * If meta server return -EINPROGRESS or EAGAIN,
			 * it means meta server might not be ready to
			 * allocate super sequence from sequence controller
			 * (MDT0)yet
			 */
			rc = seq_client_rpc(seq, &seq->lcs_space,
					    SEQ_ALLOC_META, "meta");
			if (rc == -EINPROGRESS || rc == -EAGAIN)
				/*
				 * MDT0 is not ready, let's wait for 2
				 * seconds and retry.
				 */
				ssleep(2);

		} while (rc == -EINPROGRESS || rc == -EAGAIN);
	}

	RETURN(rc);
}

/* Allocate new sequence for client. */
static int seq_client_alloc_seq(const struct lu_env *env,
				struct lu_client_seq *seq, u64 *seqnr)
{
	int rc;
	ENTRY;

	LASSERT(lu_seq_range_is_sane(&seq->lcs_space));

	if (lu_seq_range_is_exhausted(&seq->lcs_space)) {
		rc = seq_client_alloc_meta(env, seq);
		if (rc) {
			if (rc != -EINPROGRESS)
				CERROR("%s: Cannot allocate new meta-sequence: rc = %d\n",
				       seq->lcs_name, rc);
			RETURN(rc);
		} else {
			CDEBUG(D_INFO, "%s: New range - "DRANGE"\n",
			       seq->lcs_name, PRANGE(&seq->lcs_space));
		}
	} else {
		rc = 0;
	}

	LASSERT(!lu_seq_range_is_exhausted(&seq->lcs_space));
	*seqnr = seq->lcs_space.lsr_start;
	seq->lcs_space.lsr_start += 1;

	CDEBUG(D_INFO, "%s: Allocated sequence [%#llx]\n", seq->lcs_name,
	       *seqnr);

	RETURN(rc);
}

/**
 * seq_client_get_seq() - Allocate the whole non-used seq to the caller
 * @env: pointer to the thread context
 * @seq: pointer to the client sequence manager
 * @seqnr: to hold the new allocated sequence
 *
 * Return:
 * * %0: Success (for new sequence allocated)
 * * %-ERRNO: On Failure
 */
int seq_client_get_seq(const struct lu_env *env,
		       struct lu_client_seq *seq, u64 *seqnr)
{
	int rc;

	LASSERT(seqnr != NULL);

	mutex_lock(&seq->lcs_mutex);

	rc = seq_client_alloc_seq(env, seq, seqnr);
	if (rc) {
		CERROR("%s: Can't allocate new sequence: rc = %d\n",
		       seq->lcs_name, rc);
	} else {
		CDEBUG(D_INFO, "%s: New sequence [0x%16.16llx]\n",
		       seq->lcs_name, *seqnr);
		seq->lcs_fid.f_seq = *seqnr;
		seq->lcs_fid.f_ver = 0;
		/*
		 *  The caller require the whole seq,
		 * so marked this seq to be used
		 */
		if (seq->lcs_type == LUSTRE_SEQ_METADATA)
			seq->lcs_fid.f_oid =
				LUSTRE_METADATA_SEQ_MAX_WIDTH;
		else
			seq->lcs_fid.f_oid = LUSTRE_DATA_SEQ_MAX_WIDTH;
	}
	mutex_unlock(&seq->lcs_mutex);

	return rc;
}
EXPORT_SYMBOL(seq_client_get_seq);

/**
 * seq_client_alloc_fid() - Allocate new FID on passed client @seq and save
 * it to @fid.
 * @env: pointer to the thread context
 * @seq: pointer to the client sequence manager
 * @fid: to hold the new allocated FID
 *
 * Return:
 * * %1: notify the caller that sequence switch is performed to allow it to
 * setup FLD for it.
 * * %0: new FID allocated in current sequence.
 * * %negative: On failure
 */
int seq_client_alloc_fid(const struct lu_env *env,
			 struct lu_client_seq *seq, struct lu_fid *fid)
{
	int rc;
	ENTRY;

	pr_info("[CXL_FID]: reached %s:%d struct lu_fid %zu\n", __func__, __LINE__, sizeof(struct lu_fid));

	LASSERT(seq != NULL);
	LASSERT(fid != NULL);

	mutex_lock(&seq->lcs_mutex);

	if (CFS_FAIL_CHECK(OBD_FAIL_SEQ_EXHAUST))
		seq->lcs_fid.f_oid = seq->lcs_width;

	if (unlikely(!fid_is_zero(&seq->lcs_fid) &&
		     fid_oid(&seq->lcs_fid) < seq->lcs_width)) {
		/* Just bump last allocated fid and return to caller. */
		seq->lcs_fid.f_oid++;
		rc = 0;
	} else {
		u64 seqnr;

		rc = seq_client_alloc_seq(env, seq, &seqnr);
		if (rc) {
			if (rc != -EINPROGRESS)
				CERROR("%s: Can't allocate new sequence: rc = %d\n",
				       seq->lcs_name, rc);
		} else {
			CDEBUG(D_INFO, "%s: New sequence [0x%16.16llx]\n",
			       seq->lcs_name, seqnr);

			seq->lcs_fid.f_seq = seqnr;
			seq->lcs_fid.f_oid = LUSTRE_FID_INIT_OID;
			seq->lcs_fid.f_ver = 0;
			rc = 1;
		}
	}

	if (rc >= 0) {
		*fid = seq->lcs_fid;
		CDEBUG(D_INFO, "%s: Allocated FID "DFID"\n", seq->lcs_name,
		       PFID(fid));
	}
	mutex_unlock(&seq->lcs_mutex);

	RETURN(rc);
}
EXPORT_SYMBOL(seq_client_alloc_fid);

/*
 * Finish the current sequence due to disconnect.
 * See mdc_import_event()
 */
void seq_client_flush(struct lu_client_seq *seq)
{
	LASSERT(seq != NULL);
	mutex_lock(&seq->lcs_mutex);

	fid_zero(&seq->lcs_fid);
	/**
	 * this id shld not be used for seq range allocation.
	 * set to -1 for dgb check.
	 */
	seq->lcs_space.lsr_index = -1;

	lu_seq_range_init(&seq->lcs_space);

	/*
	 * [cxl-direct F2] CXL-allocated lu_client_seq memory is not zeroed
	 * on reuse (see seq_client_init), so explicitly clear the
	 * CXL_DIRECT provenance flag: a stale 1 surviving a remount would
	 * force an FLD self-insert for a controller-registered range — the
	 * double-insert that panics fld_fix_new_list().
	 */
	seq->lcs_super_from_cxl_direct = 0;
	mutex_unlock(&seq->lcs_mutex);
}
EXPORT_SYMBOL(seq_client_flush);

static void seq_client_debugfs_fini(struct lu_client_seq *seq)
{
	debugfs_remove_recursive(seq->lcs_debugfs_entry);
}

static void seq_client_debugfs_init(struct lu_client_seq *seq)
{
	seq->lcs_debugfs_entry = debugfs_create_dir(seq->lcs_name,
						    seq_debugfs_dir);

	ldebugfs_add_vars(seq->lcs_debugfs_entry,
			  seq_client_debugfs_list, seq);
}

void seq_client_fini(struct lu_client_seq *seq)
{
	ENTRY;

	seq_client_debugfs_fini(seq);

	if (seq->lcs_exp) {
		class_export_put(seq->lcs_exp);
		seq->lcs_exp = NULL;
	}

	seq->lcs_srv = NULL;
	EXIT;
}
EXPORT_SYMBOL(seq_client_fini);

void seq_client_init(struct lu_client_seq *seq,
		     struct obd_export *exp,
		     enum lu_cli_type type,
		     const char *prefix,
		     struct lu_server_seq *srv)
{
	ENTRY;

	LASSERT(seq != NULL);
	LASSERT(prefix != NULL);

	seq->lcs_srv = srv;
	seq->lcs_type = type;

	mutex_init(&seq->lcs_mutex);
	if (type == LUSTRE_SEQ_METADATA)
		seq->lcs_width = LUSTRE_METADATA_SEQ_MAX_WIDTH;
	else
		seq->lcs_width = LUSTRE_DATA_SEQ_MAX_WIDTH;

	/* Make sure that things are clear before work is started. */
	seq_client_flush(seq);

	/*
	 * Always explicitly clear lcs_exp before conditionally setting it.
	 * CXL-allocated lu_client_seq memory is not zeroed on reuse, so a
	 * stale kernel pointer from a previous mount would otherwise survive
	 * and trigger the LASSERT(exp && !*exp) in lustre_register_lwp_item().
	 */
	seq->lcs_exp = NULL;
	if (exp)
		seq->lcs_exp = class_export_get(exp);

	snprintf(seq->lcs_name, sizeof(seq->lcs_name),
		 "cli-%s", prefix);

	seq_client_debugfs_init(seq);
}
EXPORT_SYMBOL(seq_client_init);

/* 
The fid_request.c file contains the core functions needed to support 
the FID client functionality. 

The module entry/exit points are fid_init() and fid_exit(), 
but these functions just call debugfs_create_dir(...) and 
debugfs_remove_recursive(...) to add/remove the necessary 
debugfs entries. 

The real initialization starts in the client_fid_init function. 
This function is registered as part of the OBD operations 
(struct obd_ops) to be invoked by the MDC and OSP subsystems. 
The function’s main responsibility is to allocate memory for a 
lu_client_seq structure which is then passed to seq_client_init(..) 
(an abbreviated version of which is shown in Source Code 26) where 
the structure is initialized. The cleanup routine starts in client_fid_fini(..) 
which then calls seq_client_fini(..). These two functions decrement 
the appropriate reference counts on other structures and free up the 
memory allocated to the lu_client_seq structure. 
*/
int client_fid_init(struct obd_device *obd,
		    struct obd_export *exp, enum lu_cli_type type)
{
	// OBD device needs a FID client, so initialize it by calling this function!
	struct client_obd *cli = &obd->u.cli; // Get pointer to client_obd structure
	char *prefix;
	int rc = 0;
	ENTRY;

	printk(KERN_ALERT "client_fid_init called for obd device: %s\n", obd->obd_name);

	down_write(&cli->cl_seq_rwsem); // Acquire write lock on cl_seq_rwsem to ensure exclusive access
	
	/* Targeted metadata allocation policy for lu_client_seq state. */
	cli->cl_seq = (struct lu_client_seq *)fid_cxl_alloc_targeted(sizeof(struct lu_client_seq),
						"client_fid_init.cl_seq");
	if (!cli->cl_seq) {
		printk(KERN_ALERT "Failed to allocate memory for lu_client_seq\n");
		GOTO(out, rc = -ENOMEM);
	}
	
	// what's the diff between cli, cl_seq_rwsem, and cl_seq?
	// cli is the client_obd structure for this OBD device
	// cl_seq_rwsem is the read-write semaphore protecting access to cl_seq
	// cl_seq is the pointer to the lu_client_seq structure for this client

	
	OBD_ALLOC(prefix, MAX_OBD_NAME + 5); // Allocate temporary string for naming
	if (!prefix)
		GOTO(out, rc = -ENOMEM);

	snprintf(prefix, MAX_OBD_NAME + 5, "cli-%s", obd->obd_name); // prints "cli-" followed by obd name into prefix

	/* Init client side sequence-manager */
	seq_client_init(cli->cl_seq, exp, type, prefix, NULL); // pass lu_client_seq structure into seq_client_init for initialization
	OBD_FREE(prefix, MAX_OBD_NAME + 5);

out:
	if (rc && cli->cl_seq) {
		/* Free using hybrid - auto-detects CXL vs OBD */
		fid_cxl_free_hybrid(cli->cl_seq, sizeof(struct lu_client_seq));
		cli->cl_seq = NULL;
	}
	up_write(&cli->cl_seq_rwsem); // Release write lock on cl_seq_rwsem after mem has been freed up and struct initialized

	RETURN(rc);
}
EXPORT_SYMBOL(client_fid_init);

/*
 * This function is called when the OBD device is being cleaned up.
 * It releases the memory allocated for the lu_client_seq structure.
 */
int client_fid_fini(struct obd_device *obd)
{
	struct client_obd *cli = &obd->u.cli;
	ENTRY;

	down_write(&cli->cl_seq_rwsem);
	if (cli->cl_seq) {
		seq_client_fini(cli->cl_seq);
		/* Free using hybrid - auto-detects CXL vs OBD */
		fid_cxl_free_hybrid(cli->cl_seq, sizeof(struct lu_client_seq));
		cli->cl_seq = NULL;
	}
	up_write(&cli->cl_seq_rwsem);

	RETURN(0);
}
EXPORT_SYMBOL(client_fid_fini);

static int __init fid_init(void)
{
	struct dentry *de;
	int rc;

	rc = libcfs_setup();
	if (rc)
		return rc;
#ifdef HAVE_SERVER_SUPPORT
	rc = fid_server_mod_init();

	if (rc)
		return rc;
#endif
	de = debugfs_create_dir(LUSTRE_SEQ_NAME,
				debugfs_lustre_root);
	if (!IS_ERR(de))
		seq_debugfs_dir = de;
	return PTR_ERR_OR_ZERO(de);
}

static void __exit fid_exit(void)
{
# ifdef HAVE_SERVER_SUPPORT
	fid_server_mod_exit();
# endif
	debugfs_remove_recursive(seq_debugfs_dir);
}

MODULE_AUTHOR("OpenSFS, Inc. <http://www.lustre.org/>");
MODULE_DESCRIPTION("Lustre File IDentifier");
MODULE_VERSION(LUSTRE_VERSION_STRING);
MODULE_LICENSE("GPL");

module_init(fid_init);
module_exit(fid_exit);
