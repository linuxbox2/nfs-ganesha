// SPDX-License-Identifier: LGPL-3.0-or-later
/*
 * vim:noexpandtab:shiftwidth=8:tabstop=8:
 *
 * Copyright (C) Red Hat Inc., 2015
 * Author: Orit Wasserman <owasserm@redhat.com>
 *
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 3 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301 USA
 *
 * -------------
 */

/* handle.c
 * RGW object (file|dir) handle object
 */

#include <fcntl.h>
#include "fsal.h"
#include "fsal_types.h"
#include "fsal_convert.h"
#include "fsal_api.h"
#include "internal.h"
#include "nfs_exports.h"
#include "FSAL/fsal_commonlib.h"
#include "sal_functions.h"

/**
 * @brief Release an object
 *
 * @param[in] obj_hdl The object to release
 *
 * @return FSAL status codes.
 */

static void release(struct fsal_obj_handle *obj_hdl)
{
	struct rgw_handle *obj =
		container_of(obj_hdl, struct rgw_handle, handle);
	struct rgw_export *export = obj->export;

	if (obj_hdl->type == REGULAR_FILE) {
		/* ganesha's view of the global;  librgw's record goes with
		 * the rgw_fh */
		fsal_status_t st = close_fsal_fd(obj_hdl, &obj->fd.fsal_fd,
						 false);

		if (FSAL_IS_ERROR(st))
			LogCrit(COMPONENT_FSAL,
				"Could not close hdl 0x%p, status %s", obj_hdl,
				fsal_err_txt(st));
	}

	if (obj->rgw_fh != export->rgw_fs->root_fh) {
		/* release RGW ref */
		(void)rgw_fh_rele(export->rgw_fs, obj->rgw_fh, 0 /* flags */);
	}
	deconstruct_handle(obj);
}

/**
 * @brief Look up an object by name
 *
 * This function looks up an object by name in a directory.
 *
 * @param[in]     dir_hdl    The directory in which to look up the object.
 * @param[in]     path       The name to look up.
 * @param[in,out] obj_hdl    The looked up object.
 * @param[in,out] attrs_out  Optional attributes for newly created object
 *
 * @return FSAL status codes.
 */

static fsal_status_t lookup_int(struct fsal_obj_handle *dir_hdl,
				const char *path,
				struct fsal_obj_handle **obj_hdl,
				struct fsal_attrlist *attrs_out,
				struct stat *rcb_st, uint32_t rcb_st_mask,
				uint32_t flags)
{
	int rc;
	struct stat st;
	uint64_t change = 0;
	struct rgw_file_handle *rgw_fh;
	struct rgw_handle *obj;

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);

	struct rgw_handle *dir =
		container_of(dir_hdl, struct rgw_handle, handle);

	LogFullDebug(COMPONENT_FSAL, "%s enter dir_hdl %p path %s", __func__,
		     dir_hdl, path);

	rc = rgw_lookup(export->rgw_fs, dir->rgw_fh, path, &rgw_fh, rcb_st,
			rcb_st_mask, flags);
	if (rc < 0)
		return rgw2fsal_error(rc);

	rc = rgw_getattr2(export->rgw_fs, rgw_fh, &st, &change,
			  RGW_GETATTR_FLAG_NONE);
	if (rc < 0)
		return rgw2fsal_error(rc);

	(void)construct_handle(export, rgw_fh, &st, &obj);

	*obj_hdl = &obj->handle;

	if (attrs_out != NULL) {
		rgw2fsal_attributes(&st, change, attrs_out);
	}

	return fsalstat(0, 0);
}

static fsal_status_t lookup(struct fsal_obj_handle *dir_hdl, const char *path,
			    struct fsal_obj_handle **obj_hdl,
			    struct fsal_attrlist *attrs_out)
{
	return lookup_int(dir_hdl, path, obj_hdl, attrs_out, NULL, 0,
			  RGW_LOOKUP_FLAG_NONE);
}

struct rgw_cb_arg {
	fsal_readdir_cb cb;
	void *fsal_arg;
	struct fsal_obj_handle *dir_hdl;
	attrmask_t attrmask;
};

static int rgw_cb(const char *name, void *arg, uint64_t offset, struct stat *st,
		  uint32_t st_mask, uint32_t flags)
{
	struct rgw_cb_arg *rgw_cb_arg = arg;
	struct fsal_obj_handle *obj = NULL;
	fsal_status_t status;
	struct fsal_attrlist attrs;
	enum fsal_dir_result cb_rc;

	fsal_prepare_attrs(&attrs, rgw_cb_arg->attrmask);

	/* rgw_lookup now accepts type hints */
	status = lookup_int(
		rgw_cb_arg->dir_hdl, name, &obj, &attrs, st, st_mask,
		RGW_LOOKUP_FLAG_RCB |
			(flags & (RGW_LOOKUP_FLAG_DIR | RGW_LOOKUP_FLAG_FILE)));
	if (FSAL_IS_ERROR(status)) {
		LogWarn(COMPONENT_FSAL,
			"%s attempt to lookup %s after rgw_readdir() failed "
			"(%d, %d)",
			__func__, name, status.major, status.minor);
		fsal_release_attrs(&attrs);
		return true; /* no entry is provided to ganesha, so the
			      * readahead state is unchanged */
	}

	/** @todo FSF - when rgw gains mark capability, need to change this
	 *              code...
	 */
	cb_rc = rgw_cb_arg->cb(name, obj, &attrs, rgw_cb_arg->fsal_arg, offset);

	fsal_release_attrs(&attrs);

	return cb_rc <= DIR_READAHEAD;
}

/**
 * @brief Read a directory
 *
 * This function reads the contents of a directory (excluding . and
 * .., which is ironic since the Ceph readdir call synthesizes them
 * out of nothing) and passes dirent information to the supplied
 * callback.
 *
 * @param[in]  dir_hdl     The directory to read
 * @param[in]  whence      The cookie indicating resumption, NULL to start
 * @param[in]  dir_state   Opaque, passed to cb
 * @param[in]  cb          Callback that receives directory entries
 * @param[out] eof         True if there are no more entries
 *
 * @return FSAL status.
 */

static fsal_status_t rgw_fsal_readdir(struct fsal_obj_handle *dir_hdl,
				      fsal_cookie_t *whence, void *cb_arg,
				      fsal_readdir_cb cb, attrmask_t attrmask,
				      bool *eof)
{
	int rc;
	fsal_status_t fsal_status = { ERR_FSAL_NO_ERROR, 0 };
	struct rgw_cb_arg rgw_cb_arg = { cb, cb_arg, dir_hdl, attrmask };

	/* when whence_is_name, whence is a char pointer cast to
	 * fsal_cookie_t */
	const char *r_whence = (const char *)whence;

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);

	struct rgw_handle *dir =
		container_of(dir_hdl, struct rgw_handle, handle);

	LogFullDebug(COMPONENT_FSAL, "%s enter dir_hdl %p", __func__, dir_hdl);

	rc = 0;
	*eof = false;
	rc = rgw_readdir2(export->rgw_fs, dir->rgw_fh, r_whence, rgw_cb,
			  &rgw_cb_arg, eof, RGW_READDIR_FLAG_NONE);
	if (rc < 0)
		return rgw2fsal_error(rc);

	return fsal_status;
}

/**
 * @brief Project cookie offset for a dirent name
 *
 * This optional API function produces the stable offset which
 * corresponds to a given dirent name (FSALs for which there is
 * no stable mapping will not implement).
 *
 * @param[in]  dir_hdl     The containing directory
 * @param[in]  name        The dirent name
 *
 * @return FSAL status.
 */

static fsal_cookie_t rgw_fsal_compute_cookie(struct fsal_obj_handle *dir_hdl,
					     const char *name)
{
	uint64_t offset = 0; /* XXX */

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);

	struct rgw_handle *dir =
		container_of(dir_hdl, struct rgw_handle, handle);

	LogFullDebug(COMPONENT_FSAL, "%s enter dir_hdl %p name %s", __func__,
		     dir_hdl, name);

	if (unlikely(!strcmp(name, ".."))) {
		return 1;
	}

	if (unlikely(!strcmp(name, "."))) {
		return 2;
	}

	(void)rgw_dirent_offset(export->rgw_fs, dir->rgw_fh, name, &offset,
				RGW_DIRENT_OFFSET_FLAG_NONE);

	return offset;
}

/**
 * @brief Help sort dirents.
 *
 * For FSALs that are able to compute the cookie for a filename
 * deterministically from the filename, there must also be a defined order of
 * entries in a directory based on the name (could be strcmp sort, could be
 * strict alpha sort, could be deterministic order based on cookie).
 *
 * Although the cookies could be computed, the caller will already have them
 * and thus will provide them to save compute time.
 *
 * @param[in]  parent   Directory entries belong to.
 * @param[in]  name1    File name of first dirent
 * @param[in]  cookie1  Cookie of first dirent
 * @param[in]  name2    File name of second dirent
 * @param[in]  cookie2  Cookie of second dirent
 *
 * @retval < 0 if name1 sorts before name2
 * @retval == 0 if name1 sorts the same as name2
 * @retval >0 if name1 sorts after name2
 */
int rgw_fsal_dirent_cmp(struct fsal_obj_handle *parent, const char *name1,
			fsal_cookie_t cookie1, const char *name2,
			fsal_cookie_t cookie2)
{
	return strcmp(name1, name2);
}

/**
 * @brief Create a directory
 *
 * This function creates a new directory.
 *
 * For support_ex, this method will handle attribute setting. The caller
 * MUST include the mode attribute and SHOULD NOT include the owner or
 * group attributes if they are the same as the op_ctx->cred.
 *
 * @param[in]     dir_hdl Directory in which to create the directory
 * @param[in]     name    Name of directory to create
 * @param[in]     attrib  Attributes to set on newly created object
 * @param[out]    new_obj Newly created object
 *
 * @note On success, @a new_obj has been ref'd
 *
 * @return FSAL status.
 */

static inline uint32_t fsal2rgw_createmode(enum fsal_create_mode createmode)
{
	uint32_t rgw_cmode = RGW_CREATEMODE_NONE;
	switch ((uint32_t) createmode) {
	case FSAL_UNCHECKED:
		rgw_cmode = RGW_CREATEMODE_UNCHECKED;
		break;
	case FSAL_GUARDED:
		rgw_cmode = RGW_CREATEMODE_GUARDED;
		break;
	case FSAL_EXCLUSIVE:
		rgw_cmode = RGW_CREATEMODE_EXCLUSIVE;
		break;
	case FSAL_EXCLUSIVE_41:
	case FSAL_EXCLUSIVE_9P:
		rgw_cmode = RGW_CREATEMODE_EXCLUSIVE41;
		break;
	};

	return rgw_cmode;
}

/* the attributes librgw sets, as a stat and its RGW_SETATTR_* mask.
 * Size is the caller's:  setattr2 truncates, a create passes it to
 * rgw_open2.  A mode is converted as given;  the caller applies the
 * umask */
static fsal_status_t fsal2rgw_attrs(const struct fsal_attrlist *attrs,
				    struct stat *st, uint32_t *mask)
{
	struct timespec now;

