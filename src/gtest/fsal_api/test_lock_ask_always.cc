// SPDX-License-Identifier: LGPL-3.0-or-later
// -*- mode:C; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab
/*
 * fso_lock_ask_always:  an FSAL that shares its lock state with other
 * servers is asked for every lock, one the owner already holds in
 * ganesha's own lock list too.
 *
 * The entry is made stale directly:  the FSAL's lock released, and taken
 * by another owner, through the FSAL's own lock_op2, which ganesha's SAL
 * does not see, as when the client did so at another server.  Each case
 * runs with the capability as the FSAL sets it and with it cleared, so
 * the difference is the capability's.
 *
 * Run against an export of an RGW FSAL (ganesha-vstart.sh --gtest).
 */

#include <sys/types.h>
#include <chrono>
#include <string>
#include <thread>
#include <boost/program_options.hpp>

#include "gtest.hh"

extern "C" {
/* Manually forward this, as 9P is not C++ safe */
void admin_halt(void);
/* Ganesha headers */
#include "export_mgr.h"
#include "nfs_exports.h"
#include "sal_data.h"
#include "sal_functions.h"
#include "fsal.h"
#include "common_utils.h"
/* For MDCACHE bypass.  Use with care */
#include "../FSAL/Stackable_FSALs/FSAL_MDCACHE/mdcache_debug.h"
}

#define TEST_ROOT "lock-ask-always"	/* a bucket:  no underscore */
#define TEST_FILE "lock_ask_always_file"

namespace
{

char *ganesha_conf = nullptr;
char *lpath = nullptr;
int dlevel = -1;
uint16_t export_id = 77;

/* the FSAL's lock_op2, counted */
fsal_status_t (*real_lock_op2)(struct fsal_obj_handle *, struct state_t *,
			       void *, fsal_lock_op_t, fsal_lock_param_t *,
			       fsal_lock_param_t *) = nullptr;
int locks_asked = 0;

fsal_status_t counted_lock_op2(struct fsal_obj_handle *obj_hdl,
			       struct state_t *state, void *owner,
			       fsal_lock_op_t lock_op,
			       fsal_lock_param_t *request_lock,
			       fsal_lock_param_t *conflicting_lock)
{
	if (lock_op == FSAL_OP_LOCK || lock_op == FSAL_OP_LOCKB)
		++locks_asked;
	return real_lock_op2(obj_hdl, state, owner, lock_op, request_lock,
			     conflicting_lock);
}

/* an NLM lock owner of its own client host, and its lock state on a file,
 * as nlm_process_parameters() makes them */
struct NlmOwner {
	state_nsm_client_t *nsm = nullptr;
	state_nlm_client_t *nlm = nullptr;
	state_owner_t *owner = nullptr;
	state_t *state = nullptr;

	void make(const char *host, struct fsal_obj_handle *obj)
	{
		static char netid[] = "tcp";
		char oh[] = "owner";
		netobj handle = { sizeof(oh), oh };
		SVCXPRT xprt;
		struct sockaddr_in *in;

		memset(&xprt, 0, sizeof(xprt));
		xprt.xp_netid = netid;
		xprt.xp_type = XPRT_TCP;
		in = reinterpret_cast<struct sockaddr_in *>(&xprt.xp_local.ss);
		in->sin_family = AF_INET;
		in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		in = reinterpret_cast<struct sockaddr_in *>(&xprt.xp_remote.ss);
		in->sin_family = AF_INET;
		in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);

		nsm = get_nsm_client(CARE_NO_MONITOR, const_cast<char *>(host));
		ASSERT_NE(nsm, nullptr);
		nlm = get_nlm_client(CARE_NO_MONITOR, &xprt, nsm,
				     const_cast<char *>(host));
		ASSERT_NE(nlm, nullptr);
		owner = get_nlm_owner(CARE_NO_MONITOR, nlm, &handle, 1);
		ASSERT_NE(owner, nullptr);
		ASSERT_LE(get_nlm_state(STATE_TYPE_NLM_LOCK, obj, owner,
					CARE_NO_MONITOR, 0, &state),
			  0);
		ASSERT_NE(state, nullptr);
	}

	void drop()
	{
		if (state)
			dec_nlm_state_ref(state);
		if (owner)
			dec_state_owner_ref(owner);
		if (nlm)
			dec_nlm_client_ref(nlm);
		if (nsm)
			dec_nsm_client_ref(nsm);
	}
};

