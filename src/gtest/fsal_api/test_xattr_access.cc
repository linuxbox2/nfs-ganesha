// SPDX-License-Identifier: LGPL-3.0-or-later
// -*- mode:C; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab
/*
 * FSAL_RGW's xattr permission checks (FSIO design §4.6, A.8):  ganesha's
 * xattr ops make no access check and librgw has no caller credentials, so
 * the FSAL checks the export's metadata access, then the mode, before each
 * call.  A kernel client asks ACCESS first and refuses most of these
 * itself, so the checks are driven here, in process, with the caller's
 * credentials and the export's permissions set directly.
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

#define TEST_ROOT "xattr-access"	/* a bucket:  no underscore */
#define TEST_FILE "xattr_access_file"
#define OWNER 1001
#define OTHER 1002

namespace
{

char *ganesha_conf = nullptr;
char *lpath = nullptr;
int dlevel = -1;
uint16_t export_id = 77;

class XattrAccessTest : public gtest::GaneshaFSALBaseTest {
    protected:
	virtual void SetUp()
	{
		fsal_status_t status;
		struct fsal_attrlist attrs_out;

		gtest::GaneshaFSALBaseTest::SetUp();

		/* the file, owned by OWNER, with one xattr, set as root */
		FSAL_SET_MASK(attrs.valid_mask,
			      ATTR_MODE | ATTR_OWNER | ATTR_GROUP);
		attrs.mode = 0644;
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
		saved_perms = op_ctx->export_perms;
		ASSERT_EQ(ERR_FSAL_NO_ERROR, set("k", "v").major);
	}

	virtual void TearDown()
	{
		fsal_status_t status;

		op_ctx->creds = saved_creds;
		op_ctx->export_perms = saved_perms;
		status = fsal_remove(test_root, TEST_FILE, NULL, NULL);
		EXPECT_EQ(status.major, 0);
		test_file->obj_ops->put_ref(test_file);
		test_file = NULL;
		gtest::GaneshaFSALBaseTest::TearDown();
	}

	/* the caller:  uid and gid alike, no supplementary groups */
	void as(uid_t uid)
	{
		op_ctx->creds.caller_uid = uid;
		op_ctx->creds.caller_gid = uid;
		op_ctx->creds.caller_glen = 0;
		op_ctx->creds.caller_garray = nullptr;
	}

	/* the export's access, as Access_Type sets it */
	void access_type(uint32_t bits)
	{
		op_ctx->export_perms.options =
			(saved_perms.options & ~EXPORT_OPTION_ACCESS_MASK) |
			bits;
	}

	void chmod(uint32_t mode)
	{
		struct fsal_attrlist a;
		fsal_status_t status;

		memset(&a, 0, sizeof(a));
		FSAL_SET_MASK(a.valid_mask, ATTR_MODE);
		a.mode = mode;
		const auto c = op_ctx->creds;
		as(0);
		status = test_file->obj_ops->setattr2(test_file, false, NULL,
						      &a);
		op_ctx->creds = c;
		ASSERT_EQ(status.major, 0);
	}

	/* the FSAL's own ops, as mdcache passes them through */
	fsal_status_t set(const char *name, const char *value)
	{
		xattrkey4 k = { static_cast<u_int>(strlen(name)),
				const_cast<char *>(name) };
		xattrvalue4 v = { static_cast<u_int>(strlen(value)),
				  const_cast<char *>(value) };
		fsal_status_t status;

		gtws_subcall(status = sub->obj_ops->setxattrs(
				     sub, SETXATTR4_EITHER, &k, &v));
		return status;
	}

	fsal_status_t get(const char *name, std::string *out = nullptr)
	{
		xattrkey4 k = { static_cast<u_int>(strlen(name)),
				const_cast<char *>(name) };
		char buf[256];
		xattrvalue4 v = { sizeof(buf) - 1, buf };
		fsal_status_t status;

		gtws_subcall(status = sub->obj_ops->getxattrs(sub, &k, &v));
		if (out && !FSAL_IS_ERROR(status))
			out->assign(buf, v.utf8string_len);
		return status;
	}

