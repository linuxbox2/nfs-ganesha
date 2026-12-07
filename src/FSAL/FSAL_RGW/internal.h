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

#if (!GSH_CHECK_VERSION(1, 4, 1, LIBRGW_FILE_VER_MAJOR, LIBRGW_FILE_VER_MINOR, \
			LIBRGW_FILE_VER_EXTRA))
#error rados/rgw_file.h version unsupported (require >= 1.4.1)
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
};

/**
 * A native librgw open.  The handle holds the v3 global open;  each
 * NFSv4 open state holds its own.
 *
 * fd is librgw's open record.  NULL means librgw was never opened for
 * this.  The global fd, once set, stays valid for the handle's
 * lifetime:  librgw finalizes and re-establishes the session behind it.
 * Only release clears it.
 *
 * openflags is Ganesha's view:  the access and deny granted, used for
 * share accounting and status2.  FSAL close() sets the global's to
 * FSAL_O_CLOSED and leaves fd alone.
 */
struct rgw_open {
	rgw_open_fd fd;
	fsal_openflags_t openflags;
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
	struct rgw_open global; /*< the v3 global open */
};

/**
 * The RGW FSAL open state record
 */

struct rgw_open_state {
	/** state MUST be first to use default free_state */
	struct state_t state;
	struct rgw_open open; /*< SHARE, NLM_SHARE, 9P_FID:  this state's own
			       *< open;  DELEG will hold its own as well,
			       *< since a delegation outlives its open */
	struct rgw_open_state *related; /*< LOCK:  the open state it was
					 *< created under, ref held */
};

/* The open an I/O on (handle, state) uses.  No state:  the global. */
static inline struct rgw_open *rgw_open_of(struct rgw_handle *handle,
					   struct state_t *state)
{
	struct rgw_open_state *os;

	if (state == NULL)
		return &handle->global;
	os = container_of(state, struct rgw_open_state, state);
	return (os->related != NULL) ? &os->related->open : &os->open;
}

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
void rgw_fs_update(void *handle, struct rgw_fh_hk fh_hk, const struct stat *st,
		   uint64_t change);
#endif /* !FSAL_RGW_INTERNAL_INTERNAL */