	if (FSAL_TEST_MASK(attrs->valid_mask,
			   ATTR_ATIME_SERVER | ATTR_MTIME_SERVER) &&
	    clock_gettime(CLOCK_REALTIME, &now) != 0) {
		LogDebug(COMPONENT_FSAL, "clock_gettime returned %s (%d)",
			 strerror(errno), errno);
		return posix2fsal_status(errno);
	}

	if (FSAL_TEST_MASK(attrs->valid_mask, ATTR_MODE)) {
		*mask |= RGW_SETATTR_MODE;
		st->st_mode = fsal2unix_mode(attrs->mode);
	}
	if (FSAL_TEST_MASK(attrs->valid_mask, ATTR_OWNER)) {
		*mask |= RGW_SETATTR_UID;
		st->st_uid = attrs->owner;
	}
	if (FSAL_TEST_MASK(attrs->valid_mask, ATTR_GROUP)) {
		*mask |= RGW_SETATTR_GID;
		st->st_gid = attrs->group;
	}
	if (FSAL_TEST_MASK(attrs->valid_mask, ATTR_ATIME)) {
		*mask |= RGW_SETATTR_ATIME;
		st->st_atim = attrs->atime;
	}
	if (FSAL_TEST_MASK(attrs->valid_mask, ATTR_ATIME_SERVER)) {
		*mask |= RGW_SETATTR_ATIME;
		st->st_atim = now;
	}
	if (FSAL_TEST_MASK(attrs->valid_mask, ATTR_MTIME)) {
		*mask |= RGW_SETATTR_MTIME;
		st->st_mtim = attrs->mtime;
	}
	if (FSAL_TEST_MASK(attrs->valid_mask, ATTR_MTIME_SERVER)) {
		*mask |= RGW_SETATTR_MTIME;
		st->st_mtim = now;
	}
	if (FSAL_TEST_MASK(attrs->valid_mask, ATTR_CTIME)) {
		*mask |= RGW_SETATTR_CTIME;
		st->st_ctim = attrs->ctime;
	}

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/* a create's attributes:  the settable ones, with the umask applied to
 * a mode (0600 when none is given), the caller's credentials as owner
 * and group unless given, and a size */
static fsal_status_t fsal2rgw_create_attrs(const struct fsal_attrlist *attrs,
					   struct stat *st, uint32_t *mask)
{
	fsal_status_t status;

	st->st_mode = 0600;
	st->st_uid = op_ctx->creds.caller_uid;
	st->st_gid = op_ctx->creds.caller_gid;
	*mask = RGW_SETATTR_MODE | RGW_SETATTR_UID | RGW_SETATTR_GID;

	if (attrs == NULL)
		return fsalstat(ERR_FSAL_NO_ERROR, 0);

	if (attrs->valid_mask & ~RGW_SETTABLE_ATTRIBUTES) {
		LogDebug(COMPONENT_FSAL,
			 "bad mask %" PRIx64 " not settable %" PRIx64,
			 attrs->valid_mask,
			 attrs->valid_mask & ~RGW_SETTABLE_ATTRIBUTES);
		return fsalstat(ERR_FSAL_INVAL, 0);
	}

	status = fsal2rgw_attrs(attrs, st, mask);
	if (FSAL_IS_ERROR(status))
		return status;

	if (FSAL_TEST_MASK(attrs->valid_mask, ATTR_MODE))
		st->st_mode &= ~op_ctx->fsal_export->exp_ops.fs_umask(
			op_ctx->fsal_export);
	if (FSAL_TEST_MASK(attrs->valid_mask, ATTR_SIZE)) {
		*mask |= RGW_SETATTR_SIZE;
		st->st_size = attrs->filesize;
	}

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/* the writer tag librgw keeps for a v3 write session (rgw_call_ctx):
 * the NFSv4 client's clientid, else the client's address.  0, which
 * librgw takes as the same writer as any other, when the request
 * carries neither */
static uint64_t rgw_client_tag(void)
{
	uint64_t h = 14695981039346656037ULL; /* FNV-1a */
	const char *p;

	if (op_ctx->clientid != NULL && *op_ctx->clientid != 0)
		return *op_ctx->clientid;
	if (op_ctx->client == NULL)
		return 0;
	for (p = op_ctx->client->hostaddr_str; *p != '\0'; ++p) {
		h ^= (unsigned char)*p;
		h *= 1099511628211ULL;
	}
	return h ? h : 1;
}

/* librgw's access mode for openflags;  the global record is read-only or
 * read-write, never write-only */
static int rgw_posix_flags(fsal_openflags_t openflags, bool global)
{
	int posix_flags = 0;

	fsal2posix_openflags(openflags, &posix_flags);
	if (global && (posix_flags & O_ACCMODE) == O_WRONLY)
		posix_flags = (posix_flags & ~O_ACCMODE) | O_RDWR;
	return posix_flags;
}

static bool rgw_state_owner_of(state_owner_t *so, struct rgw_state_owner *lo);

/**
 * @brief Open or reopen an fd (ganesha's fd model)
 *
 * The global:  librgw's V3 record, opened once;  librgw re-establishes it
 * and widens its mode on a write.  A state's fd:  rgw_open2 the first time
 * (or after its close), else rgw_reopen2, which changes the mode and keeps
 * the session (closing to reopen would publish).
 *
 * @param[in] obj_hdl   File on which to operate
 * @param[in] openflags New mode
 * @param[in] fsal_fd   The fd
 *
 * @return FSAL status.
 */
static fsal_status_t rgw_reopen_func(struct fsal_obj_handle *obj_hdl,
				     fsal_openflags_t openflags,
				     struct fsal_fd *fsal_fd)
{
	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);
	struct rgw_fd *my_fd = container_of(fsal_fd, struct rgw_fd, fsal_fd);
	const bool global = fsal_fd->fd_type == FSAL_FD_GLOBAL;
	const int posix_flags = rgw_posix_flags(openflags, global);
	int rc = 0;

	if (fsal_fd->fd_type == FSAL_FD_TEMP) {
		/* fso_persistent_opens:  commonlib makes none */
		LogCrit(COMPONENT_FSAL, "a temporary fd for %p", obj_hdl);
		return fsalstat(ERR_FSAL_SERVERFAULT, 0);
	}

	if (global) {
		if (my_fd->fd == NULL)
			rc = rgw_open2(export->rgw_fs, handle->rgw_fh,
				       &my_fd->fd, NULL, posix_flags,
				       RGW_OPEN_FLAG_V3);
	} else if (my_fd->fd != NULL && fsal_fd->openflags != FSAL_O_CLOSED) {
		rc = rgw_reopen2(my_fd->fd, posix_flags,
				 rgw_deny_flags(openflags));
	} else {
		/* the state's open owner:  its share denies are kept
		 * under its client (§7.5) */
		struct state_t *state =
			&container_of(my_fd, struct rgw_state_fd, rgw_fd)->state;
		struct rgw_state_owner lo;
		struct rgw_open_args args;

		memset(&args, 0, sizeof(args));
		if (state->state_owner &&
		    rgw_state_owner_of(state->state_owner, &lo))
			args.owner = &lo;
		if (my_fd->fd != NULL) {
			/* closed:  a new record */
			(void)rgw_release2(my_fd->fd, RGW_RELEASE_FLAG_NONE);
			my_fd->fd = NULL;
		}
		rc = rgw_open2(export->rgw_fs, handle->rgw_fh, &my_fd->fd, &args,
			       posix_flags, rgw_deny_flags(openflags));
	}
	if (rc < 0)
		return rgw2fsal_error(rc);

	fsal_fd->openflags = FSAL_O_NFS_FLAGS(openflags);
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Close an fd (ganesha's fd model)
 *
 * A state's fd:  the client's open ends, and its session with it, which
 * may publish;  free_state releases the record.  The global:  ganesha's
 * view only;  librgw finalizes its record (idle, rgw_umount).
 *
 * @param[in] obj_hdl File on which to operate
 * @param[in] fsal_fd The fd
 *
 * @return FSAL status.
 */
static fsal_status_t rgw_close_func(struct fsal_obj_handle *obj_hdl,
				    struct fsal_fd *fsal_fd)
{
	struct rgw_fd *my_fd = container_of(fsal_fd, struct rgw_fd, fsal_fd);
	fsal_status_t status = fsalstat(ERR_FSAL_NO_ERROR, 0);

	if (my_fd->fd == NULL || fsal_fd->openflags == FSAL_O_CLOSED)
		return fsalstat(ERR_FSAL_NOT_OPENED, 0);

	if (fsal_fd->fd_type == FSAL_FD_STATE) {
		int rc = rgw_close2(my_fd->fd, RGW_CLOSE_FLAG_NONE);

		/* librgw delivers no GRANT for this fd after its close */
		rgw_drop_blocked_locks(
			container_of(obj_hdl, struct rgw_handle, handle)->export,
			my_fd->fd);

		if (rc < 0)
			status = rgw2fsal_error(rc);
	}
	fsal_fd->openflags = FSAL_O_CLOSED;
	return status;
}

static fsal_status_t rgw_fsal_mkdir(struct fsal_obj_handle *dir_hdl,
				    const char *name,
				    struct fsal_attrlist *attrs_in,
				    struct fsal_obj_handle **obj_hdl,
				    struct fsal_attrlist *attrs_out,
				    struct fsal_attrlist *parent_pre_attrs_out,
				    struct fsal_attrlist *parent_post_attrs_out)
{
	int rc;
	struct rgw_file_handle *rgw_fh;
	struct rgw_handle *obj;
	struct stat st;

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);

	struct rgw_handle *dir =
		container_of(dir_hdl, struct rgw_handle, handle);

	LogFullDebug(COMPONENT_FSAL, "%s enter dir_hdl %p name %s", __func__,
		     dir_hdl, name);

	memset(&st, 0, sizeof(struct stat));

	st.st_uid = op_ctx->creds.caller_uid;
	st.st_gid = op_ctx->creds.caller_gid;
	st.st_mode =
		fsal2unix_mode(attrs_in->mode) &
		~op_ctx->fsal_export->exp_ops.fs_umask(op_ctx->fsal_export);

	uint32_t create_mask = RGW_SETATTR_UID | RGW_SETATTR_GID |
			       RGW_SETATTR_MODE;

	rc = rgw_mkdir(export->rgw_fs, dir->rgw_fh, name, &st, create_mask,
		       &rgw_fh, RGW_MKDIR_FLAG_NONE);
	if (rc < 0)
		return rgw2fsal_error(rc);

	(void)construct_handle(export, rgw_fh, &st, &obj);

	*obj_hdl = &obj->handle;

	if (attrs_out != NULL) {
		posix2fsal_attributes_all(&st, attrs_out);
	}

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Freshen and return attributes
 *
 * This function freshens and returns the attributes of the given
 * file.
 *
 * @param[in]  obj_hdl Object to interrogate
 *
 * @return FSAL status.
 */
static fsal_status_t getattrs(struct fsal_obj_handle *obj_hdl,
			      struct fsal_attrlist *attrs)
{
	int rc;
	struct stat st;
	uint64_t change = 0;

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);

	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);

