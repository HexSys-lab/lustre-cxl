#ifndef CXL_XATTR_H
#define CXL_XATTR_H

#include <linux/types.h>
#include <linux/atomic.h>
#include <linux/kernel.h>
#include <uapi/linux/lustre/lustre_idl.h>

/*
 * Public interface for the Lustre-CXL xattr cache.
 *
 * The active implementation is a flat CXL-resident array of fixed-size
 * entries, implemented in lustre/obdclass/cxl_xattr.c.
 *
 * This header intentionally exposes only the external API.  Internal CXL
 * layout details such as struct cxl_xattr_array, struct cxl_xattr_entry,
 * and struct tract_lock_group must remain private to cxl_xattr.c unless a
 * real external caller needs them.
 */

/*
 * Managed xattr kinds.
 *
 * Values must remain stable because they are stored in CXL-resident entries.
 */
enum cxl_xattr_kind {
	CXL_XATTR_LMA = 0,	/* trusted.lma */
	CXL_XATTR_LOV = 1,	/* trusted.lov */
	CXL_XATTR_LMV = 2,	/* trusted.lmv */
	/*
	 * [cxl-meta] getattr-serving record (inode attrs). Not a real xattr
	 * name -- never returned by cxl_xattr_kind_for_name(); keyed into the
	 * same array under its own kind so the owner can publish and a
	 * non-owner MDT can serve a getattr for a foreign FID from CXL.
	 */
	CXL_XATTR_GETATTR = 3,
	/*
	 * [cxl-resolve] directory-entry record (dir_FID,name)->child_FID, keyed
	 * under a pseudo-FID hashed from (dir_FID,name). Lets an MDT resolve a
	 * cross-MDT path component from CXL with no RPC. Like GETATTR, never a
	 * real xattr name (cxl_xattr_kind_for_name never returns it).
	 */
	CXL_XATTR_DIRENT = 4,
	CXL_XATTR_MAX = 5,
};

/*
 * Maximum inline payload supported by the current flat-array entry.
 *
 * Current array entry layout:
 *   64 bytes metadata
 *   448 bytes inline payload
 *   512 bytes total
 */
#define CXL_XATTR_INLINE_MAX 448

/*
 * [cxl-meta] Getattr-serving metadata record.
 *
 * Published by the owning MDT on write (kind CXL_XATTR_GETATTR) so a non-owner
 * MDT can answer a getattr for a foreign FID from the shared pool instead of
 * RPC-ing the owner. Fixed flat layout (explicit fixed-width types) so both
 * MDS interpret it identically; ~112 bytes, well under CXL_XATTR_INLINE_MAX.
 * Carries only the fields mdt_pack_attr2body() needs -- layout (LOV) is NOT
 * here, so getstripe still falls back to the owner.
 */
#define CXL_META_REC_MAGIC 0x434d4554u	/* "CMET" */

struct cxl_meta_rec {
	__u32		cmr_magic;	/* CXL_META_REC_MAGIC */
	__u32		cmr_pad;
	struct lu_fid	cmr_fid;	/* self FID (slot-collision guard) */
	__u64		cmr_valid;	/* lu_attr la_valid bits */
	__u64		cmr_size;
	__u64		cmr_blocks;
	__s64		cmr_atime;
	__s64		cmr_mtime;
	__s64		cmr_ctime;
	__s64		cmr_btime;
	__u32		cmr_mode;
	__u32		cmr_nlink;
	__u32		cmr_uid;
	__u32		cmr_gid;
	__u32		cmr_flags;
	__u32		cmr_rdev;
	__u32		cmr_projid;
	__u32		cmr_pad2;
};

extern const char * const cxl_xattr_kind_name[CXL_XATTR_MAX];

extern atomic64_t cxl_xattr_stat_fallbacks;
extern atomic64_t cxl_xattr_stat_size_probes;

/*
 * Existing repository-facing lifecycle API.
 *
 * These names are kept for compatibility with existing call sites.  The
 * implementation may internally initialize/finalize the new flat array.
 */
int cxl_xattr_table_init(void);
void cxl_xattr_table_fini(void);

/*
 * Optional internal/new names.
 *
 * Keep these declarations only if cxl_xattr.c still exports these symbols.
 * If cxl_xattr_array_init/fini are static or renamed to table_init/fini,
 * remove these two prototypes.
 */
int cxl_xattr_array_init(void);
void cxl_xattr_array_fini(void);

/*
 * Cache operations.
 *
 * The CXL cache is a best-effort hot-cache layer.  Backend xattr storage
 * remains authoritative.
 */
int cxl_xattr_get(const struct lu_fid *fid, enum cxl_xattr_kind kind,
		  void *buf, size_t buflen);

/*
 * Cross-host read for the OSP cross-MDT path: like cxl_xattr_get() but
 * invalidates local cache lines first (the value was published by another
 * MDT). Lets a remote xattr be served from the shared pool instead of an RPC.
 */
