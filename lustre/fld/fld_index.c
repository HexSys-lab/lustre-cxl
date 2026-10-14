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
 * Author: WangDi <wangdi@clusterfs.com>
 * Author: Yury Umanets <umka@clusterfs.com>
 */

#define DEBUG_SUBSYSTEM S_FLD

#include <libcfs/libcfs.h>
#include <linux/module.h>
#include <obd_support.h>
#include <dt_object.h>
#include <lustre_fid.h>
#include <lustre_fld.h>
#include "fld_internal.h"

static const char fld_index_name[] = "fld";

static const struct lu_seq_range IGIF_FLD_RANGE = {
	.lsr_start = FID_SEQ_IGIF,
	.lsr_end   = FID_SEQ_IGIF_MAX + 1,
	.lsr_index = 0,
	.lsr_flags = LU_SEQ_RANGE_MDT
};

static const struct lu_seq_range DOT_LUSTRE_FLD_RANGE = {
	.lsr_start = FID_SEQ_DOT_LUSTRE,
	.lsr_end   = FID_SEQ_DOT_LUSTRE + 1,
	.lsr_index = 0,
	.lsr_flags = LU_SEQ_RANGE_MDT
};

static const struct lu_seq_range ROOT_FLD_RANGE = {
	.lsr_start = FID_SEQ_ROOT,
	.lsr_end   = FID_SEQ_ROOT + 1,
	.lsr_index = 0,
	.lsr_flags = LU_SEQ_RANGE_MDT
};

static const struct dt_index_features fld_index_features = {
	.dif_flags       = DT_IND_UPDATE,
	.dif_keysize_min = sizeof(u64),
	.dif_keysize_max = sizeof(u64),
	.dif_recsize_min = sizeof(struct lu_seq_range),
	.dif_recsize_max = sizeof(struct lu_seq_range),
	.dif_ptrsize     = 4
};

static inline bool fld_range_exact_match(const struct lu_seq_range *a,
					 const struct lu_seq_range *b)
{
	return a->lsr_start == b->lsr_start &&
	       a->lsr_end == b->lsr_end &&
	       a->lsr_index == b->lsr_index &&
	       a->lsr_flags == b->lsr_flags;
}

int fld_declare_index_create(const struct lu_env *env,
			     struct lu_server_fld *fld,
			     const struct lu_seq_range *new_range,
			     struct thandle *th)
{
	struct lu_seq_range *tmp;
	struct lu_seq_range *range;
	struct fld_thread_info *info;
	int rc = 0;

	ENTRY;

	info = lu_context_key_get(&env->le_ctx, &fld_thread_key);
	range = &info->fti_lrange;
	tmp = &info->fti_irange;
	memset(range, 0, sizeof(*range));

	rc = fld_index_lookup(env, fld, new_range->lsr_start, range);
	if (rc == 0) {
		/*
		 * In case of duplicate entry, the location must be the same.
		 * A mismatch indicates either a logic error or corrupt
		 * sequence data (e.g. a zero-width garbage range from CXL that
		 * slipped through validation).  Return -ERANGE so that the
		 * caller can handle this gracefully rather than panicking.
		 */
		if (lu_seq_range_compare_loc(new_range, range) != 0) {
			CERROR("%s: new range "DRANGE" conflicts with existing "
			       "range "DRANGE" (location mismatch): rc = %d\n",
			       fld->lsf_name, PRANGE(new_range), PRANGE(range),
			       -ERANGE);
			GOTO(out, rc = -ERANGE);
		}
		GOTO(out, rc = -EEXIST);
	}

	if (rc != -ENOENT) {
		CERROR("%s: lookup range "DRANGE" error: rc = %d\n",
			fld->lsf_name, PRANGE(range), rc);
		GOTO(out, rc);
	}

	/*
	 * Check for merge case, since the fld entry can only be increamental,
	 * so we will only check whether it can be merged from the left.
	 */
	if (new_range->lsr_start == range->lsr_end && range->lsr_end != 0 &&
	    lu_seq_range_compare_loc(new_range, range) == 0) {
		range_cpu_to_be(tmp, range);
		rc = dt_declare_delete(env, fld->lsf_obj,
				       (struct dt_key *)&tmp->lsr_start, th);
		if (rc) {
			CERROR("%s: declare record "DRANGE" failed: rc = %d\n",
			       fld->lsf_name, PRANGE(range), rc);
			GOTO(out, rc);
		}
		*tmp = *new_range;
		tmp->lsr_start = range->lsr_start;
	} else {
		*tmp = *new_range;
	}

