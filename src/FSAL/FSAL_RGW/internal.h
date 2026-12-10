/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Copyright © Red Hat 2015
 * Author: Orit Wasserman <owasserm@redhat.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public License
 * as published by the Free Software Foundation; either version 3 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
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

/**
 * @file   internal.h
 * @brief Internal declarations for the RGW FSAL
 *
 * This file includes declarations of data types, functions,
 * variables, and constants for the RGW FSAL.
 */

#ifndef FSAL_RGW_INTERNAL_INTERNAL
#define FSAL_RGW_INTERNAL_INTERNAL

#include <stdbool.h>
#include <uuid/uuid.h>
#include <dirent.h> /* NAME_MAX */

#include "fsal.h"
#include "fsal_types.h"
#include "fsal_api.h"
#include "fsal_convert.h"
#include "sal_data.h"

#include <include/rados/librgw.h>
#include <include/rados/rgw_file.h>

#if (!GSH_CHECK_VERSION(1, 8, 0, LIBRGW_FILE_VER_MAJOR, LIBRGW_FILE_VER_MINOR, \
			LIBRGW_FILE_VER_EXTRA))
#error rados/rgw_file.h version unsupported (require >= 1.8.0)
#endif

/**
 * RGW Main (global) module object
 */

struct rgw_fsal_module {
	struct fsal_module fsal;
	struct fsal_obj_ops handle_ops;
	char *conf_path;
	char *name;
	char *cluster;
	char *init_args;
	librgw_t rgw;
};
extern struct rgw_fsal_module RGWFSM;

/* librgw shut down when the module's last export is released */
void rgw_fsal_release_library(struct fsal_module *fsal_hdl);

#define MAXUIDLEN 32
#define MAXKEYLEN 20
#define MAXSECRETLEN 40

/**
 * RGW internal export object
 */

struct rgw_export {
	struct fsal_export export; /*< The public export object */
	struct rgw_fs *rgw_fs; /*< "Opaque" fs handle */
	struct rgw_handle *root; /*< root handle */
	char *rgw_name;
	char *rgw_user_id;
	char *rgw_access_key_id;
	char *rgw_secret_access_key;
	uint32_t fsio_delivery; /*< RGW_FSIO_DELIVERY_*, FSIO_Delivery */
	/** FSIO_LOCKING_DESIGN.md §7.2:  the blocking locks queued in
	 *  librgw, each the cookie rgw_lock carries;  under blocked_mtx */
	pthread_mutex_t blocked_mtx;
	struct glist_head blocked_locks;
};

/**
 * A blocking lock queued in librgw:  its rgw_lock cookie.  Off the
 * export's list at its GRANT, which ganesha's lock_grant then takes, or
 * at its CANCEL, or when its fd closes;  freed by whoever takes it off.
 * owner is ganesha's state_owner_t, held by its blocked lock entry.
 */
struct rgw_blocked_lock {
	struct glist_head list;
	struct rgw_export *export;
	rgw_open_fd fd;
	void *owner;
	fsal_lock_param_t lock;
	struct rgw_fh_hk fh_hk;
};

/* the export's blocked locks on fd, dropped:  its close leaves no GRANT */
void rgw_drop_blocked_locks(struct rgw_export *export, rgw_open_fd fd);

/**
 * A librgw open in ganesha's fd model, which FSAL_RGW declares
 * fso_persistent_opens:  commonlib never closes one for its own reasons.
 *
 * fd is librgw's open record, NULL until first opened.  The handle's
 * global fd is librgw's V3 record, the same for every V3 open, valid for
 * the handle's lifetime:  librgw finalizes and re-establishes the session
 * behind it, so its close_func changes only ganesha's view.  A state's fd
 * is a per-open record:  close_func closes it (rgw_close2, which ends the
 * session and may publish), free_state releases it.
 */
struct rgw_fd {
	/** open and share mode plus fd management;  MUST be first */
	struct fsal_fd fsal_fd;
	rgw_open_fd fd;
};

/**
 * The RGW FSAL internal object handle
 */

