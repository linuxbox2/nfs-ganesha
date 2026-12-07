// SPDX-License-Identifier: LGPL-3.0-or-later
/*
 * vim:noexpandtab:shiftwidth=8:tabstop=8:
 *
 * Copyright © 2017, Red Hat, Inc.
 * Author: Matt Benjamin <mbenjamin@redhat.com>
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
 * @file   FSAL_RGW/up.c
 * @author Matt Benjamin <mbenjamin@redhat.com>
 * @date   Fri Jan 19 18:07:01 2017
 *
 * @brief Upcalls
 *
 * Use new generic invalidate hook to drive upcalls.
 */

#include <fcntl.h>
#include "fsal.h"
#include "fsal_types.h"
#include "fsal_convert.h"
#include "fsal_api.h"
#include "internal.h"
#include "nfs_exports.h"
#include "FSAL/fsal_commonlib.h"

/**
 * @brief Invalidate an inode (dispatch upcall)
 *
 * This function terminates an invalidate upcall from librgw.  Since
 * upcalls are asynchronous, no upcall thread is required.
 *
 * @param[in] cmount The mount context
 * @param[in] fh_hk The object being invalidated
 * @param[in] handle The export registered, the stacked export over ours
 *
 * @return FSAL status codes.
 */

void rgw_fs_invalidate(void *handle, struct rgw_fh_hk fh_hk)
{
	/* the export registered:  the stacked (mdcache) export over ours */
	struct fsal_export *export = (struct fsal_export *)handle;
	const struct fsal_up_vector *up_ops;

	LogFullDebug(COMPONENT_FSAL_UP,
		     "%s: invalidate on fh_hk %" PRIu64 ":%" PRIu64 "\n",
		     __func__, fh_hk.bucket, fh_hk.object);

	if (!export) {
		LogMajor(COMPONENT_FSAL_UP,
			 "up/invalidate: called w/nil export");
		return;
	}

	up_ops = export->up_ops;
	if (!up_ops) {
		LogMajor(COMPONENT_FSAL_UP,
			 "up/invalidate: nil FSAL_UP ops vector");
		return;
	}

	fsal_status_t status;
	struct gsh_buffdesc fh_desc;

	fh_desc.addr = &fh_hk;
	fh_desc.len = sizeof(struct rgw_fh_hk);

	/* invalidate me, my man */
	status = up_ops->invalidate(up_ops, &fh_desc, FSAL_UP_INVALIDATE_CACHE);
	if (FSAL_IS_ERROR(status)) {
		LogMajor(COMPONENT_FSAL_UP,
			 "up/invalidate: error invalidating fh_hk %" PRIu64
			 ":%" PRIu64 "\n",
			 fh_hk.bucket, fh_hk.object);
	}
}

/**
 * @brief Update an inode's cached attributes (dispatch upcall)
 *
 * librgw's own change to an object (an FSIO publish, FSIO design §4.6,
 * A.6), with the attributes rgw_getattr2() now returns:  mdcache installs
 * them without asking, the publishing gateway's change value and times
 * aliased as its clients last saw them.  mdcache applies nothing to an
 * entry whose attributes it does not trust, its next GETATTR asking.
 *
 * @param[in] handle The export registered, the stacked export over ours
 * @param[in] fh_hk  The object updated
 * @param[in] st     Its attributes
 * @param[in] change Its change value, 0 for none
 */

void rgw_fs_update(void *handle, struct rgw_fh_hk fh_hk, const struct stat *st,
		   uint64_t change)
{
	struct fsal_export *export = (struct fsal_export *)handle;
	const struct fsal_up_vector *up_ops;
	struct gsh_buffdesc fh_desc = { .addr = &fh_hk,
					.len = sizeof(struct rgw_fh_hk) };
	struct fsal_attrlist attrs;
	fsal_status_t status;

	if (!export || !export->up_ops) {
		LogMajor(COMPONENT_FSAL_UP, "up/update: no export or up ops");
		return;
	}
	up_ops = export->up_ops;

	fsal_prepare_attrs(&attrs, 0);
	rgw2fsal_attributes(st, change, &attrs);
	/* what an update may not change */
	FSAL_UNSET_MASK(attrs.valid_mask,
			ATTR_TYPE | ATTR_FSID | ATTR_FILEID | ATTR_RAWDEV);

	/* ERR_FSAL_INVAL:  nothing changed, mdcache stops trusting the entry
	 * and its next GETATTR asks */
	status = up_ops->update(up_ops, &fh_desc, &attrs, fsal_up_update_null);
	if (FSAL_IS_ERROR(status) && status.major != ERR_FSAL_INVAL) {
		LogMajor(COMPONENT_FSAL_UP,
			 "up/update: error updating fh_hk %" PRIu64 ":%" PRIu64
			 ":  %s",
			 fh_hk.bucket, fh_hk.object, msg_fsal_err(status.major));
	}
	fsal_release_attrs(&attrs);
}
