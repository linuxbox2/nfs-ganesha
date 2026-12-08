// SPDX-License-Identifier: LGPL-3.0-or-later
// -*- mode:C; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab
/*
 * MDCACHE's access restriction:  an FSAL declaring fso_access_restriction
 * may report, through access_restriction(), another owner, group and mode
 * that read and execute access to an object must also satisfy;  MDCACHE's
 * test_access() evaluates them with the mode evaluator it uses for the
 * object's own attributes and intersects the results (FSAL_RGW:  FSIO's
 * overwrite access check, design §4.6).  The sub-FSAL's op is replaced by
 * a stub for the test, so each case states the identity it reports.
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
#include "fsal.h"
#include "common_utils.h"
/* For MDCACHE bypass.  Use with care */
#include "../FSAL/Stackable_FSALs/FSAL_MDCACHE/mdcache_debug.h"
}

#define TEST_ROOT "access-restriction"	/* a bucket:  no underscore */
#define TEST_FILE "access_restriction_file"
#define OWNER 1001
#define OTHER 1002

namespace
{

char *ganesha_conf = nullptr;
char *lpath = nullptr;
int dlevel = -1;
uint16_t export_id = 77;

/* what the stub reports */
bool stub_applies = false;
struct fsal_attrlist stub_ids;

fsal_status_t stub_restriction(struct fsal_obj_handle *obj_hdl,
			       struct fsal_attrlist *ids_out, bool *applies)
{
	*applies = stub_applies;
	if (stub_applies) {
		ids_out->valid_mask = stub_ids.valid_mask;
		ids_out->owner = stub_ids.owner;
		ids_out->group = stub_ids.group;
		ids_out->mode = stub_ids.mode;
	}
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

class AccessRestrictionTest : public gtest::GaneshaFSALBaseTest {
    protected:
	virtual void SetUp()
	{
		fsal_status_t status;
		struct fsal_attrlist attrs_out;

		gtest::GaneshaFSALBaseTest::SetUp();

		FSAL_SET_MASK(attrs.valid_mask,
			      ATTR_MODE | ATTR_OWNER | ATTR_GROUP);
		attrs.mode = 0666;
		attrs.owner = OWNER;
		attrs.group = OWNER;
		fsal_prepare_attrs(&attrs_out, 0);
		status = fsal_create(test_root, TEST_FILE, REGULAR_FILE,
				     &attrs, NULL, &test_file, &attrs_out,
				     nullptr, nullptr);
		ASSERT_EQ(status.major, 0);
		fsal_release_attrs(&attrs_out);
		sub = mdcdb_get_sub_handle(test_file);
		ASSERT_NE(sub, nullptr);
		saved_creds = op_ctx->creds;
		/* the sub-FSAL's op, replaced for the test */
		ops = const_cast<struct fsal_obj_ops *>(sub->obj_ops);
		saved_op = ops->access_restriction;
		ops->access_restriction = stub_restriction;
		stub_applies = false;
		memset(&stub_ids, 0, sizeof(stub_ids));
	}

	virtual void TearDown()
	{
		fsal_status_t status;

		ops->access_restriction = saved_op;
		op_ctx->creds = saved_creds;
		status = fsal_remove(test_root, TEST_FILE, NULL, NULL);
		EXPECT_EQ(status.major, 0);
		test_file->obj_ops->put_ref(test_file);
		test_file = NULL;
		gtest::GaneshaFSALBaseTest::TearDown();
	}

	void as(uid_t uid)
	{
		op_ctx->creds.caller_uid = uid;
		op_ctx->creds.caller_gid = uid;
		op_ctx->creds.caller_glen = 0;
		op_ctx->creds.caller_garray = nullptr;
	}

	/* the identity the stub reports:  owner OWNER, group OWNER, `mode` */
	void restrict_to(uint32_t mode)
	{
		stub_applies = true;
		stub_ids.valid_mask = ATTR_OWNER | ATTR_GROUP | ATTR_MODE;
		stub_ids.owner = OWNER;
		stub_ids.group = OWNER;
		stub_ids.mode = mode;
	}

	/* OPEN's and READ's form:  no masks */
	fsal_errors_t check(fsal_accessflags_t access)
	{
		return test_file->obj_ops
			->test_access(test_file, access, NULL, NULL, false)
			.major;
	}