	range_cpu_to_be(tmp, tmp);
	rc = dt_declare_insert(env, fld->lsf_obj, (struct dt_rec *)tmp,
			       (struct dt_key *)&tmp->lsr_start, th);
out:
	RETURN(rc);
}

/**
 * insert range in fld store.
 *
 *      \param  range  range to be inserted
 *      \param  th     transaction for this operation as it could compound
 *                     transaction.
 *
 *      \retval  0  success
 *      \retval  -ve error
 *
 * The whole fld index insertion is protected by seq->lss_mutex (see
 * seq_server_alloc_super), i.e. only one thread will access fldb each
 * time, so we do not need worry the fld file and cache will being
 * changed between declare and create.
 * Because the fld entry can only be increamental, so we will only check
 * whether it can be merged from the left.
 *
 * Caller must hold fld->lsf_lock
 **/
int fld_index_create(const struct lu_env *env, struct lu_server_fld *fld,
		     const struct lu_seq_range *new_range, struct thandle *th)
{
	struct lu_seq_range *range;
	struct lu_seq_range *tmp;
	struct fld_thread_info *info;
	int rc = 0;
	// int deleted = 0;
	bool have_drop = false; // Track whether we've done a delete as part of a merge, for logging purposes
	bool duplicate_cache_entry = false;
	struct lu_seq_range drop_cpu;
	struct lu_seq_range insert_cpu;
	struct lu_seq_range cached;
	struct fld_cache_entry *flde;

	ENTRY;

	info = lu_context_key_get(&env->le_ctx, &fld_thread_key);

	LASSERT(mutex_is_locked(&fld->lsf_lock));

	range = &info->fti_lrange;
	memset(range, 0, sizeof(*range));
	tmp = &info->fti_irange;
	rc = fld_index_lookup(env, fld, new_range->lsr_start, range);
	if (rc != -ENOENT) {
		rc = rc == 0 ? -EEXIST : rc;
		GOTO(out, rc);
	}

	if (new_range->lsr_start == range->lsr_end && range->lsr_end != 0 &&
	    lu_seq_range_compare_loc(new_range, range) == 0) {
		range_cpu_to_be(tmp, range);
		rc = dt_delete(env, fld->lsf_obj,
			       (struct dt_key *)&tmp->lsr_start, th);
		if (rc != 0)
			GOTO(out, rc);
		//
		// *tmp = *new_range;
		// tmp->lsr_start = range->lsr_start;
		// deleted = 1;
		
		// instead, log the merge as a delete + insert pair, 
		// so that the shared chain can see the live range changes, 
		// which should be safer
		drop_cpu = *range;
		insert_cpu = *new_range;
		insert_cpu.lsr_start = range->lsr_start;
		*tmp = insert_cpu;
		have_drop = true;
	} else {
		// *tmp = *new_range;
		insert_cpu = *new_range;
		*tmp = insert_cpu;
	}

	range_cpu_to_be(tmp, tmp);
	rc = dt_insert(env, fld->lsf_obj, (struct dt_rec *)tmp,
		       (struct dt_key *)&tmp->lsr_start, th);
	if (rc != 0) {
		CERROR("%s: insert range "DRANGE" failed: rc = %d\n",
		       fld->lsf_name, PRANGE(new_range), rc);
		GOTO(out, rc);
	}

	// rc = fld_cache_lookup(fld->lsf_cache, new_range->lsr_start, &cached);
	// if (rc == 0 && fld_range_exact_match(&cached, new_range)) {
	rc = fld_cache_lookup(fld->lsf_cache, insert_cpu.lsr_start, &cached);
	if (rc == 0 && fld_range_exact_match(&cached, &insert_cpu)) {
		pr_info("[CXL_FLD]: Skipping duplicate shared cache insert for "DRANGE"\n",
			// PRANGE(new_range));
			PRANGE(&insert_cpu));
		duplicate_cache_entry = true;
	}
	rc = 0;

	if (duplicate_cache_entry)
		GOTO(out, rc);

	// flde = fld_cache_entry_create(new_range);
	flde = fld_cache_entry_create(&insert_cpu);
	if (IS_ERR(flde)) {
		/*
		 * Level 3 fallback: no CXL/DRAM pool means cache entry
		 * allocation fails, but the persistent on-disk insert above
		 * already succeeded.  Log a warning and skip the cache update
		 * so the mount continues safely with an uncached entry.
		 */
		pr_warn("[CXL_FLD]: fld_cache_entry_create failed (%ld) for "
			DRANGE" – cache skipped, persistent insert OK\n",
			// PTR_ERR(flde), PRANGE(new_range));
			PTR_ERR(flde), PRANGE(&insert_cpu));
		GOTO(out, rc = 0);
	}

	pr_info("[CXL_FLD]: Inserting into FLD cache: "DRANGE" (cache=%p)\n",
		// PRANGE(new_range), fld->lsf_cache);
		PRANGE(&insert_cpu), fld->lsf_cache);
	write_lock(fld_cache_lockptr(fld->lsf_cache));
	/*
	 * [cxl-direct D1] Fused replace: the old delete_nolock +
	 * insert_nolock sequence used two separate domain holds; between
	 * them the shared chain said the live range did not exist, and a
	 * peer node's lookup/fixup in that window could make wrong merge
	 * decisions (the Apr-23 LASSERT class).  replace_nolock performs
	 * both under one hold + one writer epoch.
	 */
	// rc = fld_cache_replace_nolock(fld->lsf_cache, deleted ? new_range : NULL, flde);
	rc = fld_cache_replace_nolock(fld->lsf_cache, have_drop ? &drop_cpu : NULL, flde);
	
	write_unlock(fld_cache_lockptr(fld->lsf_cache));
	pr_info("[CXL_FLD]: fld_cache_replace_nolock returned rc=%d\n", rc);
	if (rc)
		fld_cache_entry_free(flde);
out:
	RETURN(rc);
}