int cxl_xattr_get_remote(const struct lu_fid *fid, enum cxl_xattr_kind kind,
			 void *buf, size_t buflen);

int cxl_xattr_populate(const struct lu_fid *fid, enum cxl_xattr_kind kind,
		       const void *payload, size_t payload_len,
		       __u32 generation);

void cxl_xattr_invalidate(const struct lu_fid *fid,
			  enum cxl_xattr_kind kind);

enum cxl_xattr_kind cxl_xattr_kind_for_name(const char *xattr_name);

/*
 * Debug/perf API used by other Lustre files.
 *
 * If the new cxl_xattr.c does not implement full stats yet, keep these as
 * simple stubs or minimal implementations so external callers still build.
 */
bool cxl_xattr_perf_debug_enabled(void);
void cxl_xattr_perf_log(void);

/* [cxl-crossmdt] Owner publish-on-write A/B switch (default on). */
int cxl_xattr_publish_enabled(void);

/*
 * [cxl-meta] Read-offload (hotspot) record API. Thin wrappers over the existing
 * flat array using kind CXL_XATTR_GETATTR.
 *
 *   cxl_meta_populate() - owner-side publish (reuses cxl_xattr_populate).
 *   cxl_meta_get()      - non-owner read (reuses the cross-host invalidate-then-
 *                         read path). Returns 0 on a validated hit, -ENOENT miss.
 *   cxl_meta_publish_enabled() - owner publish-on-write switch (default 0).
 */
int cxl_meta_populate(const struct lu_fid *fid, const struct cxl_meta_rec *rec);
int cxl_meta_get(const struct lu_fid *fid, struct cxl_meta_rec *rec);
int cxl_meta_publish_enabled(void);
int cxl_meta_serve_enabled(void);

/*
 * [cxl-resolve] Directory-entry record for CXL cross-MDT path resolution. Keyed
 * into the flat array under a PSEUDO-FID hashed from (dir_FID, name) with kind
 * CXL_XATTR_DIRENT, reusing all the array machinery. The owner publishes on
 * insert/delete; a walker resolves a path component (dir_FID, name) ->
 * child_FID from CXL with no RPC. The payload re-stores (dir_FID, name) so a
 * pseudo-FID hash collision is caught on read (clean miss, never a wrong FID).
 * ~295 bytes, well under CXL_XATTR_INLINE_MAX.
 */
#define CXL_DIRENT_REC_MAGIC 0x43444952u	/* "CDIR" */
#define CXL_DIRENT_NAME_MAX  255

struct cxl_dirent_rec {
	__u32		cdr_magic;	/* CXL_DIRENT_REC_MAGIC */
	__u32		cdr_namelen;	/* length of cdr_name */
	struct lu_fid	cdr_dir_fid;	/* parent dir FID (collision guard) */
	struct lu_fid	cdr_child_fid;	/* resolved child FID */
	char		cdr_name[CXL_DIRENT_NAME_MAX];	/* entry name (collision guard) */
};

int  cxl_dirent_populate(const struct lu_fid *dir_fid, const char *name,
			 unsigned int namelen, const struct lu_fid *child_fid);
int  cxl_dirent_get(const struct lu_fid *dir_fid, const char *name,
		    unsigned int namelen, struct lu_fid *child_fid);
void cxl_dirent_invalidate(const struct lu_fid *dir_fid, const char *name,
			   unsigned int namelen);
int  cxl_dirent_publish_enabled(void);

/*
 * [cxl-resolve P2] Path-component separator for a CXL whole-path resolve.
 *
 * A real getattr-by-name cannot carry '/': lu_name_is_valid() forbids it, so a
 * slash-name is rejected (-EINVAL) before the MDS resolve hook ever runs. We
 * therefore encode multi-component resolve paths with SOH (0x01) instead -- it
 * is not '/', so the name passes validation on both client and MDS, yet it
 * cannot occur in a real filename. cxl_resolve_path() accepts BOTH '/' (the
 * in-kernel debug trigger still uses it) and CXL_PATH_SEP (the client tool and
 * the mdt getattr-by-name hook). The user-space cxl_resolve_tool encodes the
 * same byte (keep them in sync).
 */
#define CXL_PATH_SEP '\x01'

/*
 * [cxl-resolve P2] Walk a PATH (components split on '/' or CXL_PATH_SEP) from
 * @start out of CXL, writing the final FID to *out. Length-bounded (no NUL
 * needed) and non-destructive, so an MDS getattr-by-name handler can call it
 * directly on the requested lu_name. Returns components-resolved (>=0) on full
 * success, negative errno at the first miss (*out then holds the partial FID).
 */
int  cxl_resolve_path(const struct lu_fid *start, const char *path,
		      size_t pathlen, struct lu_fid *out);

#endif /* CXL_XATTR_H */