struct rgw_handle {
	struct fsal_obj_handle handle; /*< The public handle */
	struct rgw_file_handle *rgw_fh; /*< RGW-internal file handle */
	const struct fsal_up_vector *up_ops; /*< Upcall operations */
	struct rgw_export *export; /*< The first export this handle
					 *< belongs to */
	struct fsal_share share;
	struct rgw_fd fd; /*< the global (v3) open */
};

/**
 * The RGW FSAL open state record
 */

struct rgw_state_fd {
	/** state MUST be first to use default free_state */
	struct state_t state;
	/** MUST follow state:  commonlib finds a state's fd at state + 1.
	 *  SHARE, NLM_SHARE, 9P_FID:  the open;  DELEG:  the delegation's own
	 *  open, which rgw_deleg names and whose close returns it, and which
	 *  carries the delegation's i/o once its open state is gone;  a write
	 *  delegation's a write open from the grant */
	struct rgw_fd rgw_fd;
};

/**
 * The attributes this FSAL can interpret or supply.
 * Currently FSAL_RGW uses posix2fsal_attributes, so we should indicate support
 * for at least those attributes.
 */
#ifdef USE_FSAL_RGW_XATTRS
#define RGW_SUPPORTED_ATTRIBUTES ((ATTRS_POSIX | ATTR4_XATTR))
#else
#define RGW_SUPPORTED_ATTRIBUTES (ATTRS_POSIX)
#endif

/**
 * The attributes this FSAL can set.
 */
#ifdef USE_FSAL_RGW_XATTRS
#define RGW_SETTABLE_ATTRIBUTES                                                \
	((const attrmask_t)(ATTR_MODE | ATTR_OWNER | ATTR_GROUP | ATTR_ATIME | \
			    ATTR_CTIME | ATTR_MTIME | ATTR_SIZE |              \
			    ATTR_MTIME_SERVER | ATTR_ATIME_SERVER |            \
			    ATTR4_XATTR))
#else
#define RGW_SETTABLE_ATTRIBUTES                                                \
	((const attrmask_t)(ATTR_MODE | ATTR_OWNER | ATTR_GROUP | ATTR_ATIME | \
			    ATTR_CTIME | ATTR_MTIME | ATTR_SIZE |              \
			    ATTR_MTIME_SERVER | ATTR_ATIME_SERVER))
#endif

/**
 * Linux supports a stripe pattern with no more than 4096 stripes, but
 * for now we stick to 1024 to keep them da_addrs from being too
 * gigantic.
 */

static const size_t BIGGEST_PATTERN = 1024;

/* Prototypes */
int construct_handle(struct rgw_export *export,
		     struct rgw_file_handle *rgw_file_handle, struct stat *st,
		     struct rgw_handle **obj);
void deconstruct_handle(struct rgw_handle *obj);

fsal_status_t rgw2fsal_error(const int errorcode);
void rgw2fsal_attributes(const struct stat *st, uint64_t change,
			 struct fsal_attrlist *attrs);
void export_ops_init(struct export_ops *ops);
void handle_ops_init(struct fsal_obj_ops *ops);
struct state_t *rgw_alloc_state(struct fsal_export *exp_hdl,
				enum state_type state_type,
				struct state_t *related_state);
void rgw_fs_invalidate(void *handle, struct rgw_fh_hk fh_hk);

/* ganesha's share denies as librgw's (FSIO_LOCKING_DESIGN.md §7.5), one
 * for one */
static inline uint32_t rgw_deny_flags(fsal_openflags_t openflags)
{
	return ((openflags & FSAL_O_DENY_READ) ? RGW_OPEN_FLAG_DENY_READ : 0) |
	       ((openflags & FSAL_O_DENY_WRITE) ? RGW_OPEN_FLAG_DENY_WRITE :
						   0) |
	       ((openflags & FSAL_O_DENY_WRITE_MAND) ?
			RGW_OPEN_FLAG_DENY_WRITE_MAND :
			0);
}
int rgw_fs_lock_event(void *arg, const struct rgw_lock_event *ev);
void rgw_fs_update(void *handle, struct rgw_fh_hk fh_hk, const struct stat *st,
		   uint64_t change);
#endif /* !FSAL_RGW_INTERNAL_INTERNAL */