class LockAskAlwaysTest : public gtest::GaneshaFSALBaseTest {
    protected:
	virtual void SetUp()
	{
		fsal_status_t status;
		struct fsal_attrlist attrs_out;

		gtest::GaneshaFSALBaseTest::SetUp();

		FSAL_SET_MASK(attrs.valid_mask, ATTR_MODE);
		attrs.mode = 0666;
		fsal_prepare_attrs(&attrs_out, 0);
		status = fsal_create(test_root, TEST_FILE, REGULAR_FILE,
				     &attrs, NULL, &test_file, &attrs_out,
				     nullptr, nullptr);
		ASSERT_EQ(status.major, 0);
		fsal_release_attrs(&attrs_out);
		sub = mdcdb_get_sub_handle(test_file);
		ASSERT_NE(sub, nullptr);
		ops = const_cast<struct fsal_obj_ops *>(sub->obj_ops);
		real_lock_op2 = ops->lock_op2;
		ops->lock_op2 = counted_lock_op2;
		info = &op_ctx->fsal_export->sub_export->fsal->fs_info;
		saved_ask = info->lock_ask_always;

		mover.make("mover", test_file);
		other.make("other", test_file);
		memset(&range, 0, sizeof(range));
		range.lock_sle_type = FSAL_POSIX_LOCK;
		range.lock_type = FSAL_LOCK_W;
		range.lock_start = 60;
		range.lock_length = 10;
	}

	virtual void TearDown()
	{
		fsal_status_t status;

		info->lock_ask_always = saved_ask;
		(void)fsal_lock(other, FSAL_OP_UNLOCK);
		(void)state_unlock(test_file, mover.state, mover.owner, false,
				   0, &range);
		ops->lock_op2 = real_lock_op2;
		mover.drop();
		other.drop();
		status = fsal_remove(test_root, TEST_FILE, NULL, NULL);
		EXPECT_EQ(status.major, 0);
		test_file->obj_ops->put_ref(test_file);
		test_file = NULL;
		gtest::GaneshaFSALBaseTest::TearDown();
	}

	/* a lock request, as NLM's LOCK makes it */
	state_status_t lock(NlmOwner &who, bool reclaim = false)
	{
		fsal_lock_param_t l = range;
		state_status_t status;

		l.lock_reclaim = reclaim;
		STATELOCK_lock(test_file);
		status = state_lock(test_file, who.owner, who.state,
				    STATE_NON_BLOCKING, LOCK_NLM, NULL, &l,
				    NULL, NULL);
		STATELOCK_unlock(test_file);
		return status;
	}

	/* the FSAL's own lock op, past ganesha's lock list */
	fsal_errors_t fsal_lock(NlmOwner &who, fsal_lock_op_t op)
	{
		fsal_lock_param_t l = range;
		fsal_lock_param_t conflict;
		fsal_status_t status;

		memset(&conflict, 0, sizeof(conflict));
		gtws_subcall(status = real_lock_op2(sub, who.state, who.owner,
						    op, &l, &conflict));
		return status.major;
	}

	/* ganesha lists mover's lock;  the FSAL has the range as other's, or
	 * free */
	void make_stale(bool taken)
	{
		ASSERT_EQ(STATE_SUCCESS, lock(mover));
		ASSERT_EQ(1, granted_to(mover));
		ASSERT_EQ(ERR_FSAL_NO_ERROR, fsal_lock(mover, FSAL_OP_UNLOCK));
		if (taken)
			ASSERT_EQ(ERR_FSAL_NO_ERROR,
				  fsal_lock(other, FSAL_OP_LOCK));
		ASSERT_EQ(1, granted_to(mover)) << "still listed";
		locks_asked = 0;
	}

	int granted_to(NlmOwner &who)
	{
		struct glist_head *glist;
		int n = 0;

		STATELOCK_lock(test_file);
		glist_for_each(glist, &test_file->state_hdl->file.lock_list)
		{
			state_lock_entry_t *e = glist_entry(
				glist, state_lock_entry_t, sle_list);

			n += e->sle_owner == who.owner &&
			     e->sle_blocked == STATE_NON_BLOCKING;
		}
		STATELOCK_unlock(test_file);
		return n;
	}

	struct fsal_obj_handle *test_file = nullptr;
	struct fsal_obj_handle *sub = nullptr;
	struct fsal_obj_ops *ops = nullptr;
	struct fsal_staticfsinfo_t *info = nullptr;
	bool saved_ask = false;
	NlmOwner mover, other;
	fsal_lock_param_t range;
};

} /* namespace */