	LogFullDebug(COMPONENT_FSAL, "%s enter obj_hdl %p", __func__, obj_hdl);

	rc = rgw_getattr2(export->rgw_fs, handle->rgw_fh, &st, &change,
			  RGW_GETATTR_FLAG_NONE);

	if (rc < 0) {
		if (attrs->request_mask & ATTR_RDATTR_ERR) {
			/* Caller asked for error to be visible. */
			attrs->valid_mask = ATTR_RDATTR_ERR;
		}
		return rgw2fsal_error(rc);
	}

	rgw2fsal_attributes(&st, change, attrs);

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Set attributes on an object
 *
 * This function sets attributes on an object.  Which attributes are
 * set is determined by attrib_set->valid_mask. The FSAL must manage bypass
 * or not of share reservations, and a state may be passed.
 *
 * @param[in] obj_hdl    File on which to operate
 * @param[in] state      state_t to use for this operation
 * @param[in] attrib_set Attributes to set
 *
 * @return FSAL status.
 */
fsal_status_t rgw_fsal_setattr2(struct fsal_obj_handle *obj_hdl, bool bypass,
				struct state_t *state,
				struct fsal_attrlist *attrib_set)
{
	fsal_status_t status = { 0, 0 };
	int rc = 0;
	bool has_share = false;
	struct stat st;
	/* Mask of attributes to set */
	uint32_t mask = 0;

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);

	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);
	LogFullDebug(COMPONENT_FSAL, "%s enter obj_hdl %p state %p", __func__,
		     obj_hdl, state);

	if (attrib_set->valid_mask & ~RGW_SETTABLE_ATTRIBUTES) {
		LogDebug(COMPONENT_FSAL,
			 "bad mask %" PRIx64 " not settable %" PRIx64,
			 attrib_set->valid_mask,
			 attrib_set->valid_mask & ~RGW_SETTABLE_ATTRIBUTES);
		return fsalstat(ERR_FSAL_INVAL, 0);
	}

	LogAttrlist(COMPONENT_FSAL, NIV_FULL_DEBUG, "attrs ", attrib_set,
		    false);

	/* apply umask, if mode attribute is to be changed */
	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_MODE))
		attrib_set->mode &= ~op_ctx->fsal_export->exp_ops.fs_umask(
			op_ctx->fsal_export);

	/* Test if size is being set, make sure file is regular and if so,
	 * require a read/write file descriptor.
	 */
	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_SIZE)) {
		if (obj_hdl->type != REGULAR_FILE) {
			LogFullDebug(COMPONENT_FSAL,
				     "Setting size on non-regular file");
			return fsalstat(ERR_FSAL_INVAL, EINVAL);
		}
		if (state == NULL) {
			/* Check share reservation and if OK, update the
			 * counters.
			 */
			status = check_share_conflict_and_update_locked(
				obj_hdl, &handle->share, FSAL_O_CLOSED,
				FSAL_O_WRITE, bypass);

			if (FSAL_IS_ERROR(status)) {
				LogDebug(
					COMPONENT_FSAL,
					"check_share_conflict_and_update_locked failed with %s",
					fsal_err_txt(status));

				return status;
			}

			has_share = true;
		}
	}

	memset(&st, 0, sizeof(struct stat));

	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_SIZE)) {
		rc = rgw_truncate(export->rgw_fs, handle->rgw_fh,
				  attrib_set->filesize, RGW_TRUNCATE_FLAG_NONE);

		if (rc < 0) {
			status = rgw2fsal_error(rc);
			LogDebug(COMPONENT_FSAL, "truncate returned %s (%d)",
				 strerror(-rc), -rc);
			goto out;
		}
	}

	status = fsal2rgw_attrs(attrib_set, &st, &mask);
	if (FSAL_IS_ERROR(status))
		goto out;

	rc = rgw_setattr(export->rgw_fs, handle->rgw_fh, &st, mask,
			 RGW_SETATTR_FLAG_NONE);

	if (rc < 0) {
		LogDebug(COMPONENT_FSAL, "setattr returned %s (%d)",
			 strerror(-rc), -rc);

		status = rgw2fsal_error(rc);
	} else {
		/* Success */
		status = fsalstat(ERR_FSAL_NO_ERROR, 0);
	}

out:

	if (has_share) {
		/* Release the share reservation now by updating the counters.
		 */
		update_share_counters_locked(obj_hdl, &handle->share,
					     FSAL_O_WRITE, FSAL_O_CLOSED);
	}

	return status;
}

/**
 * @brief Rename a file
 *
 * This function renames a file, possibly moving it into another
 * directory.  We assume most checks are done by the caller.
 *
 * @param[in] olddir_hdl Source directory
 * @param[in] old_name   Original name
 * @param[in] newdir_hdl Destination directory
 * @param[in] new_name   New name
 *
 * @return FSAL status.
 */

static fsal_status_t rgw_fsal_rename(
	struct fsal_obj_handle *obj_hdl, struct fsal_obj_handle *olddir_hdl,
	const char *old_name, struct fsal_obj_handle *newdir_hdl,
	const char *new_name, struct fsal_attrlist *olddir_pre_attrs_out,
	struct fsal_attrlist *olddir_post_attrs_out,
	struct fsal_attrlist *newdir_pre_attrs_out,
	struct fsal_attrlist *newdir_post_attrs_out)
{
	int rc;

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);

	struct rgw_handle *olddir =
		container_of(olddir_hdl, struct rgw_handle, handle);

	struct rgw_handle *newdir =
		container_of(newdir_hdl, struct rgw_handle, handle);

	LogFullDebug(
		COMPONENT_FSAL,
		"%s enter obj_hdl %p olddir_hdl %p oname %s newdir_hdl %p nname %s",
		__func__, obj_hdl, olddir_hdl, old_name, newdir_hdl, new_name);

	rc = rgw_rename(export->rgw_fs, olddir->rgw_fh, old_name,
			newdir->rgw_fh, new_name, RGW_RENAME_FLAG_NONE);
	if (rc < 0)
		return rgw2fsal_error(rc);

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Remove a name
 *
 * This function removes a name from the filesystem and possibly
 * deletes the associated file.  Directories must be empty to be
 * removed.
 *
 * @param[in] dir_hdl The directory from which to remove the name
 * @param[in] obj_hdl The object being removed
 * @param[in] name    The name to remove
 *
 * @return FSAL status.
 */

static fsal_status_t rgw_fsal_unlink(
	struct fsal_obj_handle *dir_hdl, struct fsal_obj_handle *obj_hdl,
	const char *name, struct fsal_attrlist *parent_pre_attrs_out,
	struct fsal_attrlist *parent_post_attrs_out)
{
	int rc;

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);

	struct rgw_handle *dir =
		container_of(dir_hdl, struct rgw_handle, handle);

	/* a v3 write session on the file ends here:  discarded or
	 * published by librgw's writer-tag rules */
	struct rgw_call_ctx ctx = { .client_tag = rgw_client_tag() };

	LogFullDebug(COMPONENT_FSAL, "%s enter dir_hdl %p obj_hdl %p name %s",
		     __func__, dir_hdl, obj_hdl, name);

	rc = rgw_unlink2(export->rgw_fs, dir->rgw_fh, name, &ctx,
			 RGW_UNLINK_FLAG_NONE);
	if (rc < 0)
		return rgw2fsal_error(rc);

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Merge a duplicate handle with an original handle
 *
 * This function is used if an upper layer detects that a duplicate
 * object handle has been created. It allows the FSAL to merge anything
 * from the duplicate back into the original.
 *
 * The caller must release the object (the caller may have to close
 * files if the merge is unsuccessful).
 *
 * @param[in]  orig_hdl  Original handle
 * @param[in]  dupe_hdl Handle to merge into original
 *
 * @return FSAL status.
 *
 */

fsal_status_t rgw_merge(struct fsal_obj_handle *orig_hdl,
			struct fsal_obj_handle *dupe_hdl)
{
	fsal_status_t status = { ERR_FSAL_NO_ERROR, 0 };

	if (orig_hdl->type == REGULAR_FILE && dupe_hdl->type == REGULAR_FILE) {
		/* We need to merge the share reservations on this file.
		 * This could result in ERR_FSAL_SHARE_DENIED.
		 */
		struct rgw_handle *orig, *dupe;

		orig = container_of(orig_hdl, struct rgw_handle, handle);
		dupe = container_of(dupe_hdl, struct rgw_handle, handle);

		/* This can block over an I/O operation. */
		status = merge_share(orig_hdl, &orig->share, &dupe->share);
	}

	return status;
}

/**
 * @brief Open a file descriptor for read or write and possibly create
 *
 * This function opens a file for read or write, possibly creating it.
 * If the caller is passing a state, it must hold the state_lock
 * exclusive.
 *
 * state can be NULL which indicates a stateless open (such as via the
 * NFS v3 CREATE operation), in which case the FSAL must assure protection
 * of any resources. If the file is being created, such protection is
 * simple since no one else will have access to the object yet, however,
 * in the case of an exclusive create, the common resources may still need
 * protection.
 *
 * If Name is NULL, obj_hdl is the file itself, otherwise obj_hdl is the
 * parent directory.
 *
 * On an exclusive create, the upper layer may know the object handle
 * already, so it MAY call with name == NULL. In this case, the caller
 * expects just to check the verifier.
 *
 * On a call with an existing object handle for an UNCHECKED create,
 * we can set the size to 0.
 *
 * If attributes are not set on create, the FSAL will set some minimal
 * attributes (for example, mode might be set to 0600).
 *
 * If an open by name succeeds and did not result in Ganesha creating a file,
 * the caller will need to do a subsequent permission check to confirm the
 * open. This is because the permission attributes were not available
 * beforehand.
 *
 * @param[in]     obj_hdl               File to open or parent directory
 * @param[in,out] state                 state_t to use for this operation
 * @param[in]     openflags             Mode for open
 * @param[in]     createmode            Mode for create
 * @param[in]     name                  Name for file if being created or opened
 * @param[in]     attrib_set            Attributes to set on created file
 * @param[in]     verifier              Verifier to use for exclusive create
 * @param[in,out] new_obj               Newly created object
 * @param[in,out] caller_perm_check     The caller must do a permission check
 * @param[in,out] parent_pre_attrs_out  Optional attributes for parent dir
 *                                      before the operation. Should be atomic.
 * @param[in,out] parent_post_attrs_out Optional attributes for parent dir
 *                                      after the operation. Should be atomic.
 *
 * @return FSAL status.
 */