/**
 * lookup range for a seq passed. note here we only care about the start/end,
 * caller should handle the attached location data (flags, index).
 *
 * \param  seq     seq for lookup.
 * \param  range   result of lookup.
 *
 * \retval  0           found, \a range is the matched range;
 * \retval -ENOENT      not found, \a range is the left-side range;
 * \retval  -ve         other error;
 */
int fld_index_lookup(const struct lu_env *env, struct lu_server_fld *fld,
		     u64 seq, struct lu_seq_range *range)
{
	struct lu_seq_range *fld_rec;
	struct fld_thread_info *info;
	int rc;

	ENTRY;

	info = lu_context_key_get(&env->le_ctx, &fld_thread_key);
	fld_rec = &info->fti_rec;

	rc = fld_cache_lookup(fld->lsf_cache, seq, fld_rec);
	if (rc == 0) {
		*range = *fld_rec;
		if (lu_seq_range_within(range, seq))
			rc = 0;
		else
			rc = -ENOENT;
	} else if (rc == -ENOENT) {
		/*
		 * Safe recovery: fld_cache_lookup() now takes
		 * recovered or potentially corrupted CXL state as a clean miss and avoids returning
		 * malformed ranges to callers.  
		 * The FLDB rebuild currently happens in fld_index_init(), which checks the persistent
		 * dt index and repopulates this cache during mount.  
		 * In the case that unmounting one of the MDTs still causes errors in the future,
		 * coverage still shows post-remount misses for valid on-disk ranges,
		 * add an on-demand dt-object lookup here (using fld->lsf_obj and the
		 * same key/record conversion as fld_index_init()) and insert the
		 * validated result back into fld->lsf_cache.
		 */
	} 

	CDEBUG(D_INFO, "%s: lookup seq = %#llx range : "DRANGE" rc = %d\n",
	       fld->lsf_name, seq, PRANGE(range), rc);

	RETURN(rc);
}

/**
 * insert entry in fld store.
 *
 * \param  env    relevant lu_env
 * \param  fld    fld store
 * \param  range  range to be inserted
 *
 * \retval  0  success
 * \retval  -ve error
 *
 * Caller must hold fld->lsf_lock
 **/

int fld_insert_entry(const struct lu_env *env,
		     struct lu_server_fld *fld,
		     const struct lu_seq_range *range)
{
	struct thandle *th;
	struct dt_device *dt = lu2dt_dev(fld->lsf_obj->do_lu.lo_dev);
	int rc;

	ENTRY;

	pr_info("[CXL_FLD]: fld_insert_entry called for %s: "DRANGE" (dt=%p, rdonly=%d)\n",
		fld->lsf_name, PRANGE(range), dt, dt->dd_rdonly);

	LASSERT(mutex_is_locked(&fld->lsf_lock));

	if (dt->dd_rdonly) {
		pr_info("[CXL_FLD]: Skipping insert due to read-only device\n");
		RETURN(0);
	}

	th = dt_trans_create(env, dt);
	if (IS_ERR(th))
		RETURN(PTR_ERR(th));

	rc = fld_declare_index_create(env, fld, range, th);
	if (rc != 0) {
		if (rc == -EEXIST)
			rc = 0;
		GOTO(out, rc);
	}

	rc = dt_trans_start_local(env, dt, th);
	if (rc)
		GOTO(out, rc);

	rc = fld_index_create(env, fld, range, th);
	pr_info("[CXL_FLD]: fld_index_create returned rc=%d for "DRANGE"\n",
		rc, PRANGE(range));
	if (rc == -EEXIST)
		rc = 0;
out:
	dt_trans_stop(env, dt, th);
	pr_info("[CXL_FLD]: fld_insert_entry completed with rc=%d for "DRANGE"\n",
		rc, PRANGE(range));
	RETURN(rc);
}
EXPORT_SYMBOL(fld_insert_entry);