	fsal_status_t remove(const char *name)
	{
		xattrkey4 k = { static_cast<u_int>(strlen(name)),
				const_cast<char *>(name) };
		fsal_status_t status;

		gtws_subcall(status = sub->obj_ops->removexattrs(sub, &k));
		return status;
	}

	fsal_status_t list()
	{
		nfs_cookie4 cookie = 0;
		bool_t eof = false;
		xattrlist4 names = { 0, nullptr };
		fsal_status_t status;

		gtws_subcall(status = sub->obj_ops->listxattrs(
				     sub, 4096, &cookie, &eof, &names));
		for (u_int i = 0; i < names.xl4_count; ++i)
			free_utf8string(&names.xl4_entries[i]);
		gsh_free(names.xl4_entries, MEM_COMP_PROTOCOL);
		return status;
	}

	struct fsal_obj_handle *test_file = nullptr;
	struct fsal_obj_handle *sub = nullptr;
	struct user_cred saved_creds;
	struct export_perms saved_perms;
};

} /* namespace */

/* the owner reads and writes its file's xattrs */
TEST_F(XattrAccessTest, OWNER_READS_AND_WRITES)
{
	std::string v;

	as(OWNER);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, set("k", "w").major);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, get("k", &v).major);
	EXPECT_EQ("w", v);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, list().major);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, remove("k").major);
}

/* mode 644:  another user reads, and neither sets nor removes */
TEST_F(XattrAccessTest, OTHER_WRITES_DENIED)
{
	std::string v;

	as(OTHER);
	EXPECT_EQ(ERR_FSAL_ACCESS, set("k", "w").major);
	EXPECT_EQ(ERR_FSAL_ACCESS, remove("k").major);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, get("k", &v).major);
	EXPECT_EQ("v", v) << "a denied set changed the value";
	EXPECT_EQ(ERR_FSAL_NO_ERROR, list().major);
}

/* mode 600:  another user neither gets nor lists */
TEST_F(XattrAccessTest, OTHER_READS_DENIED)
{
	chmod(0600);
	as(OTHER);
	EXPECT_EQ(ERR_FSAL_ACCESS, get("k").major);
	EXPECT_EQ(ERR_FSAL_ACCESS, list().major);
}

/* the export's superuser passes the mode */
TEST_F(XattrAccessTest, ROOT_BYPASSES_MODE)
{
	chmod(0600);
	as(0);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, set("k", "r").major);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, get("k").major);
}

/* an RO export:  no set or remove, for root too;  get and list pass */
TEST_F(XattrAccessTest, READ_ONLY_EXPORT)
{
	std::string v;

	access_type(EXPORT_OPTION_READ_ACCESS | EXPORT_OPTION_MD_READ_ACCESS);
	as(0);
	EXPECT_EQ(ERR_FSAL_ROFS, set("k", "w").major);
	EXPECT_EQ(ERR_FSAL_ROFS, remove("k").major);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, get("k", &v).major);
	EXPECT_EQ("v", v);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, list().major);
}

/* MDONLY:  metadata writes allowed with no data write access */
TEST_F(XattrAccessTest, METADATA_ONLY_EXPORT)
{
	access_type(EXPORT_OPTION_MD_ACCESS);
	as(OWNER);
	EXPECT_EQ(ERR_FSAL_NO_ERROR, set("k", "m").major);
}

/* no metadata read access:  get and list denied, for root too */
TEST_F(XattrAccessTest, NO_ACCESS_EXPORT)
{
	access_type(0);
	as(0);
	EXPECT_EQ(ERR_FSAL_ACCESS, get("k").major);
	EXPECT_EQ(ERR_FSAL_ACCESS, list().major);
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