fsal_status_t rgw_fsal_open2(struct fsal_obj_handle *obj_hdl,
			     struct state_t *state, fsal_openflags_t openflags,
			     enum fsal_create_mode createmode, const char *name,
			     struct fsal_attrlist *attrib_set,
			     fsal_verifier_t verifier,
			     struct fsal_obj_handle **new_obj,
			     struct fsal_attrlist *attrs_out,
			     bool *caller_perm_check,
			     struct fsal_attrlist *parent_pre_attrs_out,
			     struct fsal_attrlist *parent_post_attrs_out)
{
	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);
	/* the file:  obj_hdl, or the one created */
	struct rgw_handle *obj = handle;
	struct rgw_file_handle *rgw_fh = handle->rgw_fh;
	/* a state's open carries its share denies (§7.5), and a reclaim
	 * rebinds them (§9);  the global none */
	const uint32_t oflags =
		state ? rgw_deny_flags(openflags) |
				((openflags & FSAL_O_RECLAIM) ?
					 RGW_OPEN_FLAG_RECLAIM :
					 0)
		      : RGW_OPEN_FLAG_V3;
	struct rgw_open_args args;
	struct rgw_state_owner lo;
	struct fsal_attrlist verifier_attr;
	struct stat st_in, st;
	uint64_t change = 0;
	fsal_status_t status = { 0, 0 };
	rgw_open_fd fd = NULL;
	bool created = false;
	bool have_share = false;
	int posix_flags = 0;
	int rc;

	LogFullDebug(COMPONENT_FSAL, "%s enter obj_hdl %p state %p name %s",
		     __func__, obj_hdl, state, name ? name : "<by-handle>");

	if (attrib_set)
		LogAttrlist(COMPONENT_FSAL, NIV_FULL_DEBUG, "attrs ",
			    attrib_set, false);

	fsal2posix_openflags(openflags, &posix_flags);

	memset(&args, 0, sizeof(args));
	memset(&st_in, 0, sizeof(st_in));
	memset(&st, 0, sizeof(st));
	args.attrs_out = &st;
	args.change_out = &change;
	/* a state's open owner:  its share denies are kept under its
	 * client (§7.5) */
	if (state && state->state_owner &&
	    rgw_state_owner_of(state->state_owner, &lo))
		args.owner = &lo;

	if (name && createmode == FSAL_NO_CREATE) {
		/* librgw has no open by name:  look it up, and open that */
		struct fsal_obj_handle *temp = NULL;

		status = obj_hdl->obj_ops->lookup(obj_hdl, name, &temp, NULL);
		if (FSAL_IS_ERROR(status)) {
			LogFullDebug(COMPONENT_FSAL, "lookup returned %s",
				     fsal_err_txt(status));
			return status;
		}

		if (temp->type != REGULAR_FILE) {
			status = (temp->type == DIRECTORY)
					 ? fsalstat(ERR_FSAL_ISDIR, 0)
					 : fsalstat(ERR_FSAL_SYMLINK, 0);
			temp->obj_ops->release(temp);
			LogFullDebug(COMPONENT_FSAL, "open2 returning %s",
				     fsal_err_txt(status));
			return status;
		}

		status = obj_hdl->obj_ops->open2(
			temp, state, openflags, FSAL_NO_CREATE, NULL, NULL,
			verifier, new_obj, attrs_out, caller_perm_check,
			parent_pre_attrs_out, parent_post_attrs_out);
		if (FSAL_IS_ERROR(status)) {
			temp->obj_ops->release(temp);
			LogFullDebug(COMPONENT_FSAL, "open returned %s",
				     fsal_err_txt(status));
		}
		return status;
	}

	if (name) {
		/* a create:  the disposition and every attribute go to
		 * librgw, which applies them before the name is visible */
		if (createmode >= FSAL_EXCLUSIVE) {
			if (attrib_set == NULL) {
				memset(&verifier_attr, 0,
				       sizeof(verifier_attr));
				attrib_set = &verifier_attr;
			}
			set_common_verifier(attrib_set, verifier, false);
		}
		status = fsal2rgw_create_attrs(attrib_set, &st_in,
					       &args.attr_mask);
		if (FSAL_IS_ERROR(status))
			return status;
		args.attrs = &st_in;

		rc = rgw_lookup(export->rgw_fs, handle->rgw_fh, name, &rgw_fh,
				NULL, 0, RGW_LOOKUP_FLAG_CREATE);
		if (rc < 0)
			return rgw2fsal_error(rc);

		/* UNCHECKED creates guarded first, so its attributes are set
		 * only on a file it created */
		args.createmode = (createmode == FSAL_UNCHECKED)
					  ? RGW_CREATEMODE_GUARDED
					  : fsal2rgw_createmode(createmode);
	} else if (state) {
		/* the share reservation, before the open */
		status = check_share_conflict_and_update_locked(
			obj_hdl, &handle->share, FSAL_O_CLOSED, openflags,
			false);
		if (FSAL_IS_ERROR(status))
			return status;
		have_share = true;
	}

	rc = rgw_open2(export->rgw_fs, rgw_fh, &fd, &args, posix_flags,
		       oflags);
	if (rc == 0 && name) {
		created = true;
	} else if (rc == -EEXIST && name) {
		/* the name exists:  UNCHECKED opens it as it is;  an exclusive
		 * create opens it if it is this create's retransmission */
		bool open_existing = (createmode == FSAL_UNCHECKED);

		if (createmode >= FSAL_EXCLUSIVE &&
		    createmode != FSAL_EXCLUSIVE_9P &&
		    rgw_getattr(export->rgw_fs, rgw_fh, &st,
				RGW_GETATTR_FLAG_NONE) == 0 &&
		    check_verifier_stat(&st, verifier, false))
			open_existing = true;

		if (open_existing) {
			args.createmode = RGW_CREATEMODE_NONE;
			args.attr_mask = 0;
			args.attrs = NULL;
			rc = rgw_open2(export->rgw_fs, rgw_fh, &fd, &args,
				       posix_flags, oflags);
		}
	}
	if (rc < 0) {
		status = rgw2fsal_error(rc);
		goto undo;
	}

	if (name) {
		/* the lookup's reference becomes the new handle's */
		(void)construct_handle(export, rgw_fh, &st, &obj);
		*new_obj = &obj->handle;
	} else if (createmode >= FSAL_EXCLUSIVE &&
		   createmode != FSAL_EXCLUSIVE_9P &&
		   !check_verifier_stat(&st, verifier, false)) {
		/* by handle, an exclusive create's retransmission whose
		 * verifier does not match */
		status = fsalstat(posix2fsal_error(EEXIST), EEXIST);
		if (state)
			(void)rgw_release2(fd, RGW_RELEASE_FLAG_NONE);
		goto undo;
	}

	{
		/* the open, into the state's fd or the file's global */
		struct rgw_fd *my_fd =
			state ? &container_of(state, struct rgw_state_fd, state)
					 ->rgw_fd
			      : &obj->fd;
		struct fsal_fd *fsal_fd = &my_fd->fsal_fd;
		fsal_openflags_t old_openflags;

		fsal_start_fd_work_no_reclaim(fsal_fd);
		old_openflags = fsal_fd->openflags;
		my_fd->fd = fd;
		/* the global is shared, and only ever widened */
		fsal_fd->openflags =
			FSAL_O_NFS_FLAGS(openflags) |
			(state ? FSAL_O_CLOSED : FSAL_O_NFS_FLAGS(old_openflags));
		if (old_openflags == FSAL_O_CLOSED)
			insert_fd_lru(fsal_fd);
		else
			bump_fd_lru(fsal_fd);
		fsal_complete_fd_work(fsal_fd);
		if (state && name) {
			/* a new handle:  no reservation can conflict */
			update_share_counters_locked(&obj->handle, &obj->share,
						     FSAL_O_CLOSED, openflags);
		}
	}

	if (attrs_out)
		rgw2fsal_attributes(&st, change, attrs_out);

	/* librgw checks no permission:  only a file this call created
	 * needs none */
	*caller_perm_check = !created;
	return status;

undo:
	if (have_share)
		update_share_counters_locked(obj_hdl, &handle->share, openflags,
					     FSAL_O_CLOSED);
	if (name)
		(void)rgw_fh_rele(export->rgw_fs, rgw_fh,
				  RGW_FH_RELE_FLAG_NONE);
	return status;
} /* rgw_fsal_open2 */

/**
 * @brief Return open status of a state.
 *
 * This function returns open flags representing the current open
 * status for a state. The st_lock must be held.
 *
 * @param[in] obj_hdl     File on which to operate
 * @param[in] state       File state to interrogate
 *
 * @retval Flags representing current open status
 */

fsal_openflags_t rgw_fsal_status2(struct fsal_obj_handle *obj_hdl,
				  struct state_t *state)
{
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);

	if (state == NULL)
		return handle->fd.fsal_fd.openflags;
	return container_of(state, struct rgw_state_fd, state)
		->rgw_fd.fsal_fd.openflags;
}

/**
 * @brief Re-open a file that may be already opened
 *
 * This function supports changing the access mode of a share reservation and
 * thus should only be called with a share state. The st_lock must be held.
 *
 * This MAY be used to open a file the first time if there is no need for
 * open by name or create semantics. One example would be 9P lopen.
 *
 * @param[in] obj_hdl     File on which to operate
 * @param[in] state       state_t to use for this operation
 * @param[in] openflags   Mode for re-open
 *
 * @return FSAL status.
 */

fsal_status_t rgw_fsal_reopen2(struct fsal_obj_handle *obj_hdl,
			       struct state_t *state,
			       fsal_openflags_t openflags)
{
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);
	struct fsal_fd *fsal_fd;
	fsal_openflags_t old_openflags;
	fsal_status_t status;

	LogFullDebug(COMPONENT_FSAL, "%s enter obj_hdl %p state %p", __func__,
		     obj_hdl, state);

	if (state == NULL)
		return fsalstat(ERR_FSAL_INVAL, 0);
	fsal_fd = &container_of(state, struct rgw_state_fd, state)
			   ->rgw_fd.fsal_fd;

	/* no i/o on the fd while its mode changes;  then the share, under
	 * obj_lock, as FSAL_CEPH (the one sequence taking both) */
	fsal_start_fd_work_no_reclaim(fsal_fd);
	old_openflags = fsal_fd->openflags;
	PTHREAD_RWLOCK_wrlock(&obj_hdl->obj_lock);

	status = check_share_conflict(&handle->share, openflags, false);
	if (FSAL_IS_ERROR(status))
		goto out;

	/* a first open by this call (9P lopen), or a mode change */
	status = rgw_reopen_func(obj_hdl, openflags, fsal_fd);
	if (FSAL_IS_ERROR(status))
		goto out;

	if (old_openflags == FSAL_O_CLOSED)
		insert_fd_lru(fsal_fd);
	else
		bump_fd_lru(fsal_fd);
	update_share_counters(&handle->share, old_openflags, openflags);

out:
	PTHREAD_RWLOCK_unlock(&obj_hdl->obj_lock);
	fsal_complete_fd_work(fsal_fd);
	return status;
} /* rgw_fsal_reopen2 */

/**
 * @brief Read data from a file
 *
 * This function reads data from the given file. The FSAL must be able to
 * perform the read whether a state is presented or not. This function also
 * is expected to handle properly bypassing or not share reservations.  This is
 * an (optionally) asynchronous call.  When the I/O is complete, the done
 * callback is called with the results.
 *
 * @param[in]     obj_hdl	File on which to operate
 * @param[in]     bypass	If state doesn't indicate a share reservation,
 *				bypass any deny read
 * @param[in,out] done_cb	Callback to call when I/O is done
 * @param[in,out] read_arg	Info about read, passed back in callback
 * @param[in,out] caller_arg	Opaque arg from the caller for callback
 *
 * @return Nothing; results are in callback
 */

