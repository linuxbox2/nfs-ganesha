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
#include "fridgethr.h"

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

/**
 * @brief A queued blocking lock granted, or (NFSv4's, polled) available
 * (FSIO_LOCKING_DESIGN.md §7.2)
 *
 * The cookie is the blocked lock lock_op2 listed;  librgw delivers its
 * event only while it is pending -- not after its CANCEL or its fd's
 * close -- so it is live here.  Off the list, it goes to ganesha's
 * lock_grant or lock_avail, queued;  a grant not queued, librgw releases.
 *
 * @return 0 taken;  -ENOENT, not taken
 */
static int rgw_lock_granted(struct fsal_export *export,
			    const struct rgw_lock_event *ev)
{
	struct rgw_blocked_lock *bl = ev->cookie;
	struct gsh_buffdesc fh_desc;
	fsal_status_t status;

	PTHREAD_MUTEX_lock(&bl->export->blocked_mtx);
	glist_del(&bl->list);
	PTHREAD_MUTEX_unlock(&bl->export->blocked_mtx);
	fh_desc.addr = &bl->fh_hk;
	fh_desc.len = sizeof(struct rgw_fh_hk);
	LogDebug(COMPONENT_FSAL_UP,
		 "up/grant: [%" PRIu64 ", +%" PRIu64 ") on fh_hk %" PRIu64
		 ":%" PRIu64,
		 bl->lock.lock_start, bl->lock.lock_length, bl->fh_hk.bucket,
		 bl->fh_hk.object);
	/* each copies the file key and the lock */
	if (ev->event == RGW_LOCK_EVENT_AVAILABLE)
		status = up_async_lock_avail(general_fridge, export->up_ops,
					     &fh_desc, bl->owner, &bl->lock,
					     NULL, NULL);
	else
		status = up_async_lock_grant(general_fridge, export->up_ops,
					     &fh_desc, bl->owner, &bl->lock,
					     NULL, NULL);
	gsh_free(bl, MEM_COMP_FSAL);
	if (FSAL_IS_ERROR(status)) {
		LogMajor(COMPONENT_FSAL_UP, "up/grant: cannot queue it:  %s",
			 msg_fsal_err(status.major));
		return -ENOENT;
	}
	return 0;
}

/**
 * @brief A lock or delegation event from librgw (FSIO_LOCKING_DESIGN.md
 * §7.6)
 *
 * RECALL:  another gateway's open, or an S3 PUT, conflicts with a
 * delegation this gateway granted on the file;  ganesha recalls the
 * file's delegations from their clients, queued, as librgw asks.  The
 * client's DELEGRETURN, or ganesha's revoke, returns it through
 * lease_op2.  GRANT, AVAILABLE:  a blocking lock lock_op2 queued, granted
 * (NLM) or grantable (NFSv4, which asks again).
 *
 * @param[in] arg The export registered, the stacked export over ours
 * @param[in] ev  The event
 *
 * @return 0 taken;  -ENOENT, librgw releases it
 */

int rgw_fs_lock_event(void *arg, const struct rgw_lock_event *ev)
{
	struct fsal_export *export = (struct fsal_export *)arg;
	struct rgw_fh_hk fh_hk = ev->fh_hk;
	struct gsh_buffdesc fh_desc = { .addr = &fh_hk,
					.len = sizeof(struct rgw_fh_hk) };
	fsal_status_t status;

	if (!export || !export->up_ops) {
		LogMajor(COMPONENT_FSAL_UP, "up/lock event: no export or up ops");
		return -ENOENT;
	}
	if (ev->event == RGW_LOCK_EVENT_GRANT ||
	    ev->event == RGW_LOCK_EVENT_AVAILABLE)
		return rgw_lock_granted(export, ev);
	if (ev->event != RGW_LOCK_EVENT_RECALL)
		return -ENOENT;
	LogDebug(COMPONENT_FSAL_UP,
		 "up/recall: client %" PRIu64 "'s delegation on fh_hk %" PRIu64
		 ":%" PRIu64,
		 ev->client_id, fh_hk.bucket, fh_hk.object);
	status = up_async_delegrecall(general_fridge, export->up_ops, &fh_desc,
				      NULL, NULL);
	if (FSAL_IS_ERROR(status)) {
		LogMajor(COMPONENT_FSAL_UP,
			 "up/recall: cannot queue the recall on fh_hk %" PRIu64
			 ":%" PRIu64 ":  %s",
			 fh_hk.bucket, fh_hk.object,
			 msg_fsal_err(status.major));
		return -ENOENT;
	}
	return 0;
}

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