static int fld_insert_special_entries(const struct lu_env *env,
				      struct lu_server_fld *fld)
{
	int rc;

	rc = fld_insert_entry(env, fld, &IGIF_FLD_RANGE);
	if (rc != 0)
		RETURN(rc);

	rc = fld_insert_entry(env, fld, &DOT_LUSTRE_FLD_RANGE);
	if (rc != 0)
		RETURN(rc);

	rc = fld_insert_entry(env, fld, &ROOT_FLD_RANGE);

	RETURN(rc);
}

int fld_index_init(const struct lu_env *env, struct lu_server_fld *fld,
		   struct dt_device *dt, int type)
{
	struct dt_object *dt_obj = NULL;
	struct lu_fid fid;
	struct lu_attr *attr = NULL;
	struct lu_seq_range *range = NULL;
	struct fld_thread_info *info;
	struct dt_object_format dof;
	struct dt_it *it;
	const struct dt_it_ops *iops;
	int rc;
	u32 index;
	int range_count = 0;

	ENTRY;

	info = lu_context_key_get(&env->le_ctx, &fld_thread_key);
	LASSERT(info != NULL);

	lu_local_obj_fid(&fid, FLD_INDEX_OID);
	OBD_ALLOC_PTR(attr);
	if (!attr)
		RETURN(-ENOMEM);

	memset(attr, 0, sizeof(*attr));
	attr->la_valid = LA_MODE;
	attr->la_mode = S_IFREG | 0666;
	dof.dof_type = DFT_INDEX;
	dof.u.dof_idx.di_feat = &fld_index_features;

	dt_obj = dt_locate(env, dt, &fid);
	if (IS_ERR(dt_obj)) {
		rc = PTR_ERR(dt_obj);
		dt_obj = NULL;
		GOTO(out, rc);
	}

	LASSERT(dt_obj != NULL);
	if (!dt_object_exists(dt_obj)) {
		dt_object_put(env, dt_obj);
		dt_obj = dt_find_or_create(env, dt, &fid, &dof, attr);
		fld->lsf_new = 1;
		if (IS_ERR(dt_obj)) {
			rc = PTR_ERR(dt_obj);
			CERROR("%s: Can't find \"%s\" obj %d\n", fld->lsf_name,
				fld_index_name, rc);
			dt_obj = NULL;
			GOTO(out, rc);
		}
	}

	fld->lsf_obj = dt_obj;
	rc = dt_obj->do_ops->do_index_try(env, dt_obj, &fld_index_features);
	if (rc != 0) {
		CERROR("%s: File \"%s\" is not an index: rc = %d!\n",
		       fld->lsf_name, fld_index_name, rc);
		GOTO(out, rc);
	}

	range = &info->fti_rec;
	/* Load fld entry to cache */
	iops = &dt_obj->do_index_ops->dio_it;
	it = iops->init(env, dt_obj, 0);
	if (IS_ERR(it))
		GOTO(out, rc = PTR_ERR(it));

	rc = iops->load(env, it, 0);
	if (rc > 0)
		rc = 0;
	else if (rc == 0)
		rc = iops->next(env, it);

	if (rc < 0)
		GOTO(out_it_fini, rc);