void rgw_fsal_read2(struct fsal_obj_handle *obj_hdl, bool bypass,
		    fsal_async_cb done_cb, struct fsal_io_arg *read_arg,
		    void *caller_arg)
{
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);
	fsal_status_t status = { ERR_FSAL_NO_ERROR, 0 }, status2;
	struct rgw_fd temp_fd = { FSAL_FD_INIT, NULL };
	struct fsal_fd *out_fd;
	uint64_t nb_read = 0;
	int rc;

	LogFullDebug(COMPONENT_FSAL, "%s enter obj_hdl %p state %p", __func__,
		     obj_hdl, read_arg->state);

	if (read_arg->info != NULL) {
		/* Currently we don't support READ_PLUS */
		done_cb(obj_hdl, fsalstat(ERR_FSAL_NOTSUPP, 0), read_arg,
			caller_arg);
		return;
	}

	/* the open for the state (an open's own;  a lock's or a
	 * delegation's open, or a delegation's own), else the global with a
	 * share reservation for the read */
	status = fsal_start_io(&out_fd, obj_hdl, &handle->fd.fsal_fd,
			       &temp_fd.fsal_fd, read_arg->state, FSAL_O_READ,
			       false, NULL, bypass, &handle->share);
	if (FSAL_IS_ERROR(status)) {
		done_cb(obj_hdl, status, read_arg, caller_arg);
		return;
	}

	rc = rgw_readv(container_of(out_fd, struct rgw_fd, fsal_fd)->fd,
		       read_arg->iov, read_arg->iov_count, read_arg->offset,
		       &nb_read, RGW_READ_FLAG_NONE);
	if (rc < 0) {
		status = rgw2fsal_error(rc);
	} else {
		read_arg->io_amount = nb_read;
		read_arg->end_of_file = (nb_read == 0);
	}

	status2 = fsal_complete_io(obj_hdl, out_fd);
	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	if (read_arg->state == NULL)
		update_share_counters_locked(obj_hdl, &handle->share,
					     FSAL_O_READ, FSAL_O_CLOSED);

	done_cb(obj_hdl, status, read_arg, caller_arg);
} /* rgw_fsal_read2 */

/**
 * @brief Write data to a file
 *
 * This function writes data to a file. The FSAL must be able to
 * perform the write whether a state is presented or not. This function also
 * is expected to handle properly bypassing or not share reservations. Even
 * with bypass == true, it will enforce a mandatory (NFSv4) deny_write if
 * an appropriate state is not passed).
 *
 * The FSAL is expected to enforce sync if necessary.
 *
 * @param[in]     obj_hdl        File on which to operate
 * @param[in]     bypass         If state doesn't indicate a share reservation,
 *                               bypass any non-mandatory deny write
 * @param[in,out] done_cb	Callback to call when I/O is done
 * @param[in,out] write_arg	Info about write, passed back in callback
 * @param[in,out] caller_arg	Opaque arg from the caller for callback
 */

void rgw_fsal_write2(struct fsal_obj_handle *obj_hdl, bool bypass,
		     fsal_async_cb done_cb, struct fsal_io_arg *write_arg,
		     void *caller_arg)
{
	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);
	struct rgw_call_ctx ctx = { .client_tag = rgw_client_tag() };
	fsal_status_t status = { ERR_FSAL_NO_ERROR, 0 }, status2;
	struct rgw_fd temp_fd = { FSAL_FD_INIT, NULL };
	struct fsal_fd *out_fd;
	uint64_t nb_written = 0;
	int rc;

	LogFullDebug(COMPONENT_FSAL, "%s enter obj_hdl %p state %p", __func__,
		     obj_hdl, write_arg->state);

	/* the open for the state, else the global with a share reservation
	 * for the write */
	status = fsal_start_io(&out_fd, obj_hdl, &handle->fd.fsal_fd,
			       &temp_fd.fsal_fd, write_arg->state, FSAL_O_WRITE,
			       false, NULL, bypass, &handle->share);
	if (FSAL_IS_ERROR(status)) {
		done_cb(obj_hdl, status, write_arg, caller_arg);
		return;
	}

	rc = rgw_writev2(container_of(out_fd, struct rgw_fd, fsal_fd)->fd,
			 write_arg->iov, write_arg->iov_count,
			 write_arg->offset, &nb_written, &ctx,
			 RGW_WRITE_FLAG_NONE);
	if (rc == 0) {
		write_arg->io_amount = nb_written;
		if (write_arg->fsal_stable) {
			rc = rgw_fsync(export->rgw_fs, handle->rgw_fh,
				       RGW_WRITE_FLAG_NONE);
			if (rc < 0)
				write_arg->fsal_stable = false;
		}
	}
	if (rc < 0)
		status = rgw2fsal_error(rc);

	status2 = fsal_complete_io(obj_hdl, out_fd);
	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	if (write_arg->state == NULL)
		update_share_counters_locked(obj_hdl, &handle->share,
					     FSAL_O_WRITE, FSAL_O_CLOSED);

	done_cb(obj_hdl, status, write_arg, caller_arg);
} /* rgw_fsal_write2 */

/**
 * @brief Commit written data
 *
 * This function flushes possibly buffered data to a file. This method
 * differs from commit due to the need to interact with share reservations
 * and the fact that the FSAL manages the state of "file descriptors". The
 * FSAL must be able to perform this operation without being passed a specific
 * state.
 *
 * @param[in] obj_hdl          File on which to operate
 * @param[in] state            state_t to use for this operation
 * @param[in] offset           Start of range to commit
 * @param[in] len              Length of range to commit
 *
 * @return FSAL status.
 */

fsal_status_t rgw_fsal_commit2(struct fsal_obj_handle *obj_hdl, off_t offset,
			       size_t length)
{
	int rc;

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);

	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);

	LogFullDebug(COMPONENT_FSAL,
		     "%s enter obj_hdl %p offset %" PRIx64 " length %zx",
		     __func__, obj_hdl, (uint64_t)offset, length);

	rc = rgw_commit(export->rgw_fs, handle->rgw_fh, offset, length,
			RGW_FSYNC_FLAG_NONE);
	if (rc < 0)
		return rgw2fsal_error(rc);

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Allocate a state_t structure
 *
 * Note that this is not expected to fail since memory allocation is
 * expected to abort on failure.
 *
 * @param[in] exp_hdl               Export state_t will be associated with
 * @param[in] state_type            Type of state to allocate
 * @param[in] related_state         Related state if appropriate
 *
 * @returns a state structure.
 */

static void rgw_free_state(struct state_t *state)
{
	struct rgw_fd *my_fd =
		&container_of(state, struct rgw_state_fd, state)->rgw_fd;

	/* the state's own open:  close2 ended its session, or the release
	 * ends it now;  freed after every i/o holding the state returned */
	if (my_fd->fd != NULL) {
		int rc = rgw_release2(my_fd->fd, RGW_RELEASE_FLAG_NONE);

		if (rc < 0)
			LogMajor(COMPONENT_FSAL,
				 "rgw_release2 of state %p returned %d", state,
				 rc);
		my_fd->fd = NULL;
	}
	destroy_fsal_fd(&my_fd->fsal_fd);

	gsh_free(state, MEM_COMP_STATE);
}

struct state_t *rgw_alloc_state(struct fsal_export *exp_hdl,
				enum state_type state_type,
				struct state_t *related_state)
{
	struct rgw_state_fd *sfd =
		gsh_calloc(1, sizeof(struct rgw_state_fd), MEM_COMP_STATE);

	/* a lock's or a delegation's i/o uses its open state's fd, which
	 * commonlib's fsal_start_io finds */
	init_fsal_fd(&sfd->rgw_fd.fsal_fd, FSAL_FD_STATE, op_ctx->fsal_export);
	sfd->rgw_fd.fd = NULL;

	return init_state(&sfd->state, rgw_free_state, state_type,
			  related_state);
}

/**
 * @brief Manage closing a file when a state is no longer needed.
 *
 * When the upper layers are ready to dispense with a state, this method is
 * called to allow the FSAL to close any file descriptors or release any other
 * resources associated with the state. A call to free_state should be assumed
 * to follow soon.
 *
 * @param[in] obj_hdl    File on which to operate
 * @param[in] state      state_t to use for this operation
 *
 * @return FSAL status.
 */

fsal_status_t rgw_fsal_close2(struct fsal_obj_handle *obj_hdl,
			      struct state_t *state)
{
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);
	struct rgw_fd *my_fd;

	LogFullDebug(COMPONENT_FSAL, "%s enter obj_hdl %p state %p", __func__,
		     obj_hdl, state);

	if (state == NULL)
		return obj_hdl->obj_ops->close(obj_hdl);
	my_fd = &container_of(state, struct rgw_state_fd, state)->rgw_fd;

	/* a delegation's return closed its fd already (lease_op2);
	 * close_fsal_fd would count the close twice */
	if (my_fd->fsal_fd.openflags == FSAL_O_CLOSED)
		return fsalstat(ERR_FSAL_NO_ERROR, 0);

	if (state->state_type == STATE_TYPE_SHARE ||
	    state->state_type == STATE_TYPE_NLM_SHARE ||
	    state->state_type == STATE_TYPE_9P_FID)
		update_share_counters_locked(obj_hdl, &handle->share,
					     my_fd->fsal_fd.openflags,
					     FSAL_O_CLOSED);

	/* the session ends (close_func);  the record is freed with the
	 * state */
	return close_fsal_fd(obj_hdl, &my_fd->fsal_fd, false);
}

/**
 * @brief the client's reclaim key (FSIO_LOCKING_DESIGN.md §9):  ganesha's
 * recovery tag, as its recovery records know the client;  without one, its
 * co_ownerid
 */
static void rgw_reclaim_key_of(nfs_client_id_t *client,
			       struct rgw_state_owner *lo)
{
	if (client->cid_recov_tag != NULL) {
		lo->reclaim_len = strlen(client->cid_recov_tag);
		lo->reclaim = client->cid_recov_tag;
	} else if (client->cid_client_record != NULL) {
		lo->reclaim_len = client->cid_client_record->cr_client_val_len;
		lo->reclaim = client->cid_client_record->cr_client_val;
	}
}

/**
 * @brief Grant or return a delegation (FSIO_LOCKING_DESIGN.md §7.4)
 *
 * The delegation state's own read open names the file to rgw_deleg, which
 * grants it against the file's delegations and other gateways' opens;
 * ganesha has checked this gateway's own clients.  FSAL_DELEG_NONE
 * returns it;  the open stays until the state's close2, whose close
 * would release it as well.
 *
 * @param[in] obj_hdl File on which to operate
 * @param[in] state   The delegation's state
 * @param[in] owner   The client's owner (state_owner_t)
 * @param[in] deleg   FSAL_DELEG_RD, _WR, or _NONE
 *
 * @return FSAL status;  ERR_FSAL_LOCKED for a conflict
 */