	struct fsal_obj_handle *test_file = nullptr;
	struct fsal_obj_handle *sub = nullptr;
	struct fsal_obj_ops *ops = nullptr;
	fsal_status_t (*saved_op)(struct fsal_obj_handle *,
				  struct fsal_attrlist *, bool *) = nullptr;
	struct user_cred saved_creds;
};

} /* namespace */

/* the FSAL declares it */
TEST_F(AccessRestrictionTest, DECLARED)
{
	struct fsal_export *sub_export = op_ctx->fsal_export->sub_export;

	ASSERT_NE(sub_export, nullptr);
	EXPECT_TRUE(sub_export->exp_ops.fs_supports(sub_export,
						    fso_access_restriction));
}

/* none reported:  the object's own mode decides (0666) */
TEST_F(AccessRestrictionTest, NONE)
{
	as(OTHER);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, check(static_cast<fsal_accessflags_t>(FSAL_R_OK)));
	EXPECT_EQ(ERR_FSAL_NO_ERROR, check(static_cast<fsal_accessflags_t>(FSAL_W_OK)));
}

/* an identity at 0600:  another user's read and execute denied, its
 * write still the object's own;  the owner's read allowed */
TEST_F(AccessRestrictionTest, NARROWS_READ)
{
	restrict_to(0600);
	as(OTHER);
	EXPECT_EQ(ERR_FSAL_ACCESS, check(static_cast<fsal_accessflags_t>(FSAL_R_OK)));
	EXPECT_EQ(ERR_FSAL_NO_ERROR, check(static_cast<fsal_accessflags_t>(FSAL_W_OK))) << "write bits are "
							 "the object's own";
	as(OWNER);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, check(static_cast<fsal_accessflags_t>(FSAL_R_OK)));
}

/* ACCESS's masks:  read moves from allowed to denied, write stays */
TEST_F(AccessRestrictionTest, ACCESS_MASKS)
{
	fsal_accessflags_t allowed = static_cast<fsal_accessflags_t>(0);
	fsal_accessflags_t denied = static_cast<fsal_accessflags_t>(0);
	fsal_status_t status;

	restrict_to(0600);
	as(OTHER);
	status = test_file->obj_ops->test_access(
		test_file,
		static_cast<fsal_accessflags_t>(FSAL_R_OK | FSAL_W_OK),
		&allowed, &denied, false);
	EXPECT_EQ(ERR_FSAL_ACCESS, status.major);
	EXPECT_FALSE(allowed & FSAL_R_OK);
	EXPECT_TRUE(denied & FSAL_R_OK);
	EXPECT_TRUE(allowed & FSAL_W_OK);
}

/* an identity wider than the object's own grants nothing more */
TEST_F(AccessRestrictionTest, NEVER_WIDENS)
{
	struct fsal_attrlist a;

	memset(&a, 0, sizeof(a));
	FSAL_SET_MASK(a.valid_mask, ATTR_MODE);
	a.mode = 0600;
	as(0);
	ASSERT_EQ(0, test_file->obj_ops->setattr2(test_file, false, NULL, &a)
			     .major);
	restrict_to(0644);
	as(OTHER);
	EXPECT_EQ(ERR_FSAL_ACCESS, check(static_cast<fsal_accessflags_t>(FSAL_R_OK)));
}

/* the export's superuser, as for the object's own mode */
TEST_F(AccessRestrictionTest, ROOT)
{
	restrict_to(0600);
	as(0);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, check(static_cast<fsal_accessflags_t>(FSAL_R_OK)));
}

/* an absent member is the object's own:  only the mode reported */
TEST_F(AccessRestrictionTest, ABSENT_MEMBERS)
{
	restrict_to(0600);
	stub_ids.valid_mask = ATTR_MODE;
	stub_ids.owner = 0;		/* not reported:  must not be used */
	as(OWNER);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, check(static_cast<fsal_accessflags_t>(FSAL_R_OK))) << "the object's "
							 "owner";
	as(OTHER);
	EXPECT_EQ(ERR_FSAL_ACCESS, check(static_cast<fsal_accessflags_t>(FSAL_R_OK)));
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