	while (rc == 0) {
		rc = iops->rec(env, it, (struct dt_rec *)range, 0);
		if (rc != 0)
			GOTO(out_it_put, rc);

		range_be_to_cpu(range, range);

		/*
		 * Newly created ldiskfs IAM indexes may include a
		 * zeroed-out key and record. Ignore it here.
		 */
		if (range->lsr_start < range->lsr_end) {
			struct lu_seq_range cached;

			// The shared CXL FLD cache is persistent and may already contain this range
			// after recovery (a CXL_DIRECT self-registered range written to the local FLDB by
			// seq_server_check_and_alloc_super()).  
			
			// Replaying it through fld_cache_insert()
			// would mutate the just-recovered chain via the overlap/fixup path, which is what
			// could be triggering the fld_fix_new_list panic on remount!
			rc = fld_cache_lookup(fld->lsf_cache,
					      range->lsr_start, &cached); // use range start for lookup?
			
			// check cache and skip cache insert if the recovered cache already has an exact match for this range, 
			// to avoid unnecessary mutation of the shared chain and potential panics on remount.
			if (rc == 0 && fld_range_exact_match(&cached, range)) {
				pr_info("[CXL_FLD]: fld_index_init skipping replay of "DRANGE" – already in recovered cache\n",
					PRANGE(range));
				range_count++;
				rc = 0;
				goto next_rec;
			}

			rc = fld_cache_insert(fld->lsf_cache, range);
			if (rc != 0 && rc != -ENOMEM)
				GOTO(out_it_put, rc);
			if (rc == -ENOMEM)
				rc = 0; /* no pool (Level 3) – skip cache, continue scan */

			range_count++;
		}
next_rec:

		rc = iops->next(env, it);
		if (rc < 0)
			GOTO(out_it_fini, rc);
	}

	if (range_count == 0)
		fld->lsf_new = 1;

	rc = fld_name_to_index(fld->lsf_name, &index);
	if (rc < 0)
		GOTO(out_it_put, rc);
	else
		rc = 0;

	if (index == 0 && type == LU_SEQ_RANGE_MDT) {
		/*
		 * Note: fld_insert_entry will detect whether these
		 * special entries already exist inside FLDB
		 */
		mutex_lock(&fld->lsf_lock);
		rc = fld_insert_special_entries(env, fld);
		mutex_unlock(&fld->lsf_lock);
		if (rc != 0) {
			CERROR("%s: insert special entries failed!: rc = %d\n",
			       fld->lsf_name, rc);
			GOTO(out_it_put, rc);
		}
	}
out_it_put:
	iops->put(env, it);
out_it_fini:
	iops->fini(env, it);
out:
	OBD_FREE_PTR(attr);

	if (rc < 0) {
		if (dt_obj)
			dt_object_put(env, dt_obj);
		fld->lsf_obj = NULL;
	}
	RETURN(rc);
}

void fld_index_fini(const struct lu_env *env, struct lu_server_fld *fld)
{
	ENTRY;
	if (fld->lsf_obj) {
		if (!IS_ERR(fld->lsf_obj))
			dt_object_put(env, fld->lsf_obj);
		fld->lsf_obj = NULL;
	}
	EXIT;
}

int fld_server_read(const struct lu_env *env, struct lu_server_fld *fld,
		    struct lu_seq_range *range, void *data, int data_len)
{
	struct lu_seq_range_array *lsra = data;
	struct fld_thread_info *info;
	struct dt_object *dt_obj = fld->lsf_obj;
	struct lu_seq_range *entry;
	struct dt_it *it;
	const struct dt_it_ops *iops;
	int rc;

	ENTRY;

	lsra->lsra_count = 0;
	iops = &dt_obj->do_index_ops->dio_it;
	it = iops->init(env, dt_obj, 0);
	if (IS_ERR(it))
		RETURN(PTR_ERR(it));

	rc = iops->load(env, it, range->lsr_end);
	if (rc <= 0)
		GOTO(out_it_fini, rc);

	info = lu_context_key_get(&env->le_ctx, &fld_thread_key);
	LASSERT(info != NULL);
	entry = &info->fti_rec;
	do {
		rc = iops->rec(env, it, (struct dt_rec *)entry, 0);
		if (rc != 0)
			GOTO(out_it_put, rc);

		if (offsetof(typeof(*lsra), lsra_lsr[lsra->lsra_count + 1]) >
		    data_len)
			GOTO(out, rc = -EAGAIN);

		range_be_to_cpu(entry, entry);
		if (entry->lsr_index == range->lsr_index &&
		    entry->lsr_flags == range->lsr_flags &&
		    entry->lsr_start > range->lsr_start) {
			lsra->lsra_lsr[lsra->lsra_count] = *entry;
			lsra->lsra_count++;
		}

		rc = iops->next(env, it);
	} while (rc == 0);
	if (rc > 0)
		rc = 0;
out:
	range_array_cpu_to_le(lsra, lsra);
out_it_put:
	iops->put(env, it);
out_it_fini:
	iops->fini(env, it);

	RETURN(rc);
}