static fsal_status_t rgw_fsal_lease_op2(struct fsal_obj_handle *obj_hdl,
					state_t *state, void *owner,
					fsal_deleg_t deleg)
{
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);
	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);
	state_owner_t *so = owner;
	nfs_client_id_t *client;
	struct rgw_fd *my_fd;
	struct fsal_fd *fsal_fd;
	struct rgw_state_owner lo = { 0 };
	fsal_status_t status = { ERR_FSAL_NO_ERROR, 0 };
	uint32_t type;
	int rc;

	if (state == NULL || so == NULL)
		return fsalstat(ERR_FSAL_INVAL, 0);
	my_fd = &container_of(state, struct rgw_state_fd, state)->rgw_fd;
	fsal_fd = &my_fd->fsal_fd;
	client = so->so_owner.so_nfs4_owner.so_clientrec;
	if (client == NULL)
		return fsalstat(ERR_FSAL_INVAL, 0);

	switch (deleg) {
	case FSAL_DELEG_NONE:
		/* the return:  closing the delegation's own open publishes
		 * what was written under it, then returns it */
		return close_fsal_fd(obj_hdl, fsal_fd, false);
	case FSAL_DELEG_RD:
		type = RGW_DELEG_READ;
		break;
	case FSAL_DELEG_WR:
		type = RGW_DELEG_WRITE;
		break;
	default:
		LogCrit(COMPONENT_FSAL, "Unknown requested lease state");
		return fsalstat(ERR_FSAL_INVAL, 0);
	}

	/* the delegation's own open, which rgw_deleg names:  a write
	 * delegation's is a write open from the grant, a forward proposal
	 * bound to the content as of now, which an S3 PUT passes and the
	 * return publishes if the client wrote (FSIO_LOCKING_DESIGN.md
	 * §6.3);  a read delegation's reads */
	fsal_start_fd_work_no_reclaim(fsal_fd);
	if (fsal_fd->openflags == FSAL_O_CLOSED) {
		status = rgw_reopen_func(obj_hdl,
					 type == RGW_DELEG_WRITE ? FSAL_O_RDWR
								 : FSAL_O_READ,
					 fsal_fd);
		if (FSAL_IS_ERROR(status))
			goto out;
		insert_fd_lru(fsal_fd);
	}

	lo.owner_type = RGW_STATE_OWNER_NFS4_CLIENT;
	lo.client_id = client->cid_clientid;
	rgw_reclaim_key_of(client, &lo);
	rc = rgw_deleg(export->rgw_fs, handle->rgw_fh, my_fd->fd, &lo, type,
		       RGW_DELEG_FLAG_NONE);
	LogDebug(COMPONENT_FSAL,
		 "rgw_deleg of %" PRIu32 " for client %" PRIx64 " on %p:  %d",
		 type, lo.client_id, obj_hdl, rc);
	if (rc == -EAGAIN)
		status = fsalstat(ERR_FSAL_LOCKED, 0);
	else if (rc < 0)
		status = rgw2fsal_error(rc);

out:
	fsal_complete_fd_work(fsal_fd);
	/* not granted:  the delegation state goes, its open with it
	 * (close2, free_state) */
	return status;
}

/**
 * @brief librgw's lock owner, from ganesha's (FSIO_LOCKING_DESIGN.md §7.1)
 *
 * A v4 lock or open owner:  its clientid and owner bytes, the client's
 * reclaim key (rgw_reclaim_key_of);  an NLM owner:  its svid and owner
 * bytes, the caller name as client.  The pointers are ganesha's, copied
 * by librgw during the call.
 *
 * @return false for an owner librgw takes no lock for (9P)
 */
static bool rgw_state_owner_of(state_owner_t *so, struct rgw_state_owner *lo)
{
	nfs_client_id_t *client;

	memset(lo, 0, sizeof(*lo));
	switch (so->so_type) {
	case STATE_LOCK_OWNER_NFSV4:
		lo->owner_type = RGW_STATE_OWNER_NFS4_LOCK;
		break;
	case STATE_OPEN_OWNER_NFSV4:
		lo->owner_type = RGW_STATE_OWNER_NFS4_OPEN;
		break;
#ifdef _USE_NLM
	case STATE_LOCK_OWNER_NLM: {
		state_nlm_client_t *nc = so->so_owner.so_nlm_owner.so_client;

		lo->owner_type = RGW_STATE_OWNER_NLM;
		lo->owner_id = (uint32_t)so->so_owner.so_nlm_owner.so_nlm_svid;
		lo->owner_len = so->so_owner_len;
		lo->owner = so->so_owner_val;
		if (nc != NULL) {
			lo->client_len = nc->slc_nlm_caller_name_len;
			lo->client = nc->slc_nlm_caller_name;
		}
		return true;
	}
#endif
	default:
		return false;
	}
	client = so->so_owner.so_nfs4_owner.so_clientrec;
	lo->client_id = so->so_owner.so_nfs4_owner.so_clientid;
	lo->owner_len = so->so_owner_len;
	lo->owner = so->so_owner_val;
	if (client != NULL)
		rgw_reclaim_key_of(client, lo);
	return true;
}

/* bl taken off the export's list, if it is still there:  true when it
 * was, and the caller frees it.  Compares the pointer only:  bl may be
 * freed already (its GRANT took it) */
static bool rgw_take_blocked(struct rgw_export *export,
			     struct rgw_blocked_lock *bl)
{
	struct glist_head *glist;
	bool found = false;

	PTHREAD_MUTEX_lock(&export->blocked_mtx);
	glist_for_each(glist, &export->blocked_locks) {
		if (glist_entry(glist, struct rgw_blocked_lock, list) == bl) {
			glist_del(glist);
			found = true;
			break;
		}
	}
	PTHREAD_MUTEX_unlock(&export->blocked_mtx);
	return found;
}

/* the blocked lock owner waits for on fd, over lock's range, if any */
static struct rgw_blocked_lock *rgw_find_blocked(struct rgw_export *export,
						 rgw_open_fd fd, void *owner,
						 const fsal_lock_param_t *lock)
{
	struct glist_head *glist;
	struct rgw_blocked_lock *found = NULL;

	PTHREAD_MUTEX_lock(&export->blocked_mtx);
	glist_for_each(glist, &export->blocked_locks) {
		struct rgw_blocked_lock *bl =
			glist_entry(glist, struct rgw_blocked_lock, list);

		if (bl->fd == fd && bl->owner == owner &&
		    bl->lock.lock_start == lock->lock_start &&
		    bl->lock.lock_length == lock->lock_length) {
			found = bl;
			break;
		}
	}
	PTHREAD_MUTEX_unlock(&export->blocked_mtx);
	return found;
}

void rgw_drop_blocked_locks(struct rgw_export *export, rgw_open_fd fd)
{
	struct glist_head *glist, *glistn;

	PTHREAD_MUTEX_lock(&export->blocked_mtx);
	glist_for_each_safe(glist, glistn, &export->blocked_locks) {
		struct rgw_blocked_lock *bl =
			glist_entry(glist, struct rgw_blocked_lock, list);

		if (bl->fd == fd) {
			glist_del(glist);
			gsh_free(bl, MEM_COMP_FSAL);
		}
	}
	PTHREAD_MUTEX_unlock(&export->blocked_mtx);
}

/**
 * @brief A byte-range lock through librgw (FSIO_LOCKING_DESIGN.md §7.2,
 * §8)
 *
 * On the open the lock comes under:  the lock state's open, or for NLM,
 * or a LOCKT without state, the global open.  A blocking lock librgw
 * queues returns ERR_FSAL_BLOCKED.  NLM's is granted:  its GRANT event
 * (rgw_fs_lock_event) goes to ganesha's lock_grant, and ganesha's CANCEL
 * removes it, or releases it once granted.  NFSv4's is polled:  queued
 * RGW_LOCK_NOTIFY, it is granted nothing;  its AVAILABLE event goes to
 * ganesha's lock_avail, the client asks again, and a client that does
 * not lets its turn go (ganesha's CANCEL then has nothing to release).
 * librgw's -EAGAIN is a conflict (ERR_FSAL_DELAY, as ganesha's lock path
 * reads it);  -EBUSY, no coordinator yet, is ERR_FSAL_TRYLATER:  the
 * client retries.
 *
 * @return FSAL status.
 */