/* the FSAL sets it */
TEST_F(LockAskAlwaysTest, DECLARED)
{
	EXPECT_TRUE(op_ctx->fsal_export->exp_ops.fs_supports(
		op_ctx->fsal_export, fso_lock_ask_always));
}

/* released elsewhere, and another's since:  the conflict, from the FSAL */
TEST_F(LockAskAlwaysTest, TAKEN_SINCE)
{
	make_stale(true);
	EXPECT_EQ(STATE_LOCK_CONFLICT, lock(mover));
	EXPECT_EQ(1, locks_asked);
}

/* the same without the capability:  granted from the list, the FSAL not
 * asked, while the FSAL has the range as another's */
TEST_F(LockAskAlwaysTest, TAKEN_SINCE_NOT_ASKED)
{
	make_stale(true);
	info->lock_ask_always = false;
	EXPECT_EQ(STATE_SUCCESS, lock(mover));
	EXPECT_EQ(0, locks_asked);
	EXPECT_NE(ERR_FSAL_NO_ERROR, fsal_lock(mover, FSAL_OP_LOCK))
		<< "other's in the FSAL";
}

/* a reclaim of what was released elsewhere:  nothing to reclaim */
TEST_F(LockAskAlwaysTest, RECLAIM)
{
	make_stale(false);
	EXPECT_EQ(STATE_NO_GRACE, lock(mover, true));
	EXPECT_EQ(1, locks_asked);
}

TEST_F(LockAskAlwaysTest, RECLAIM_NOT_ASKED)
{
	make_stale(false);
	info->lock_ask_always = false;
	EXPECT_EQ(STATE_SUCCESS, lock(mover, true));
	EXPECT_EQ(0, locks_asked);
}

/* released elsewhere, and free:  granted by the FSAL, so no other owner
 * gets it */
TEST_F(LockAskAlwaysTest, FREE_SINCE)
{
	make_stale(false);
	EXPECT_EQ(STATE_SUCCESS, lock(mover));
	EXPECT_EQ(1, locks_asked);
	EXPECT_EQ(1, granted_to(mover)) << "one entry, not two";
	EXPECT_NE(ERR_FSAL_NO_ERROR, fsal_lock(other, FSAL_OP_LOCK));
}

/* held all along:  granted again, the FSAL asked */
TEST_F(LockAskAlwaysTest, HELD)
{
	ASSERT_EQ(STATE_SUCCESS, lock(mover));
	locks_asked = 0;
	EXPECT_EQ(STATE_SUCCESS, lock(mover));
	EXPECT_EQ(1, locks_asked);
	EXPECT_EQ(1, granted_to(mover)) << "one entry, not two";
}

int main(int argc, char *argv[])
{
	int code = 0;

	using namespace std;
	namespace po = boost::program_options;

	po::options_description opts("program options");
	po::variables_map vm;

	try {
		opts.add_options()("config", po::value<string>(),
				   "path to Ganesha conf file");
		opts.add_options()("logfile", po::value<string>(),
				   "log to the provided file path");
		opts.add_options()(
			"export", po::value<uint16_t>(),
			"id of export on which to operate (must exist)");
		opts.add_options()("debug", po::value<string>(),
				   "ganesha debug level");

		po::variables_map::iterator vm_iter;
		po::command_line_parser parser{ argc, argv };
		parser.options(opts).allow_unregistered();
		po::store(parser.run(), vm);
		po::notify(vm);

		// use config vars--leaves them on the stack
		vm_iter = vm.find("config");
		if (vm_iter != vm.end()) {
			ganesha_conf = (char *)vm_iter->second.as<std::string>()
					       .c_str();
		}
		vm_iter = vm.find("logfile");
		if (vm_iter != vm.end()) {
			lpath = (char *)vm_iter->second.as<std::string>()
					.c_str();
		}
		vm_iter = vm.find("debug");
		if (vm_iter != vm.end()) {
			dlevel = ReturnLevelAscii(
				(char *)vm_iter->second.as<std::string>()
					.c_str());
		}
		vm_iter = vm.find("export");
		if (vm_iter != vm.end()) {
			export_id = vm_iter->second.as<uint16_t>();
		}

		::testing::InitGoogleTest(&argc, argv);
		gtest::env = new gtest::Environment(ganesha_conf, lpath, dlevel,
						    nullptr, TEST_ROOT,
						    export_id);
		::testing::AddGlobalTestEnvironment(gtest::env);

		code = RUN_ALL_TESTS();
	}

	catch (po::error &e) {
		cout << "Error parsing opts " << e.what() << endl;
	}

	catch (...) {
		cout << "Unhandled exception in main()" << endl;
	}

	return code;
}