static fsal_status_t rgw_fsal_lock_op2(struct fsal_obj_handle *obj_hdl,
				       struct state_t *state, void *owner,
				       fsal_lock_op_t lock_op,
				       fsal_lock_param_t *request_lock,
				       fsal_lock_param_t *conflicting_lock)
{
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);
	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);
	/* the blocked locks' list:  the handle's export's, as its close's */
	struct rgw_export *bexport = handle->export;
	struct rgw_fd temp_fd = { FSAL_FD_INIT, NULL };
	struct fsal_fd *out_fd;
	struct rgw_state_owner lo;
	struct rgw_lock_conflict c = { 0 };
	struct rgw_blocked_lock *bl = NULL;
	fsal_status_t status, status2;
	fsal_openflags_t openflags = FSAL_O_ANY;
	bool bypass = false;
	uint32_t op, type, flags = RGW_LOCK_FLAG_NONE;
	bool polled;
	rgw_open_fd fd;
	int rc;

	if (owner == NULL || !rgw_state_owner_of(owner, &lo) ||
	    request_lock->lock_sle_type != FSAL_POSIX_LOCK)
		return fsalstat(ERR_FSAL_NOTSUPP, 0);
	if (lock_op != FSAL_OP_LOCKT && state == NULL)
		return fsalstat(ERR_FSAL_INVAL, 0);
	/* NFSv4's blocking locks are polled, NLM's granted */
	polled = ((state_owner_t *)owner)->so_type == STATE_LOCK_OWNER_NFSV4;

	type = request_lock->lock_type == FSAL_LOCK_W ? RGW_LOCK_WRITE
						       : RGW_LOCK_READ;
	switch (lock_op) {
	case FSAL_OP_LOCKT:
		/* we may end up on the global open:  no deny mode fails it */
		op = RGW_LOCK_OP_TEST;
		bypass = true;
		break;
	case FSAL_OP_LOCKB:
		flags |= RGW_LOCK_WAIT | (polled ? RGW_LOCK_NOTIFY : 0);
		/* fall through */
	case FSAL_OP_LOCK:
		op = RGW_LOCK_OP_LOCK;
		openflags = type == RGW_LOCK_WRITE ? FSAL_O_WRITE : FSAL_O_READ;
		/* §9:  a lock held through this node's predecessor */
		if (request_lock->lock_reclaim)
			flags |= RGW_LOCK_RECLAIM;
		break;
	case FSAL_OP_UNLOCK:
		op = RGW_LOCK_OP_UNLOCK;
		break;
	case FSAL_OP_CANCEL:
		op = RGW_LOCK_OP_CANCEL;
		if (polled)
			flags |= RGW_LOCK_NOTIFY;
		break;
	default:
		return fsalstat(ERR_FSAL_NOTSUPP, 0);
	}
	/* ganesha's length 0:  to end of file */
	if (request_lock->lock_length == 0)
		flags |= RGW_LOCK_TO_EOF;

	status = fsal_start_io(&out_fd, obj_hdl, &handle->fd.fsal_fd,
			       &temp_fd.fsal_fd, state, openflags, true, NULL,
			       bypass, &handle->share);
	if (FSAL_IS_ERROR(status)) {
		LogDebug(COMPONENT_FSAL, "fsal_start_io failed returning %s",
			 fsal_err_txt(status));
		return status;
	}
	fd = container_of(out_fd, struct rgw_fd, fsal_fd)->fd;

	if (flags & RGW_LOCK_WAIT) {
		/* listed before it is queued:  its GRANT may come at once */
		bl = gsh_calloc(1, sizeof(*bl), MEM_COMP_FSAL);
		bl->export = bexport;
		bl->fd = fd;
		bl->owner = owner;
		bl->lock = *request_lock;
		bl->fh_hk = handle->rgw_fh->fh_hk;
		PTHREAD_MUTEX_lock(&bexport->blocked_mtx);
		glist_add_tail(&bexport->blocked_locks, &bl->list);
		PTHREAD_MUTEX_unlock(&bexport->blocked_mtx);
	} else if (op == RGW_LOCK_OP_CANCEL) {
		bl = rgw_find_blocked(bexport, fd, owner, request_lock);
		if (bl == NULL && polled) {
			/* told available already (AVAILABLE took the cookie):
			 * nothing was granted, nothing to release */
			status = fsalstat(ERR_FSAL_NO_ERROR, 0);
			goto out;
		}
		if (bl == NULL) {
			/* granted already (its GRANT took the cookie):  the
			 * range released */
			op = RGW_LOCK_OP_UNLOCK;
		}
	}

	rc = rgw_lock(export->rgw_fs, handle->rgw_fh, fd, &lo, op, type,
		      request_lock->lock_start, request_lock->lock_length, &c,
		      bl, flags);
	LogFullDebug(COMPONENT_FSAL,
		     "rgw_lock op %" PRIu32 " type %" PRIu32 " [%" PRIu64
		     ", +%" PRIu64 ") on %p:  %d",
		     op, type, request_lock->lock_start,
		     request_lock->lock_length, obj_hdl, rc);

	if (bl != NULL && rc != -EINPROGRESS && rgw_take_blocked(bexport, bl))
		gsh_free(bl, MEM_COMP_FSAL);

	if (rc == 0) {
		status = fsalstat(ERR_FSAL_NO_ERROR, 0);
		if (conflicting_lock != NULL) {
			conflicting_lock->lock_type = FSAL_NO_LOCK;
			conflicting_lock->lock_start = 0;
			conflicting_lock->lock_length = 0;
		}
	} else if (rc == -EINPROGRESS) {
		status = fsalstat(ERR_FSAL_BLOCKED, 0);
	} else if (rc == -EAGAIN) {
		status = fsalstat(ERR_FSAL_DELAY, EAGAIN);
		if (conflicting_lock != NULL) {
			conflicting_lock->lock_type = c.type == RGW_LOCK_WRITE
							      ? FSAL_LOCK_W
							      : FSAL_LOCK_R;
			conflicting_lock->lock_start = c.offset;
			conflicting_lock->lock_length =
				(c.flags & RGW_LOCK_CONFLICT_TO_EOF) ? 0
								     : c.length;
		}
	} else if (rc == -EBUSY) {
		status = fsalstat(ERR_FSAL_TRYLATER, EBUSY);
	} else if (rc == -ENOLCK) {
		status = fsalstat(ERR_FSAL_NOMEM, ENOLCK);
	} else {
		status = rgw2fsal_error(rc);
	}

out:
	status2 = fsal_complete_io(obj_hdl, out_fd);
	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));
	if (state == NULL) {
		/* the temporary share reservation of a LOCKT without state */
		update_share_counters_locked(obj_hdl, &handle->share, openflags,
					     FSAL_O_CLOSED);
	}
	return status;
}

/**
 * @brief Close the global FD for a file
 *
 * Ganesha's close of the global open.  librgw owns that open and
 * finalizes it when it goes idle;  only Ganesha's view of it changes.
 *
 * @param[in] obj_hdl File to close
 *
 * @return FSAL status.
 */
static fsal_status_t rgw_fsal_close(struct fsal_obj_handle *obj_hdl)
{
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);

	/* close_func records it closed;  librgw keeps the record */
	return close_fsal_fd(obj_hdl, &handle->fd.fsal_fd, false);
}

/**
 * @brief Write wire handle
 *
 * This function writes a 'wire' handle to be sent to clients and
 * received from the.
 *
 * @param[in]     obj_hdl  Handle to digest
 * @param[in]     output_type Type of digest requested
 * @param[in,out] fh_desc     Location/size of buffer for
 *                            digest/Length modified to digest length
 *
 * @return FSAL status.
 */

static fsal_status_t handle_to_wire(const struct fsal_obj_handle *obj_hdl,
				    uint32_t output_type,
				    struct gsh_buffdesc *fh_desc)
{
	/* The private 'full' object handle */
	const struct rgw_handle *handle =
		container_of(obj_hdl, const struct rgw_handle, handle);

	switch (output_type) {
		/* Digested Handles */
	case FSAL_DIGEST_NFSV3:
	case FSAL_DIGEST_NFSV4:
		if (fh_desc->len < sizeof(struct rgw_fh_hk)) {
			LogMajor(
				COMPONENT_FSAL,
				"RGW digest_handle: space too small for handle.  Need %zu, have %zu",
				sizeof(handle->rgw_fh), fh_desc->len);
			return fsalstat(ERR_FSAL_TOOSMALL, 0);
		} else {
			memcpy(fh_desc->addr, &(handle->rgw_fh->fh_hk),
			       sizeof(struct rgw_fh_hk));
			fh_desc->len = sizeof(struct rgw_fh_hk);
		}
		break;

	default:
		return fsalstat(ERR_FSAL_SERVERFAULT, 0);
	}

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Give a hash key for file handle
 *
 * This function locates a unique hash key for a given file.
 *
 * @param[in]  obj_hdl The file whose key is to be found
 * @param[out] fh_desc    Address and length of key
 */

static void handle_to_key(struct fsal_obj_handle *obj_hdl,
			  struct gsh_buffdesc *fh_desc)
{
	/* The private 'full' object handle */
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);

	fh_desc->addr = &(handle->rgw_fh->fh_hk);
	fh_desc->len = sizeof(struct rgw_fh_hk);
}

#ifdef USE_FSAL_RGW_XATTRS

struct getxattr_cb_arg {
	xattrvalue4 *value;
	bool found;
	bool too_big;
};

/* Fill the buffer the core allocated (its length plus one), as other FSALs
 * do:  with no buffer, report only the length;  too small, XATTR2BIG, on
 * which the core asks for the length and retries.  librgw does not call
 * back for an absent name, so the caller must check found. */
static int getxattr_cb(rgw_xattrlist *attrs, void *arg, uint32_t flags)
{
	struct getxattr_cb_arg *cb_arg = (struct getxattr_cb_arg *)arg;
	xattrvalue4 *xa_value = cb_arg->value;
	uint32_t len = attrs->xattrs->val.len;

	cb_arg->found = true;
	if (xa_value->utf8string_val == NULL) {
		xa_value->utf8string_len = len;
	} else if (len > xa_value->utf8string_len) {
		cb_arg->too_big = true;
	} else {
		memcpy(xa_value->utf8string_val, attrs->xattrs->val.val, len);
		xa_value->utf8string_val[len] = '\0';
		xa_value->utf8string_len = len;
	}

	return 0;
}

/**
 * @brief Get Extended Attribute
 *
 * The function fetches an extended attr of the object.
 *
 * @param[in]  obj_hdl  Input object to query
 * @param[in]  xa_name  Input xattr name
 * @param[out] xa_value Output xattr value
 */

/*
 * ganesha's xattr ops carry no export permission flags and make no access
 * check, and librgw has no caller credentials, so FSAL_RGW checks, as other
 * FSALs' backends do with the caller's (FSIO design §4.6, A.8).  User
 * xattrs are metadata:  the export's metadata access, then the mode;  the
 * export's superuser passes, a squashed root's credentials arriving mapped
 */
static fsal_status_t xattr_access(struct fsal_obj_handle *obj_hdl,
				  const char *op, bool write)
{
	const uint32_t need = write ? EXPORT_OPTION_MD_WRITE_ACCESS :
				      EXPORT_OPTION_MD_READ_ACCESS;
	fsal_status_t status;

	if ((op_ctx->export_perms.options & need) != need)
		status = fsalstat(write ? ERR_FSAL_ROFS : ERR_FSAL_ACCESS, 0);
	else
		status = fsal_test_access(obj_hdl,
					  FSAL_MODE_MASK_SET(write ? FSAL_W_OK :
								     FSAL_R_OK),
					  NULL, NULL, false);
	if (FSAL_IS_ERROR(status))
		LogDebug(COMPONENT_FSAL, "%s of an xattr denied:  %s", op,
			 msg_fsal_err(status.major));
	return status;
}

static fsal_status_t getxattrs(struct fsal_obj_handle *obj_hdl,
			       xattrvalue4 *xa_name, xattrvalue4 *xa_value)
{
	int rc = 0;
	fsal_status_t status;

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);

	rgw_xattrstr xattr_k = { xa_name->utf8string_val,
				 xa_name->utf8string_len };
	rgw_xattrstr xattr_v = { NULL, 0 };
	rgw_xattr xattrs[1] = { { xattr_k, xattr_v } };
	rgw_xattrlist xattrlist = { xattrs, 1 };
	struct getxattr_cb_arg cb_arg = { xa_value, false, false };

	status = xattr_access(obj_hdl, "GETXATTR", false);
	if (FSAL_IS_ERROR(status))
		return status;

	rc = rgw_getxattrs(export->rgw_fs, handle->rgw_fh, &xattrlist,
			   getxattr_cb, &cb_arg, RGW_GETXATTR_FLAG_NONE);

	/* librgw returns -errno */
	if (rc < 0) {
		LogDebug(COMPONENT_FSAL, "GETEXATTRS returned rc %d", rc);

		if (rc == -ERANGE) {
			status = fsalstat(ERR_FSAL_XATTR2BIG, 0);
			goto out;
		}
		if (rc == -ENODATA) {
			status = fsalstat(ERR_FSAL_NOXATTR, 0);
			goto out;
		}
		status = fsalstat(posix2fsal_error(-rc), -rc);
		goto out;
	}

	if (!cb_arg.found) {
		status = fsalstat(ERR_FSAL_NOXATTR, 0);
		goto out;
	}
	if (cb_arg.too_big) {
		status = fsalstat(ERR_FSAL_XATTR2BIG, 0);
		goto out;
	}

	LogDebug(COMPONENT_FSAL, "GETXATTRS returned value %.*s length %d",
		 xa_value->utf8string_val ? xa_value->utf8string_len : 0,
		 xa_value->utf8string_val ? xa_value->utf8string_val : "",
		 xa_value->utf8string_len);

	status = fsalstat(ERR_FSAL_NO_ERROR, 0);

out:
	return status;
}

/**
 * @brief Set Extended Attribute
 *
 * The function sets an extended attr of the object.
 *
 * @param[in]  obj_hdl  The input object
 * @param[in]  sa_type  Input xattr type
 * @param[in]  xa_name  Input xattr name
 * @param[in]  xa_value Input xattr value to be set
 */

/*
 * The own-handle up-call:  mdcache passes setxattrs and removexattrs
 * straight through, unlike setattr2, and keeps the attributes and change
 * value it had;  invalidated before the call returns, the reply's
 * after-change value is read fresh (FSIO design §4.6)
 */
static void own_handle_upcall(struct rgw_export *export,
			      struct rgw_handle *handle)
{
	const struct fsal_up_vector *up_ops = export->export.up_ops;
	struct gsh_buffdesc fh_desc = { .addr = &handle->rgw_fh->fh_hk,
					.len = sizeof(struct rgw_fh_hk) };
	fsal_status_t status;

	if (!up_ops)
		return;

	status = up_ops->invalidate(up_ops, &fh_desc,
				    FSAL_UP_INVALIDATE_CACHE);
	if (FSAL_IS_ERROR(status)) {
		LogMajor(COMPONENT_FSAL_UP,
			 "own-handle invalidate of %" PRIu64 ":%" PRIu64
			 " failed:  %s",
			 handle->rgw_fh->fh_hk.bucket,
			 handle->rgw_fh->fh_hk.object,
			 msg_fsal_err(status.major));
	}
}

static fsal_status_t setxattrs(struct fsal_obj_handle *obj_hdl,
			       setxattr_option4 sa_type, xattrvalue4 *xa_name,
			       xattrvalue4 *xa_value)
{
	int rc = 0;
	fsal_status_t status = { 0, 0 };

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);

	rgw_xattrstr xattr_k = { xa_name->utf8string_val,
				 xa_name->utf8string_len };
	rgw_xattrstr xattr_v = { xa_value->utf8string_val,
				 xa_value->utf8string_len };
	rgw_xattr xattr = { xattr_k, xattr_v };
	rgw_xattrlist xattrlist = { &xattr, 1 };

	status = xattr_access(obj_hdl, "SETXATTR", true);
	if (FSAL_IS_ERROR(status))
		return status;

	rc = rgw_setxattrs(export->rgw_fs, handle->rgw_fh, &xattrlist,
			   RGW_SETXATTR_FLAG_NONE);

	/* librgw returns -errno */
	if (rc < 0) {
		LogDebug(COMPONENT_FSAL, "SETXATTRS returned rc %d", rc);
		status = fsalstat(posix2fsal_error(-rc), -rc);
		goto out;
	}
	own_handle_upcall(export, handle);
	status = fsalstat(ERR_FSAL_NO_ERROR, 0);

out:
	return status;
}

/**
 * @brief Remove Extended Attribute
 *
 * This function removes an extended attribute of the object.
 *
 * @param[in]  obj_hdl  The input object
 * @param[in]  xa_name  Input xattr name to be removed
 *
 * @return FSAL status.
 */

static fsal_status_t removexattrs(struct fsal_obj_handle *obj_hdl,
				  xattrvalue4 *xa_name)
{
	int rc = 0;
	fsal_status_t status = { 0, 0 };

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);

	rgw_xattrstr xattr_k = { xa_name->utf8string_val,
				 xa_name->utf8string_len };
	rgw_xattrstr xattr_v = { NULL, 0 };
	rgw_xattr xattr = { xattr_k, xattr_v };
	rgw_xattrlist xattrlist = { &xattr, 1 };

	status = xattr_access(obj_hdl, "REMOVEXATTR", true);
	if (FSAL_IS_ERROR(status))
		return status;

	rc = rgw_rmxattrs(export->rgw_fs, handle->rgw_fh, &xattrlist,
			  RGW_RMXATTR_FLAG_NONE);

	/* librgw returns -errno */
	if (rc < 0) {
		LogDebug(COMPONENT_FSAL, "REMOVEXATTRS returned rc %d", rc);
		status = fsalstat(posix2fsal_error(-rc), -rc);
		goto out;
	}
	own_handle_upcall(export, handle);
	status = fsalstat(ERR_FSAL_NO_ERROR, 0);

out:
	return status;
}

struct lxattr_cb_arg {
	char *buf;
	size_t len;
	size_t size;
};

#define XATTR_USER_PREFIX "user."
#define XATTR_USER_PREFIX_LEN (sizeof(XATTR_USER_PREFIX) - 1)

/* librgw returns names without a namespace;  build the buffer listxattr(2)
 * would return, "user."-prefixed and NUL-separated, for
 * fsal_listxattr_helper(), which strips the prefix and applies the byte
 * budget and the cookie. */
static int lsxattr_cb(rgw_xattrlist *attrs, void *arg, uint32_t flag)
{
	struct lxattr_cb_arg *cb_arg = (struct lxattr_cb_arg *)arg;

	for (uint32_t ix = 0; ix < attrs->xattr_cnt; ++ix) {
		rgw_xattr *xattr = &(attrs->xattrs[ix]);
		size_t need = XATTR_USER_PREFIX_LEN + xattr->key.len + 1;

		if (xattr->key.len == 0)
			continue;

		if (cb_arg->len + need > cb_arg->size) {
			cb_arg->size = (cb_arg->len + need) * 2;
			cb_arg->buf = gsh_realloc(cb_arg->buf, cb_arg->size,
						  MEM_COMP_FSAL);
		}
		memcpy(cb_arg->buf + cb_arg->len, XATTR_USER_PREFIX,
		       XATTR_USER_PREFIX_LEN);
		memcpy(cb_arg->buf + cb_arg->len + XATTR_USER_PREFIX_LEN,
		       xattr->key.val, xattr->key.len);
		cb_arg->len += need;
		cb_arg->buf[cb_arg->len - 1] = '\0';
	}

	return 0;
}

/**
 * @brief List Extended Attribute
 *
 * The function fetches the list of extended attribute of the object.
 *
 * @param[in]		obj_hdl		The input object
 * @param[in]		la_maxcount	Input max number of bytes for names
 * @param[in,out]	la_cookie	In/out cookie
 * @param[out]		lr_eof		Output eof set if no more xattrs
 * @param[out]		lr_names	Output list of xattr names this buffer
 *					size is double the size of la_maxcount
 *					to allow for component4 overhead
 *
 * @return FSAL status.
 */

static fsal_status_t listxattrs(struct fsal_obj_handle *obj_hdl,
				count4 la_maxcount, nfs_cookie4 *la_cookie,
				bool_t *lr_eof, xattrlist4 *lr_names)
{
	int rc = 0;
	fsal_status_t status = { 0, 0 };

	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);

	struct lxattr_cb_arg cb_arg = { NULL, 0, 0 };

	status = xattr_access(obj_hdl, "LISTXATTR", false);
	if (FSAL_IS_ERROR(status))
		return status;

	rc = rgw_lsxattrs(export->rgw_fs, handle->rgw_fh,
			  NULL /* filter_prefix not yet implemented in RGW */,
			  lsxattr_cb, &cb_arg, RGW_LSXATTR_FLAG_NONE);

	/* librgw returns -errno */
	if (rc < 0) {
		LogDebug(COMPONENT_FSAL, "LISTXATTRS returned rc %d", rc);
		status = fsalstat(posix2fsal_error(-rc), -rc);
		goto out;
	}

	status = fsal_listxattr_helper(cb_arg.buf, cb_arg.len, la_maxcount,
				       la_cookie, lr_eof, lr_names);

out:
	if (cb_arg.buf)
		gsh_free(cb_arg.buf, MEM_COMP_FSAL);
	return status;
}

#endif

/**
 * @brief Override functions in ops vector
 *
 * This function overrides implemented functions in the ops vector
 * with versions for this FSAL.
 *
 * @param[in] ops Handle operations vector
 */

/**
 * @brief The overwrite access check's identity (FSIO)
 *
 * While an unpublished overwrite of the object's published content is
 * under way, readers of that content must also be allowed by the owner,
 * group and mode it began under;  librgw reports none to the handle that
 * writes it.  Raw:  the export's view is not applied.
 */
static fsal_status_t rgw_fsal_access_restriction(struct fsal_obj_handle *obj_hdl,
						 struct fsal_attrlist *ids_out,
						 bool *applies)
{
	struct rgw_export *export =
		container_of(op_ctx->fsal_export, struct rgw_export, export);
	struct rgw_handle *handle =
		container_of(obj_hdl, struct rgw_handle, handle);
	struct rgw_overwrite_identity id;
	int rc;

	*applies = false;
	rc = rgw_get_overwrite_identity(export->rgw_fs, handle->rgw_fh, &id,
					RGW_OVERWRITE_FLAG_NONE);
	if (rc < 0)
		return rgw2fsal_error(rc);
	if (rc == 0)
		return fsalstat(ERR_FSAL_NO_ERROR, 0);

	*applies = true;
	if (id.mask & RGW_OVERWRITE_UID) {
		ids_out->owner = id.uid;
		FSAL_SET_MASK(ids_out->valid_mask, ATTR_OWNER);
	}
	if (id.mask & RGW_OVERWRITE_GID) {
		ids_out->group = id.gid;
		FSAL_SET_MASK(ids_out->valid_mask, ATTR_GROUP);
	}
	if (id.mask & RGW_OVERWRITE_MODE) {
		ids_out->mode = unix2fsal_mode(id.mode);
		FSAL_SET_MASK(ids_out->valid_mask, ATTR_MODE);
	}
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

void handle_ops_init(struct fsal_obj_ops *ops)
{
	fsal_default_obj_ops_init(ops);

	ops->release = release;
	ops->merge = rgw_merge;
	ops->lookup = lookup;
#ifdef USE_FSAL_RGW_XATTRS
	ops->getxattrs = getxattrs;
	ops->setxattrs = setxattrs;
	ops->removexattrs = removexattrs;
	ops->listxattrs = listxattrs;
#endif
	ops->mkdir = rgw_fsal_mkdir;
	ops->readdir = rgw_fsal_readdir;
	ops->compute_readdir_cookie = rgw_fsal_compute_cookie;
	ops->dirent_cmp = rgw_fsal_dirent_cmp;
	ops->getattrs = getattrs;
	ops->rename = rgw_fsal_rename;
	ops->unlink = rgw_fsal_unlink;
	ops->close = rgw_fsal_close;
	ops->handle_to_wire = handle_to_wire;
	ops->handle_to_key = handle_to_key;
	ops->open2 = rgw_fsal_open2;
	ops->status2 = rgw_fsal_status2;
	ops->reopen2 = rgw_fsal_reopen2;
	ops->read2 = rgw_fsal_read2;
	ops->write2 = rgw_fsal_write2;
	ops->commit2 = rgw_fsal_commit2;
	ops->setattr2 = rgw_fsal_setattr2;
	ops->close2 = rgw_fsal_close2;
	ops->lease_op2 = rgw_fsal_lease_op2;
	ops->lock_op2 = rgw_fsal_lock_op2;
	ops->reopen_func = rgw_reopen_func;
	ops->close_func = rgw_close_func;
	ops->access_restriction = rgw_fsal_access_restriction;
}
