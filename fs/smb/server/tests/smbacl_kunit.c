// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * KUnit tests for ksmbd security descriptor (DACL) handling.
 *
 * Copyright (C) 2026 Hang Nan <nanx95726@gmail.com>
 *
 * The tests pin the DACL declared-size boundary in smb_check_perm_dacl():
 *
 * - ksmbd_dacl_walk_must_stop_at_declared_size: a pure semantic harness
 *   that models the ACE walk.  Walking to the end of the enclosing
 *   security descriptor (the pre-fix behaviour) selects an ACE that
 *   sits beyond struct smb_acl::size; stopping at the declared DACL
 *   size (the fixed behaviour) rejects it.
 *
 * - ksmbd_smb_check_perm_dacl_boundary and
 *   ksmbd_smb_check_perm_dacl_maximal_boundary: drive the real
 *   smb_check_perm_dacl() with a descriptor stored through ksmbd's own
 *   NTACL xattr path on a tmpfs file, and assert that a post-boundary
 *   ACE is not selected for either a regular or maximal access check.
 *
 * - ksmbd_smb_check_perm_dacl_maximal_sid_prefix_test: an ACE whose SID
 *   only starts like the caller's SID, Everyone or Authenticated Users,
 *   or is a prefix of them, must not grant a maximal access request.
 *   An ACE for the NFS mode SID S-1-5-88-3-<mode> still does, but it
 *   does not grant an explicit request.
 */

#include <kunit/test.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/mm.h>
#include <linux/mount.h>
#include <linux/overflow.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>

#include "../mgmt/share_config.h"
#include "../secdesc.h"
#include "../smbacl.h"
#include "../smb_common.h"
#include "../vfs.h"

struct ksmbd_acl_walk_result {
	bool found;
	bool allowed;
	const struct smb_ace *selected;
};

static const struct smb_sid test_nonmatching_sid = {
	1, 5, {0, 0, 0, 0, 0, 5},
	{ cpu_to_le32(21), cpu_to_le32(1), cpu_to_le32(2),
	  cpu_to_le32(3), cpu_to_le32(9999) }
};

/*
 * S-1-22-1-0: the SID id_to_sid(0, SIDUNIX_USER) resolves to, i.e. what
 * smb_check_perm_dacl() looks for when called with uid == 0.
 */
static const struct smb_sid test_owner_sid = {
	1, 2, {0, 0, 0, 0, 0, 22},
	{ cpu_to_le32(1), cpu_to_le32(0) }
};

static const struct smb_sid test_group_sid = {
	1, 2, {0, 0, 0, 0, 0, 22},
	{ cpu_to_le32(2), cpu_to_le32(0) }
};

static const struct smb_sid test_authusers_sid = {
	1, 1, {0, 0, 0, 0, 0, 5}, { cpu_to_le32(11) }
};

static const struct smb_sid test_creator_owner = {
	1, 1, {0, 0, 0, 0, 0, 3}, { 0 }
};

static const struct smb_sid test_creator_group = {
	1, 1, {0, 0, 0, 0, 0, 3}, { cpu_to_le32(1) }
};

static int test_compare_sids(const struct smb_sid *a, const struct smb_sid *b)
{
	int i;

	if (a->revision != b->revision || a->num_subauth != b->num_subauth)
		return 1;
	for (i = 0; i < NUM_AUTHS; i++) {
		if (a->authority[i] != b->authority[i])
			return 1;
	}
	for (i = 0; i < a->num_subauth; i++) {
		if (a->sub_auth[i] != b->sub_auth[i])
			return 1;
	}
	return 0;
}

static u16 test_ace_size(const struct smb_sid *sid)
{
	return offsetof(struct smb_ace, sid) + CIFS_SID_BASE_SIZE +
	       sid->num_subauth * sizeof(__le32);
}

static u16 fill_test_ace(struct smb_ace *ace, const struct smb_sid *sid,
			 u32 access_req)
{
	u16 size = test_ace_size(sid);

	ace->type = ACCESS_ALLOWED_ACE_TYPE;
	ace->flags = 0;
	ace->size = cpu_to_le16(size);
	ace->access_req = cpu_to_le32(access_req);
	memcpy(&ace->sid, sid, size - offsetof(struct smb_ace, sid));
	return size;
}

static struct ksmbd_acl_walk_result test_walk_dacl(struct smb_acl *pdacl,
						    int walk_boundary,
						    const struct smb_sid *target,
						    u32 requested)
{
	struct ksmbd_acl_walk_result result = {};
	struct smb_ace *ace;
	int aces_size;
	int i;

	ace = (struct smb_ace *)((char *)pdacl + sizeof(struct smb_acl));
	aces_size = walk_boundary - sizeof(struct smb_acl);
	for (i = 0; i < le16_to_cpu(pdacl->num_aces); i++) {
		u16 ace_size;

		if (aces_size < offsetof(struct smb_ace, sid) + CIFS_SID_BASE_SIZE)
			break;
		ace_size = le16_to_cpu(ace->size);
		if (ace_size > aces_size ||
		    ace_size < offsetof(struct smb_ace, sid) + CIFS_SID_BASE_SIZE)
			break;
		aces_size -= ace_size;

		if (ace->sid.num_subauth > SID_MAX_SUB_AUTHORITIES ||
		    ace_size < offsetof(struct smb_ace, sid) + CIFS_SID_BASE_SIZE +
			       sizeof(__le32) * ace->sid.num_subauth)
			break;

		if (!test_compare_sids(target, &ace->sid)) {
			result.found = true;
			result.selected = ace;
			result.allowed = !(requested & ~le32_to_cpu(ace->access_req));
			return result;
		}

		ace = (struct smb_ace *)((char *)ace + ace_size);
	}

	return result;
}

static void ksmbd_dacl_walk_must_stop_at_declared_size(struct kunit *test)
{
	struct ksmbd_acl_walk_result declared, enclosing;
	struct smb_acl *acl;
	struct smb_ace *ace1, *fake;
	u16 ace1_size, fake_size;
	u16 pdacl_size;
	u16 acl_size;

	acl = kunit_kzalloc(test, 128, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, acl);

	acl->revision = cpu_to_le16(2);
	acl->num_aces = cpu_to_le16(2);

	ace1 = (struct smb_ace *)((char *)acl + sizeof(*acl));
	ace1_size = fill_test_ace(ace1, &test_nonmatching_sid, 0);
	fake = (struct smb_ace *)((char *)ace1 + ace1_size);
	fake_size = fill_test_ace(fake, &test_owner_sid, FILE_READ_DATA);

	pdacl_size = sizeof(*acl) + ace1_size;
	acl_size = pdacl_size + fake_size;
	acl->size = cpu_to_le16(pdacl_size);

	declared = test_walk_dacl(acl, pdacl_size, &test_owner_sid,
				  FILE_READ_DATA);
	enclosing = test_walk_dacl(acl, acl_size, &test_owner_sid,
				   FILE_READ_DATA);

	KUNIT_EXPECT_FALSE(test, declared.found);
	KUNIT_EXPECT_FALSE(test, declared.allowed);

	/* Demonstrates that the buggy acl_size boundary selects fake ACE #2. */
	KUNIT_EXPECT_TRUE(test, enclosing.found);
	KUNIT_EXPECT_TRUE(test, enclosing.allowed);
}

/*
 * Build an NTSD whose DACL declares one ACE (pdacl->size) but actually
 * contains two: the second ACE sits beyond the declared DACL boundary
 * yet inside the enclosing security descriptor.  The trailing ACE applies
 * to S-1-22-1-0, which smb_check_perm_dacl() looks for when uid is zero.
 */
static struct smb_ntsd *build_boundary_ntsd(struct kunit *test,
					    const struct smb_sid *first_sid,
					    u32 first_access,
					    u32 trailing_access,
					    int *ntsd_size)
{
	struct smb_ntsd *pntsd;
	struct smb_acl *pdacl;
	struct smb_ace *ace;
	u16 first_size = test_ace_size(first_sid);
	u16 trailing_size = test_ace_size(&test_owner_sid);

	*ntsd_size = sizeof(struct smb_ntsd) + sizeof(struct smb_acl) +
		     first_size + trailing_size;
	pntsd = kunit_kzalloc(test, *ntsd_size, GFP_KERNEL);
	if (!pntsd)
		return NULL;

	pntsd->revision = cpu_to_le16(SD_REVISION);
	pntsd->type = cpu_to_le16(DACL_PRESENT);
	pntsd->dacloffset = cpu_to_le32(sizeof(struct smb_ntsd));

	pdacl = (struct smb_acl *)((char *)pntsd + sizeof(struct smb_ntsd));
	pdacl->revision = cpu_to_le16(2);
	pdacl->num_aces = cpu_to_le16(2);
	pdacl->size = cpu_to_le16(sizeof(struct smb_acl) + first_size);

	ace = (struct smb_ace *)((char *)pdacl + sizeof(struct smb_acl));
	fill_test_ace(ace, first_sid, first_access);

	ace = (struct smb_ace *)((char *)ace + first_size);
	fill_test_ace(ace, &test_owner_sid, trailing_access);

	return pntsd;
}

static void ksmbd_smb_check_perm_dacl_boundary_test(struct kunit *test)
{
	struct file *file;
	struct smb_ntsd *pntsd;
	__le32 daccess = cpu_to_le32(FILE_READ_DATA);
	int ntsd_size, rc;

	pntsd = build_boundary_ntsd(test, &test_nonmatching_sid, 0,
				     FILE_READ_DATA, &ntsd_size);
	KUNIT_ASSERT_NOT_NULL(test, pntsd);

	file = shmem_file_setup("ksmbd-kunit-dacl", 0,
				mk_vma_flags(VMA_NORESERVE_BIT));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);

	rc = ksmbd_vfs_set_sd_xattr(NULL, mnt_idmap(file->f_path.mnt),
				    &file->f_path, pntsd, ntsd_size);
	KUNIT_EXPECT_EQ(test, 0, rc);
	if (rc)
		goto out;

	rc = smb_check_perm_dacl(NULL, &file->f_path, &daccess,
				 cpu_to_le32(FILE_READ_DATA), 0, true, false);

	/*
	 * The post-boundary ACE (ACE #2, beyond pdacl->size) grants
	 * FILE_READ_DATA to the caller's SID, but it must not be
	 * selected: the walk stops at the declared DACL size and access
	 * is denied.  Before the fix the walk used the enclosing
	 * descriptor length, selected ACE #2 and returned 0.
	 */
	KUNIT_EXPECT_EQ(test, -EACCES, rc);
out:
	fput(file);
}

static void
ksmbd_smb_check_perm_dacl_maximal_boundary_test(struct kunit *test)
{
	struct file *file;
	struct smb_ntsd *pntsd;
	__le32 daccess = FILE_MAXIMAL_ACCESS_LE;
	int ntsd_size, rc;

	/*
	 * The in-boundary ACE grants read access.  The trailing ACE grants
	 * write access, which must not be included in the maximal access mask.
	 */
	pntsd = build_boundary_ntsd(test, &test_owner_sid, FILE_READ_DATA,
				     FILE_WRITE_DATA, &ntsd_size);
	KUNIT_ASSERT_NOT_NULL(test, pntsd);

	file = shmem_file_setup("ksmbd-kunit-dacl-maximal", 0,
				mk_vma_flags(VMA_NORESERVE_BIT));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);

	rc = ksmbd_vfs_set_sd_xattr(NULL, mnt_idmap(file->f_path.mnt),
				    &file->f_path, pntsd, ntsd_size);
	KUNIT_EXPECT_EQ(test, 0, rc);
	if (rc)
		goto out;

	rc = smb_check_perm_dacl(NULL, &file->f_path, &daccess,
				 FILE_MAXIMAL_ACCESS_LE, 0, true, false);

	/*
	 * The DACL counts two ACEs and holds one, so the stored descriptor
	 * is malformed and every request against it is denied.
	 */
	KUNIT_EXPECT_EQ(test, -EACCES, rc);
out:
	fput(file);
}

/*
 * The same descriptor with a DACL that counts its one ACE is well formed.
 * The trailing ACE is outside the DACL, so maximal access has the read
 * access of the first ACE and not the write access of the trailing one.
 */
static void ksmbd_smb_check_perm_dacl_maximal_test(struct kunit *test)
{
	struct file *file;
	struct smb_ntsd *pntsd;
	struct smb_acl *pdacl;
	__le32 daccess = FILE_MAXIMAL_ACCESS_LE;
	int ntsd_size, rc;

	pntsd = build_boundary_ntsd(test, &test_owner_sid, FILE_READ_DATA,
				    FILE_WRITE_DATA, &ntsd_size);
	KUNIT_ASSERT_NOT_NULL(test, pntsd);
	pdacl = (struct smb_acl *)((char *)pntsd + sizeof(struct smb_ntsd));
	pdacl->num_aces = cpu_to_le16(1);

	file = shmem_file_setup("ksmbd-kunit-dacl-valid", 0,
				mk_vma_flags(VMA_NORESERVE_BIT));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);

	rc = ksmbd_vfs_set_sd_xattr(NULL, mnt_idmap(file->f_path.mnt),
				    &file->f_path, pntsd, ntsd_size);
	KUNIT_EXPECT_EQ(test, 0, rc);
	if (rc)
		goto out;

	rc = smb_check_perm_dacl(NULL, &file->f_path, &daccess,
				 FILE_MAXIMAL_ACCESS_LE, 0, true, false);
	KUNIT_EXPECT_EQ(test, 0, rc);
	if (rc)
		goto out;

	KUNIT_EXPECT_TRUE(test, le32_to_cpu(daccess) & FILE_READ_DATA);
	KUNIT_EXPECT_FALSE(test, le32_to_cpu(daccess) & FILE_WRITE_DATA);
out:
	fput(file);
}

/*
 * Storing a descriptor must leave the caller's buffer unchanged.
 * Check both a successful store and rejection of a short length.
 */
static void ksmbd_vfs_set_sd_xattr_keeps_caller_sd_test(struct kunit *test)
{
	struct file *file;
	struct smb_ntsd *pntsd, *orig;
	int ntsd_size, rc;

	pntsd = build_boundary_ntsd(test, &test_owner_sid, FILE_READ_DATA,
				    FILE_WRITE_DATA, &ntsd_size);
	KUNIT_ASSERT_NOT_NULL(test, pntsd);
	orig = kunit_kmalloc(test, ntsd_size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, orig);
	memcpy(orig, pntsd, ntsd_size);

	file = shmem_file_setup("ksmbd-kunit-sd-copy", 0,
				mk_vma_flags(VMA_NORESERVE_BIT));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);

	rc = ksmbd_vfs_set_sd_xattr(NULL, mnt_idmap(file->f_path.mnt),
				    &file->f_path, pntsd, ntsd_size);
	KUNIT_EXPECT_EQ(test, 0, rc);
	KUNIT_EXPECT_MEMEQ(test, pntsd, orig, ntsd_size);

	rc = ksmbd_vfs_set_sd_xattr(NULL, mnt_idmap(file->f_path.mnt),
				    &file->f_path, pntsd,
				    sizeof(struct smb_ntsd) - 1);
	KUNIT_EXPECT_EQ(test, -EINVAL, rc);
	KUNIT_EXPECT_MEMEQ(test, pntsd, orig, ntsd_size);

	fput(file);
}

/* S-1-1-0 */
static const struct smb_sid test_everyone_sid = {
	1, 1, {0, 0, 0, 0, 0, 1}, { cpu_to_le32(0) }
};

/* S-1-5-88-3-420, the NFS mode ACE for mode 0644 */
static const struct smb_sid test_nfs_mode_sid = {
	1, 3, {0, 0, 0, 0, 0, 5},
	{ cpu_to_le32(88), cpu_to_le32(3), cpu_to_le32(0644) }
};

/* SIDs that match test_owner_sid, Everyone or S-1-5-11 only by prefix */
static const struct smb_sid test_prefix_sids[] = {
	/* S-1-1-0-123 */
	{ 1, 2, {0, 0, 0, 0, 0, 1}, { cpu_to_le32(0), cpu_to_le32(123) } },
	/* S-1-5-11-1 */
	{ 1, 2, {0, 0, 0, 0, 0, 5}, { cpu_to_le32(11), cpu_to_le32(1) } },
	/* S-1-22-1 */
	{ 1, 1, {0, 0, 0, 0, 0, 22}, { cpu_to_le32(1) } },
	/* S-1-22-1-0-1 */
	{ 1, 3, {0, 0, 0, 0, 0, 22},
	  { cpu_to_le32(1), cpu_to_le32(0), cpu_to_le32(1) } },
};

/* An NTSD whose DACL has one ACE that allows @access to @sid */
static struct smb_ntsd *build_one_ace_ntsd(struct kunit *test,
					   const struct smb_sid *sid,
					   u32 access, int *ntsd_size)
{
	struct smb_ntsd *pntsd;
	struct smb_acl *pdacl;
	u16 ace_size = test_ace_size(sid);

	*ntsd_size = sizeof(struct smb_ntsd) + sizeof(struct smb_acl) +
		     ace_size;
	pntsd = kunit_kzalloc(test, *ntsd_size, GFP_KERNEL);
	if (!pntsd)
		return NULL;

	pntsd->revision = cpu_to_le16(SD_REVISION);
	pntsd->type = cpu_to_le16(DACL_PRESENT);
	pntsd->dacloffset = cpu_to_le32(sizeof(struct smb_ntsd));

	pdacl = (struct smb_acl *)((char *)pntsd + sizeof(struct smb_ntsd));
	pdacl->revision = cpu_to_le16(2);
	pdacl->num_aces = cpu_to_le16(1);
	pdacl->size = cpu_to_le16(sizeof(struct smb_acl) + ace_size);
	fill_test_ace((struct smb_ace *)((char *)pdacl + sizeof(struct smb_acl)),
		      sid, access);
	return pntsd;
}

/* Store a one-ACE DACL for @sid and check @request as uid 0 */
static int test_check_access(struct kunit *test, const struct smb_sid *sid,
			     __le32 request, __le32 *daccess)
{
	struct file *file;
	struct smb_ntsd *pntsd;
	int ntsd_size, rc;

	pntsd = build_one_ace_ntsd(test, sid, FILE_READ_DATA | FILE_WRITE_DATA,
				   &ntsd_size);
	KUNIT_ASSERT_NOT_NULL(test, pntsd);

	file = shmem_file_setup("ksmbd-kunit-dacl-prefix", 0,
				mk_vma_flags(VMA_NORESERVE_BIT));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);

	rc = ksmbd_vfs_set_sd_xattr(NULL, mnt_idmap(file->f_path.mnt),
				    &file->f_path, pntsd, ntsd_size);
	KUNIT_EXPECT_EQ(test, 0, rc);
	if (!rc) {
		*daccess = request;
		rc = smb_check_perm_dacl(NULL, &file->f_path, daccess,
					 request, 0, true, false);
	}
	fput(file);
	return rc;
}

static int test_maximal_access(struct kunit *test, const struct smb_sid *sid,
			       __le32 *daccess)
{
	return test_check_access(test, sid, FILE_MAXIMAL_ACCESS_LE, daccess);
}

static int test_explicit_read(struct kunit *test, const struct smb_sid *sid)
{
	__le32 daccess;

	return test_check_access(test, sid, FILE_READ_DATA_LE, &daccess);
}

static void
ksmbd_smb_check_perm_dacl_maximal_sid_prefix_test(struct kunit *test)
{
	__le32 daccess = 0;
	int i, rc;

	for (i = 0; i < ARRAY_SIZE(test_prefix_sids); i++) {
		rc = test_maximal_access(test, &test_prefix_sids[i], &daccess);
		/* The ACE is not for the caller, so it grants nothing */
		KUNIT_EXPECT_FALSE_MSG(test, !rc && le32_to_cpu(daccess) &
				       (FILE_READ_DATA | FILE_WRITE_DATA),
				       "SID %d: granted 0x%x", i,
				       le32_to_cpu(daccess));
	}

	/* ACEs for the caller's SID and Everyone still grant their rights */
	rc = test_maximal_access(test, &test_owner_sid, &daccess);
	KUNIT_EXPECT_EQ(test, 0, rc);
	KUNIT_EXPECT_TRUE(test, le32_to_cpu(daccess) & FILE_READ_DATA);

	rc = test_maximal_access(test, &test_everyone_sid, &daccess);
	KUNIT_EXPECT_EQ(test, 0, rc);
	KUNIT_EXPECT_TRUE(test, le32_to_cpu(daccess) & FILE_READ_DATA);

	/* The NFS mode ACE carries the mode in its SID and still applies */
	rc = test_maximal_access(test, &test_nfs_mode_sid, &daccess);
	KUNIT_EXPECT_EQ(test, 0, rc);
	KUNIT_EXPECT_TRUE(test, le32_to_cpu(daccess) & FILE_READ_DATA);

	/* An explicit request does not count it */
	KUNIT_EXPECT_EQ(test, -EACCES,
			test_explicit_read(test, &test_nfs_mode_sid));
}

static int test_parse_dacl(const struct ksmbd_sd *sd, struct smb_fattr *fattr)
{
	struct ksmbd_sd *parsed __free(kvfree) = NULL;
	u8 *buf __free(kvfree) = NULL;
	size_t len;
	int rc;

	rc = ksmbd_sd_encode(sd, &buf, &len);
	if (rc)
		return rc;
	return parse_sec_desc(&nop_mnt_idmap, (struct smb_ntsd *)buf, len,
			      fattr, &parsed, false);
}

static void ksmbd_dacl_to_mode_test(struct kunit *test)
{
	static const struct {
		umode_t type;
		u32 first;
		u32 second;
		umode_t mode;
		bool allow_first;
	} cases[] = {
		{ S_IFDIR, DELETE, 0, 0640 },
		{ S_IFREG, DELETE, FILE_READ_DATA, 0644 },
		{ S_IFREG, GENERIC_ALL, GENERIC_READ, 0000 },
		{ S_IFREG, FILE_WRITE_DATA, GENERIC_ALL, 0555 },
		{ S_IFREG, GENERIC_EXECUTE, GENERIC_READ, 0644 },
		{ S_IFREG, FILE_READ_ATTRIBUTES, FILE_READ_DATA, 0200, true },
		{ S_IFREG, FILE_READ_DATA, GENERIC_ALL, 0444, true },
		{ S_IFDIR, FILE_WRITE_DATA, FILE_EXECUTE, 0551 },
		{ S_IFDIR, FILE_EXECUTE, GENERIC_WRITE, 0662 },
		{ S_IFDIR, DELETE, GENERIC_WRITE, 0773 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
		struct smb_fattr fattr = { .cf_mode = cases[i].type | 0641 };

		sd->dacl = KSMBD_ACL_PRESENT;
		sd->aces[0].sid = &test_everyone_sid;
		sd->aces[0].type = ACCESS_DENIED_ACE_TYPE;
		sd->aces[0].mask = cases[i].first;
		sd->aces[1].sid = &test_everyone_sid;
		sd->aces[1].type = ACCESS_ALLOWED_ACE_TYPE;
		sd->aces[1].mask = cases[i].second;
		if (cases[i].allow_first)
			swap(sd->aces[0].type, sd->aces[1].type);
		if (!cases[i].second)
			sd->num_aces = 1;

		KUNIT_EXPECT_EQ(test, test_parse_dacl(sd, &fattr), 0);
		KUNIT_EXPECT_EQ_MSG(test, fattr.cf_mode, cases[i].type | cases[i].mode,
				    "case %d", i);
		posix_acl_release(fattr.cf_acls);
		posix_acl_release(fattr.cf_dacls);
	}
}

static void ksmbd_dacl_inheritance_test(struct kunit *test)
{
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct smb_fattr fattr = { .cf_mode = S_IFDIR | 0770 };

	if (!IS_ENABLED(CONFIG_FS_POSIX_ACL))
		kunit_skip(test, "POSIX ACLs disabled");

	sd->dacl = KSMBD_ACL_PRESENT;
	sd->group = &test_group_sid;
	sd->aces[0].sid = sd->group;
	sd->aces[0].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[0].mask = FILE_READ_DATA;
	sd->aces[0].flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE | INHERIT_ONLY_ACE;
	sd->aces[1].sid = sd->group;
	sd->aces[1].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[1].mask = FILE_EXECUTE;

	KUNIT_EXPECT_EQ(test, test_parse_dacl(sd, &fattr), 0);
	KUNIT_EXPECT_NOT_NULL(test, fattr.cf_acls);
	KUNIT_EXPECT_NOT_NULL(test, fattr.cf_dacls);
	if (fattr.cf_acls)
		KUNIT_EXPECT_EQ(test, fattr.cf_acls->a_entries[1].e_perm, ACL_EXECUTE);
	if (fattr.cf_dacls) {
		KUNIT_EXPECT_EQ(test, fattr.cf_dacls->a_entries[1].e_tag, ACL_GROUP_OBJ);
		KUNIT_EXPECT_EQ(test, fattr.cf_dacls->a_entries[1].e_perm, 0);
		KUNIT_EXPECT_EQ(test, fattr.cf_dacls->a_entries[2].e_tag, ACL_GROUP);
		KUNIT_EXPECT_EQ(test, fattr.cf_dacls->a_entries[2].e_perm, ACL_READ);
	}
	posix_acl_release(fattr.cf_acls);
	posix_acl_release(fattr.cf_dacls);
}

static void ksmbd_dacl_parent_ids_test(struct kunit *test)
{
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 3);
	struct smb_fattr fattr = {
		.cf_uid = INVALID_UID,
		.cf_gid = INVALID_GID,
		.cf_inode_uid = GLOBAL_ROOT_UID,
		.cf_inode_gid = KGIDT_INIT(1001),
		.cf_mode = S_IFDIR | 0755,
	};
	struct smb_sid group = test_group_sid;
	struct posix_acl *acl;
	unsigned int i;

	if (!IS_ENABLED(CONFIG_FS_POSIX_ACL))
		kunit_skip(test, "POSIX ACLs disabled");

	group.sub_auth[1] = cpu_to_le32(1001);
	sd->dacl = KSMBD_ACL_PRESENT;
	sd->aces[0].sid = &test_owner_sid;
	sd->aces[0].type = ACCESS_DENIED_ACE_TYPE;
	sd->aces[1].sid = &group;
	sd->aces[1].type = ACCESS_DENIED_ACE_TYPE;
	sd->aces[2].sid = &test_everyone_sid;
	sd->aces[2].type = ACCESS_ALLOWED_ACE_TYPE;
	for (i = 0; i < sd->num_aces; i++) {
		sd->aces[i].mask = FILE_READ_DATA;
		sd->aces[i].flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE |
				    INHERIT_ONLY_ACE;
	}

	KUNIT_EXPECT_EQ(test, test_parse_dacl(sd, &fattr), 0);
	KUNIT_EXPECT_NULL(test, fattr.cf_acls);
	posix_acl_release(fattr.cf_acls);
	acl = fattr.cf_dacls;
	KUNIT_ASSERT_NOT_NULL(test, acl);
	KUNIT_EXPECT_EQ(test, acl->a_count, 6);
	if (acl->a_count == 6) {
		KUNIT_EXPECT_EQ(test, acl->a_entries[0].e_tag, ACL_USER_OBJ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[0].e_perm, ACL_READ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_tag, ACL_USER);
		KUNIT_EXPECT_TRUE(test, uid_eq(acl->a_entries[1].e_uid, fattr.cf_inode_uid));
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_perm, 0);
		KUNIT_EXPECT_EQ(test, acl->a_entries[2].e_tag, ACL_GROUP_OBJ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[2].e_perm, 0);
		KUNIT_EXPECT_EQ(test, acl->a_entries[3].e_tag, ACL_GROUP);
		KUNIT_EXPECT_TRUE(test, gid_eq(acl->a_entries[3].e_gid, fattr.cf_inode_gid));
		KUNIT_EXPECT_EQ(test, acl->a_entries[3].e_perm, 0);
		KUNIT_EXPECT_EQ(test, acl->a_entries[5].e_perm, ACL_READ);
	}
	posix_acl_release(acl);
}

static void ksmbd_dacl_everyone_default_test(struct kunit *test)
{
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct smb_fattr fattr = { .cf_mode = S_IFDIR | 0770 };
	struct posix_acl *acl;

	if (!IS_ENABLED(CONFIG_FS_POSIX_ACL))
		kunit_skip(test, "POSIX ACLs disabled");

	sd->dacl = KSMBD_ACL_PRESENT;
	sd->group = &test_group_sid;
	sd->aces[0].sid = sd->group;
	sd->aces[0].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[0].mask = FILE_EXECUTE;
	sd->aces[1].sid = &test_everyone_sid;
	sd->aces[1].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[1].mask = FILE_READ_DATA;
	sd->aces[1].flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE | INHERIT_ONLY_ACE;

	KUNIT_EXPECT_EQ(test, test_parse_dacl(sd, &fattr), 0);
	posix_acl_release(fattr.cf_acls);
	acl = fattr.cf_dacls;
	KUNIT_ASSERT_NOT_NULL(test, acl);
	KUNIT_EXPECT_EQ(test, acl->a_count, 3);
	if (acl->a_count == 3) {
		KUNIT_EXPECT_EQ(test, acl->a_entries[0].e_tag, ACL_USER_OBJ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_tag, ACL_GROUP_OBJ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[2].e_tag, ACL_OTHER);
		KUNIT_EXPECT_EQ(test, acl->a_entries[0].e_perm, ACL_READ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_perm, ACL_READ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[2].e_perm, ACL_READ);
	}
	posix_acl_release(acl);

	sd->aces[1].flags = 0;
	fattr = (struct smb_fattr){ .cf_mode = S_IFDIR | 0770 };
	KUNIT_EXPECT_EQ(test, test_parse_dacl(sd, &fattr), 0);
	KUNIT_EXPECT_NULL(test, fattr.cf_dacls);
	posix_acl_release(fattr.cf_acls);
	posix_acl_release(fattr.cf_dacls);
}

static void ksmbd_dacl_creator_test(struct kunit *test)
{
	static const struct {
		const struct smb_sid *first, *second;
		u32 first_mask, second_mask;
		umode_t mode;
		bool deny_first;
	} cases[] = {
		{ &test_creator_owner, &test_everyone_sid,
		  FILE_READ_DATA | FILE_WRITE_DATA, FILE_READ_DATA, 0644 },
		{ &test_creator_group, &test_everyone_sid,
		  FILE_READ_DATA | FILE_WRITE_DATA, FILE_READ_DATA, 0464 },
		{ &test_creator_owner, &test_creator_group,
		  FILE_READ_DATA | FILE_WRITE_DATA, FILE_READ_DATA, 0640 },
		{ &test_creator_owner, &test_everyone_sid,
		  FILE_WRITE_DATA, FILE_READ_DATA | FILE_WRITE_DATA, 0466, true },
		{ &test_everyone_sid, &test_creator_group,
		  FILE_WRITE_DATA, FILE_READ_DATA | FILE_WRITE_DATA, 0040, true },
	};
	int i;

	if (!IS_ENABLED(CONFIG_FS_POSIX_ACL)) {
		kunit_skip(test, "POSIX ACLs disabled");
		return;
	}

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
		struct smb_fattr fattr = { .cf_mode = S_IFDIR | 0750 };
		umode_t mode = S_IFREG | 0666;
		int rc;

		sd->dacl = KSMBD_ACL_PRESENT;
		sd->aces[0].sid = cases[i].first;
		if (cases[i].deny_first)
			sd->aces[0].type = ACCESS_DENIED_ACE_TYPE;
		else
			sd->aces[0].type = ACCESS_ALLOWED_ACE_TYPE;
		sd->aces[0].mask = cases[i].first_mask;
		sd->aces[0].flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE |
				    INHERIT_ONLY_ACE;
		sd->aces[1].sid = cases[i].second;
		sd->aces[1].type = ACCESS_ALLOWED_ACE_TYPE;
		sd->aces[1].mask = cases[i].second_mask;
		sd->aces[1].flags = sd->aces[0].flags;

		KUNIT_EXPECT_EQ(test, test_parse_dacl(sd, &fattr), 0);
		KUNIT_EXPECT_EQ(test, fattr.cf_mode, S_IFDIR | 0750);
		KUNIT_EXPECT_NULL(test, fattr.cf_acls);
		posix_acl_release(fattr.cf_acls);
		KUNIT_EXPECT_NOT_NULL_MSG(test, fattr.cf_dacls, "case %d", i);
		if (!fattr.cf_dacls)
			continue;
		KUNIT_EXPECT_EQ(test, fattr.cf_dacls->a_count, 3);
		rc = __posix_acl_create(&fattr.cf_dacls, GFP_KERNEL, &mode);
		KUNIT_EXPECT_EQ(test, rc, 0);
		KUNIT_EXPECT_EQ_MSG(test, mode, S_IFREG | cases[i].mode, "case %d", i);
		posix_acl_release(fattr.cf_dacls);
	}
}

static void ksmbd_dacl_creator_named_group_test(struct kunit *test)
{
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct smb_fattr fattr = { .cf_mode = S_IFDIR | 0770 };
	struct posix_acl *acl;

	if (!IS_ENABLED(CONFIG_FS_POSIX_ACL))
		kunit_skip(test, "POSIX ACLs disabled");

	sd->dacl = KSMBD_ACL_PRESENT;
	sd->group = &test_group_sid;
	sd->aces[0].sid = sd->group;
	sd->aces[0].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[0].mask = FILE_READ_DATA;
	sd->aces[0].flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE | INHERIT_ONLY_ACE;
	sd->aces[1].sid = &test_creator_group;
	sd->aces[1].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[1].mask = FILE_EXECUTE;
	sd->aces[1].flags = sd->aces[0].flags;

	KUNIT_EXPECT_EQ(test, test_parse_dacl(sd, &fattr), 0);
	posix_acl_release(fattr.cf_acls);
	acl = fattr.cf_dacls;
	KUNIT_ASSERT_NOT_NULL(test, acl);
	KUNIT_EXPECT_EQ(test, acl->a_count, 5);
	if (acl->a_count == 5) {
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_tag, ACL_GROUP_OBJ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_perm, ACL_EXECUTE);
		KUNIT_EXPECT_EQ(test, acl->a_entries[2].e_tag, ACL_GROUP);
		KUNIT_EXPECT_EQ(test, acl->a_entries[2].e_perm, ACL_READ);
	}
	posix_acl_release(acl);
}

static void ksmbd_dacl_root_sid_test(struct kunit *test)
{
	struct smb_sid dom = test_nonmatching_sid;
	struct smb_sid root = test_nonmatching_sid;
	struct smb_sid other;

	dom.num_subauth--;
	root.sub_auth[dom.num_subauth] = 0;
	other = root;
	other.sub_auth[1] = cpu_to_le32(42);

	KUNIT_EXPECT_TRUE(test, ksmbd_acl_sid_equal(&root, &test_owner_sid, &dom));
	KUNIT_EXPECT_TRUE(test, ksmbd_acl_sid_equal(&test_owner_sid, &root, &dom));
	KUNIT_EXPECT_FALSE(test, ksmbd_acl_sid_equal(&other, &test_owner_sid, &dom));
	KUNIT_EXPECT_FALSE(test, ksmbd_acl_sid_equal(&root, &test_group_sid, &dom));
	KUNIT_EXPECT_FALSE(test, ksmbd_acl_sid_equal(&root, &test_nonmatching_sid, &dom));
}

static void ksmbd_dacl_named_root_test(struct kunit *test)
{
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 3);
	struct smb_fattr fattr = {
		.cf_uid = INVALID_UID,
		.cf_inode_uid = KUIDT_INIT(1000),
		.cf_mode = S_IFREG | 0670,
	};
	struct posix_acl *acl;

	if (!IS_ENABLED(CONFIG_FS_POSIX_ACL))
		kunit_skip(test, "POSIX ACLs disabled");

	sd->dacl = KSMBD_ACL_PRESENT;
	sd->aces[0].sid = &test_owner_sid;
	sd->aces[0].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[0].mask = FILE_READ_DATA;
	sd->aces[1].sid = &test_everyone_sid;
	sd->aces[1].type = ACCESS_DENIED_ACE_TYPE;
	sd->aces[1].mask = FILE_READ_DATA | FILE_WRITE_DATA;
	sd->aces[2].sid = &test_owner_sid;
	sd->aces[2].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[2].mask = FILE_WRITE_DATA | FILE_EXECUTE;

	KUNIT_EXPECT_EQ(test, test_parse_dacl(sd, &fattr), 0);
	KUNIT_EXPECT_FALSE(test, uid_valid(fattr.cf_uid));
	acl = fattr.cf_acls;
	KUNIT_ASSERT_NOT_NULL(test, acl);
	KUNIT_EXPECT_EQ(test, acl->a_count, 5);
	if (acl->a_count == 5) {
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_tag, ACL_USER);
		KUNIT_EXPECT_TRUE(test, uid_eq(acl->a_entries[1].e_uid, GLOBAL_ROOT_UID));
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_perm, ACL_READ | ACL_EXECUTE);
	}
	posix_acl_release(acl);
}

static void ksmbd_dacl_implicit_owner_test(struct kunit *test)
{
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct smb_fattr fattr = {
		.cf_uid = INVALID_UID,
		.cf_inode_uid = GLOBAL_ROOT_UID,
		.cf_mode = S_IFREG | 0400,
	};

	sd->dacl = KSMBD_ACL_PRESENT;
	sd->aces[0].sid = &test_owner_sid;
	sd->aces[0].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[0].mask = FILE_READ_DATA;
	sd->aces[1].sid = &test_everyone_sid;
	sd->aces[1].type = ACCESS_DENIED_ACE_TYPE;
	sd->aces[1].mask = FILE_READ_DATA;
	sd->aces[1].flags = INHERITED_ACE;

	KUNIT_EXPECT_EQ(test, test_parse_dacl(sd, &fattr), 0);
	KUNIT_EXPECT_FALSE(test, uid_valid(fattr.cf_uid));
	KUNIT_EXPECT_EQ(test, fattr.cf_mode, S_IFREG | 0400);
	posix_acl_release(fattr.cf_acls);
}

static void ksmbd_dacl_implicit_group_test(struct kunit *test)
{
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct smb_sid group = test_group_sid;
	struct smb_fattr fattr = {
		.cf_gid = INVALID_GID,
		.cf_inode_gid = KGIDT_INIT(1000),
		.cf_mode = S_IFREG | 0040,
	};
	struct posix_acl *acl;

	group.sub_auth[1] = cpu_to_le32(1000);
	sd->dacl = KSMBD_ACL_PRESENT;
	sd->aces[0].sid = &group;
	sd->aces[0].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[0].mask = FILE_READ_DATA;
	sd->aces[1].sid = &test_everyone_sid;
	sd->aces[1].type = ACCESS_DENIED_ACE_TYPE;
	sd->aces[1].mask = FILE_READ_DATA;
	sd->aces[1].flags = INHERITED_ACE;

	KUNIT_EXPECT_EQ(test, test_parse_dacl(sd, &fattr), 0);
	KUNIT_EXPECT_FALSE(test, gid_valid(fattr.cf_gid));
	KUNIT_EXPECT_EQ(test, fattr.cf_mode, S_IFREG | 0040);
	acl = fattr.cf_acls;
	if (IS_ENABLED(CONFIG_FS_POSIX_ACL)) {
		KUNIT_ASSERT_NOT_NULL(test, acl);
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_perm, ACL_READ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[2].e_tag, ACL_GROUP);
		KUNIT_EXPECT_TRUE(test, gid_eq(acl->a_entries[2].e_gid, fattr.cf_inode_gid));
	}
	posix_acl_release(acl);
}

static int test_set_dacl(const struct path *path, const struct ksmbd_sd *sd, int flags)
{
	u8 *buf __free(kvfree) = NULL;
	struct ksmbd_share_config share = { .flags = flags };
	struct ksmbd_tree_connect tcon = { .share_conf = &share };
	size_t len;
	int rc;

	rc = ksmbd_sd_encode(sd, &buf, &len);
	if (rc)
		return rc;
	return set_info_sec(NULL, &tcon, path, (struct smb_ntsd *)buf,
			    len, false, false, true);
}

KUNIT_DEFINE_ACTION_WRAPPER(test_unmount, kern_unmount, struct vfsmount *);

static void test_inherit_parent(struct kunit *test, struct path *parent)
{
	struct file *file __free(fput) = NULL;

	if (!IS_ENABLED(CONFIG_TMPFS_POSIX_ACL))
		kunit_skip(test, "tmpfs POSIX ACLs disabled");

	file = shmem_file_setup("ksmbd-dacl-inherit", 0, mk_vma_flags(VMA_NORESERVE_BIT));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	parent->mnt = kern_mount(file_inode(file)->i_sb->s_type);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent->mnt);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, test_unmount, parent->mnt), 0);
	parent->dentry = parent->mnt->mnt_root;
}

static struct dentry *test_create_child(struct kunit *test, const struct path *parent,
					const char *name, umode_t mode)
{
	struct dentry *child;
	int rc;

	child = start_creating(&nop_mnt_idmap, parent->dentry, &QSTR(name));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, child);
	if (S_ISDIR(mode)) {
		child = vfs_mkdir(&nop_mnt_idmap, d_inode(parent->dentry), child, mode, NULL);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, child);
	} else {
		rc = vfs_create(&nop_mnt_idmap, child, mode, NULL);
		if (rc)
			end_creating(child);
		KUNIT_ASSERT_EQ(test, rc, 0);
	}
	end_creating_keep(child);
	return child;
}

static void ksmbd_dacl_inherit_type_test(struct kunit *test)
{
	const struct {
		const char *name;
		umode_t mode, expected;
		u8 deny;
		u32 dir_mask, file_mask;
		umode_t common;
	} cases[] = {
		{ "file-read", 0666, 0444, CONTAINER_INHERIT_ACE,
		  FILE_READ_DATA, FILE_READ_DATA },
		{ "dir-deny", S_IFDIR | 0777, 0000, CONTAINER_INHERIT_ACE,
		  FILE_READ_DATA, FILE_READ_DATA },
		{ "file-deny", 0666, 0000, OBJECT_INHERIT_ACE,
		  FILE_WRITE_DATA, FILE_WRITE_DATA },
		{ "dir-write", S_IFDIR | 0777, 0333, OBJECT_INHERIT_ACE,
		  FILE_WRITE_DATA, FILE_WRITE_DATA },
		{ "shared", 0666, 0444, 0,
		  FILE_READ_DATA | FILE_WRITE_DATA, FILE_READ_DATA, 0444 },
		{ "limited", 0600, 0400, CONTAINER_INHERIT_ACE,
		  FILE_READ_DATA, FILE_READ_DATA },
		{ "dir-only", 0666, 0666 & ~current_umask(), 0, FILE_READ_DATA, 0 },
		{ "file-only", S_IFDIR | 0777, 0777 & ~current_umask(), 0, 0, FILE_READ_DATA },
	};
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct path parent;
	int i, rc;

	test_inherit_parent(test, &parent);
	sd->dacl = KSMBD_ACL_PRESENT;
	sd->aces[0].sid = &test_everyone_sid;
	sd->aces[1].sid = &test_everyone_sid;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct path child = { .mnt = parent.mnt };
		u8 deny = cases[i].deny;

		sd->aces[0].type = deny & CONTAINER_INHERIT_ACE ?
			ACCESS_DENIED_ACE_TYPE : ACCESS_ALLOWED_ACE_TYPE;
		sd->aces[1].type = deny & OBJECT_INHERIT_ACE ?
			ACCESS_DENIED_ACE_TYPE : ACCESS_ALLOWED_ACE_TYPE;
		sd->aces[0].mask = cases[i].dir_mask;
		sd->aces[1].mask = cases[i].file_mask;
		sd->aces[0].flags = INHERIT_ONLY_ACE;
		sd->aces[1].flags = INHERIT_ONLY_ACE;
		if (cases[i].dir_mask)
			sd->aces[0].flags |= CONTAINER_INHERIT_ACE;
		if (cases[i].file_mask)
			sd->aces[1].flags |= OBJECT_INHERIT_ACE;
		rc = test_set_dacl(&parent, sd, KSMBD_SHARE_FLAG_ACL_XATTR);
		KUNIT_ASSERT_EQ(test, rc, 0);

		child.dentry = test_create_child(test, &parent, cases[i].name, cases[i].mode);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, child.dentry);
		KUNIT_EXPECT_EQ_MSG(test, d_inode(child.dentry)->i_mode & 0777,
				    cases[i].common, "%s", cases[i].name);
		rc = smb_inherit_dacl(NULL, &child, cases[i].mode, true);
		KUNIT_EXPECT_EQ(test, rc, 0);
		KUNIT_EXPECT_EQ_MSG(test, d_inode(child.dentry)->i_mode & 0777,
				    cases[i].expected, "%s", cases[i].name);
		dput(child.dentry);
	}
}

static void ksmbd_dacl_posix_scope_test(struct kunit *test)
{
	static const struct {
		const char *name;
		umode_t mode;
		u8 flags;
	} cases[] = {
		{ "file", 0666, OBJECT_INHERIT_ACE },
		{ "dir", S_IFDIR | 0777, CONTAINER_INHERIT_ACE },
		{ "both", 0666, OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE },
	};
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 1);
	struct path parent;
	int i, rc;

	test_inherit_parent(test, &parent);
	sd->dacl = KSMBD_ACL_PRESENT;
	sd->aces[0].sid = &test_everyone_sid;
	sd->aces[0].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[0].mask = FILE_READ_DATA;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct path child = { .mnt = parent.mnt };

		sd->aces[0].flags = cases[i].flags | INHERIT_ONLY_ACE;
		KUNIT_ASSERT_EQ(test, test_set_dacl(&parent, sd, 0), 0);
		child.dentry = test_create_child(test, &parent, cases[i].name, cases[i].mode);
		rc = smb_inherit_posix_acl(&child, cases[i].mode, false);
		KUNIT_EXPECT_EQ(test, rc, 0);
		KUNIT_EXPECT_EQ_MSG(test, d_inode(child.dentry)->i_mode & 0777, 0444,
				    "%s", cases[i].name);
		dput(child.dentry);
	}
}

static void ksmbd_dacl_local_default_test(struct kunit *test)
{
	static const struct {
		const char *name;
		uid_t uid;
		u16 owner, group, mask, other;
		umode_t mode;
	} cases[] = {
		{ "local", 1000, 7, 5, 5, 5, 0644 },
		{ "different-owner", 1000, 4, 4, 7, 4, 0464 },
		{ "owner", 0, 7, 5, 7, 5, 0664 },
		{ "group", 0, 4, 0, 7, 4, 0464 },
		{ "mask", 0, 4, 4, 4, 4, 0444 },
	};
	struct path parent;
	int i, rc;

	test_inherit_parent(test, &parent);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct path child = { .mnt = parent.mnt };
		struct posix_acl *acl;
		struct inode *inode;
		kuid_t uid = KUIDT_INIT(cases[i].uid);

		acl = posix_acl_alloc(5, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, acl);
		acl->a_entries[0].e_tag = ACL_USER_OBJ;
		acl->a_entries[0].e_perm = cases[i].owner;
		acl->a_entries[1].e_tag = ACL_USER;
		acl->a_entries[1].e_uid = uid;
		acl->a_entries[1].e_perm = 0;
		acl->a_entries[2].e_tag = ACL_GROUP_OBJ;
		acl->a_entries[2].e_perm = cases[i].group;
		acl->a_entries[3].e_tag = ACL_MASK;
		acl->a_entries[3].e_perm = cases[i].mask;
		acl->a_entries[4].e_tag = ACL_OTHER;
		acl->a_entries[4].e_perm = cases[i].other;
		inode_lock(d_inode(parent.dentry));
		rc = set_posix_acl(&nop_mnt_idmap, parent.dentry, ACL_TYPE_DEFAULT, acl);
		inode_unlock(d_inode(parent.dentry));
		posix_acl_release(acl);
		KUNIT_ASSERT_EQ(test, rc, 0);

		child.dentry = test_create_child(test, &parent, cases[i].name, 0666);
		inode = d_inode(child.dentry);
		inode->i_uid = uid;
		KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, cases[i].mode);
		KUNIT_EXPECT_EQ(test, smb_inherit_posix_acl(&child, 0666, false), 0);
		KUNIT_EXPECT_EQ_MSG(test, inode->i_mode & 0777, cases[i].mode,
				    "%s", cases[i].name);
		dput(child.dentry);
	}
}

static void ksmbd_dacl_no_propagate_test(struct kunit *test)
{
	static const struct {
		const char *name;
		umode_t dir_mode, file_mode;
		u16 num_aces;
	} cases[] = {
		{ "once", 0333, 0600, 1 },
		{ "mixed", 0777, 0400, 2 },
	};
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct path parent;
	int i;

	test_inherit_parent(test, &parent);
	sd->dacl = KSMBD_ACL_PRESENT;
	sd->aces[0].sid = &test_everyone_sid;
	sd->aces[0].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[0].mask = FILE_WRITE_DATA | FILE_EXECUTE;
	sd->aces[0].flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE |
			    INHERIT_ONLY_ACE | NO_PROPAGATE_INHERIT_ACE;
	sd->aces[1].sid = &test_everyone_sid;
	sd->aces[1].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[1].mask = FILE_READ_DATA;
	sd->aces[1].flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE | INHERIT_ONLY_ACE;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct path dir = { .mnt = parent.mnt }, file = { .mnt = parent.mnt };
		struct posix_acl *acl;

		sd->num_aces = cases[i].num_aces;
		KUNIT_ASSERT_EQ(test, test_set_dacl(&parent, sd, KSMBD_SHARE_FLAG_ACL_XATTR), 0);
		dir.dentry = test_create_child(test, &parent, cases[i].name, S_IFDIR | 0777);
		KUNIT_EXPECT_EQ(test, smb_inherit_dacl(NULL, &dir, 0777, true), 0);
		KUNIT_EXPECT_EQ(test, d_inode(dir.dentry)->i_mode & 0777, cases[i].dir_mode);
		acl = get_inode_acl(d_inode(dir.dentry), ACL_TYPE_DEFAULT);
		if (sd->num_aces == 2)
			KUNIT_EXPECT_NOT_ERR_OR_NULL(test, acl);
		else
			KUNIT_EXPECT_NULL(test, acl);
		if (!IS_ERR_OR_NULL(acl))
			posix_acl_release(acl);

		file.dentry = test_create_child(test, &dir, "child", 0600);
		KUNIT_EXPECT_EQ(test, smb_inherit_dacl(NULL, &file, 0600, true), 0);
		KUNIT_EXPECT_EQ_MSG(test, d_inode(file.dentry)->i_mode & 0777,
				    cases[i].file_mode, "%s", cases[i].name);
		dput(file.dentry);
		dput(dir.dentry);
	}
}

static void ksmbd_dacl_inherit_owner_test(struct kunit *test)
{
	static const struct {
		const char *name;
		uid_t uid;
		umode_t mode;
		umode_t expected;
		bool deny_write;
		bool everyone_first;
		bool no_xattr;
	} cases[] = {
		{ "owner", 0, 0666, 0664 },
		{ "other", 1000, 0666, 0464 },
		{ "readonly", 0, 0444, 0444 },
		{ "deny-first", 0, 0666, 0466, true },
		{ "allow-first", 0, 0666, 0666, true, true },
		{ "posix-owner", 0, 0666, 0664, .no_xattr = true },
		{ "posix-private", 0, 0600, 0600, .no_xattr = true },
		{ "posix-other", 1000, 0666, 0464, .no_xattr = true },
		{ "posix-readonly", 0, 0444, 0444, .no_xattr = true },
		{ "posix-deny", 0, 0666, 0466, true, .no_xattr = true },
	};
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct path parent;
	int i, rc;

	test_inherit_parent(test, &parent);
	sd->dacl = KSMBD_ACL_PRESENT;
	sd->aces[0].flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE | INHERIT_ONLY_ACE;
	sd->aces[1].flags = sd->aces[0].flags;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct ksmbd_ace *owner = &sd->aces[cases[i].everyone_first];
		struct ksmbd_ace *everyone = &sd->aces[!cases[i].everyone_first];
		struct path child = { .mnt = parent.mnt };
		bool xattr = !cases[i].no_xattr;
		struct posix_acl *acl;
		struct inode *inode;

		owner->sid = &test_owner_sid;
		everyone->sid = &test_everyone_sid;
		everyone->type = ACCESS_ALLOWED_ACE_TYPE;
		if (cases[i].deny_write) {
			owner->type = ACCESS_DENIED_ACE_TYPE;
			owner->mask = FILE_WRITE_DATA;
			everyone->mask = FILE_READ_DATA | FILE_WRITE_DATA;
		} else {
			owner->type = ACCESS_ALLOWED_ACE_TYPE;
			owner->mask = FILE_READ_DATA | FILE_WRITE_DATA;
			everyone->mask = FILE_READ_DATA;
		}
		rc = test_set_dacl(&parent, sd, xattr ? KSMBD_SHARE_FLAG_ACL_XATTR : 0);
		KUNIT_ASSERT_EQ(test, rc, 0);

		child.dentry = test_create_child(test, &parent, cases[i].name, cases[i].mode);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, child.dentry);
		inode = d_inode(child.dentry);
		inode->i_uid = KUIDT_INIT(cases[i].uid);
		if (xattr)
			rc = smb_inherit_dacl(NULL, &child, cases[i].mode, true);
		else
			rc = smb_inherit_posix_acl(&child, cases[i].mode, false);
		KUNIT_EXPECT_EQ(test, rc, 0);
		KUNIT_EXPECT_EQ_MSG(test, inode->i_mode & 0777, cases[i].expected,
				    "%s", cases[i].name);
		acl = get_inode_acl(inode, ACL_TYPE_ACCESS);
		dput(child.dentry);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, acl);
		KUNIT_EXPECT_EQ(test, acl->a_entries[0].e_tag, ACL_USER_OBJ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[0].e_perm, cases[i].expected >> 6);
		posix_acl_release(acl);
	}
}

static void ksmbd_dacl_inherit_group_test(struct kunit *test)
{
	static const struct {
		const char *name;
		gid_t gid;
		umode_t mode, expected;
		bool creator_group, deny, everyone_first, no_xattr;
	} tests[] = {
		{ "member", 2000, 0666, 0664 },
		{ "not-member", 3000, 0666, 0464 },
		{ "private", 2000, 0600, 0600 },
		{ "deny", 2000, 0666, 0466, .deny = true },
		{ "allow-first", 2000, 0666, 0666, .deny = true, .everyone_first = true },
		{ "creator-group", 2000, 0666, 0664, .creator_group = true },
		{ "posix-member", 2000, 0666, 0664, .no_xattr = true },
		{ "posix-not-member", 3000, 0666, 0464, .no_xattr = true },
		{ "posix-private", 2000, 0600, 0600, .no_xattr = true },
		{ "posix-deny", 2000, 0666, 0466, .deny = true, .no_xattr = true },
	};
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct smb_sid group_sid = test_group_sid;
	struct path parent;
	int i, rc;

	test_inherit_parent(test, &parent);
	group_sid.sub_auth[1] = cpu_to_le32(2000);
	sd->dacl = KSMBD_ACL_PRESENT;
	sd->group = &group_sid;
	sd->aces[0].flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE | INHERIT_ONLY_ACE;
	sd->aces[1].flags = sd->aces[0].flags;

	for (i = 0; i < ARRAY_SIZE(tests); i++) {
		struct ksmbd_ace *group = &sd->aces[tests[i].everyone_first];
		struct ksmbd_ace *everyone = &sd->aces[!tests[i].everyone_first];
		struct path child = { .mnt = parent.mnt };
		bool xattr = !tests[i].no_xattr;
		const struct cred *old;
		struct inode *inode;
		struct cred *cred;

		group->sid = tests[i].creator_group ? &test_creator_group : &group_sid;
		group->type = tests[i].deny ? ACCESS_DENIED_ACE_TYPE : ACCESS_ALLOWED_ACE_TYPE;
		group->mask = FILE_WRITE_DATA | (tests[i].deny ? 0 : FILE_READ_DATA);
		everyone->sid = &test_everyone_sid;
		everyone->type = ACCESS_ALLOWED_ACE_TYPE;
		everyone->mask = FILE_READ_DATA | (tests[i].deny ? FILE_WRITE_DATA : 0);
		rc = test_set_dacl(&parent, sd, xattr ? KSMBD_SHARE_FLAG_ACL_XATTR : 0);
		KUNIT_ASSERT_EQ(test, rc, 0);

		child.dentry = test_create_child(test, &parent, tests[i].name, tests[i].mode);
		inode = d_inode(child.dentry);
		inode->i_uid = KUIDT_INIT(1000);
		inode->i_gid = KGIDT_INIT(tests[i].gid);

		cred = prepare_creds();
		KUNIT_ASSERT_NOT_NULL(test, cred);
		cred->fsuid = inode->i_uid;
		cred->fsgid = inode->i_gid;
		old = override_creds(cred);
		if (xattr)
			rc = smb_inherit_dacl(NULL, &child, tests[i].mode, true);
		else
			rc = smb_inherit_posix_acl(&child, tests[i].mode, false);
		put_cred(revert_creds(old));

		KUNIT_EXPECT_EQ(test, rc, 0);
		KUNIT_EXPECT_EQ_MSG(test, inode->i_mode & 0777, tests[i].expected,
				    "%s", tests[i].name);
		dput(child.dentry);
	}
}

/* A group member must not bypass a deny ACE through another group entry. */
static void ksmbd_dacl_group_deny_order_test(struct kunit *test)
{
	struct smb_sid group_sid = test_group_sid;
	const struct {
		const char *name;
		const struct smb_sid *deny, *allow;
		bool allow_first;
		int expected;
	} tests[] = {
		{ "group-everyone", &group_sid, &test_everyone_sid, false, -EACCES },
		{ "group-creator", &group_sid, &test_creator_group, false, -EACCES },
		{ "creator-group", &test_creator_group, &group_sid, false, -EACCES },
		{ "everyone-first", &group_sid, &test_everyone_sid, true, 0 },
		{ "creator-first", &group_sid, &test_creator_group, true, 0 },
		{ "group-first", &test_creator_group, &group_sid, true, 0 },
	};
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct path parent;
	int i, rc;

	test_inherit_parent(test, &parent);
	group_sid.sub_auth[1] = cpu_to_le32(2000);
	sd->dacl = KSMBD_ACL_PRESENT;
	sd->group = &group_sid;
	sd->aces[0].flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE | INHERIT_ONLY_ACE;
	sd->aces[1].flags = sd->aces[0].flags;

	for (i = 0; i < ARRAY_SIZE(tests); i++) {
		struct ksmbd_ace *deny = &sd->aces[tests[i].allow_first];
		struct ksmbd_ace *allow = &sd->aces[!tests[i].allow_first];
		struct path child = { .mnt = parent.mnt };
		const struct cred *old;
		struct inode *inode;
		struct cred *cred;

		deny->sid = tests[i].deny;
		deny->type = ACCESS_DENIED_ACE_TYPE;
		deny->mask = FILE_WRITE_DATA;
		allow->sid = tests[i].allow;
		allow->type = ACCESS_ALLOWED_ACE_TYPE;
		allow->mask = FILE_READ_DATA | FILE_WRITE_DATA;
		KUNIT_ASSERT_EQ(test, test_set_dacl(&parent, sd, 0), 0);

		child.dentry = test_create_child(test, &parent, tests[i].name, 0666);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, child.dentry);
		inode = d_inode(child.dentry);
		inode->i_uid = KUIDT_INIT(1000);
		inode->i_gid = KGIDT_INIT(2000);
		KUNIT_EXPECT_EQ(test, smb_inherit_posix_acl(&child, 0666, false), 0);

		cred = prepare_creds();
		KUNIT_ASSERT_NOT_NULL(test, cred);
		cred->fsuid = KUIDT_INIT(3000);
		cred->fsgid = inode->i_gid;
		cred->cap_effective = cap_drop_fs_set(cred->cap_effective);
		old = override_creds(cred);
		rc = inode_permission(&nop_mnt_idmap, inode, MAY_WRITE);
		put_cred(revert_creds(old));
		KUNIT_EXPECT_EQ_MSG(test, rc, tests[i].expected, "%s", tests[i].name);
		dput(child.dentry);
	}
}

static void ksmbd_dacl_inherit_authusers_test(struct kunit *test)
{
	static const struct {
		const char *name;
		uid_t uid;
		u32 mask;
		umode_t mode, expected;
		bool deny, no_owner, guest, no_xattr;
	} tests[] = {
		{ "user", 1000, FILE_WRITE_DATA, 0666, 0664 },
		{ "private", 1000, FILE_WRITE_DATA, 0600, 0600 },
		{ "guest", 1000, FILE_WRITE_DATA, 0666, 0464, .guest = true },
		{ "read-user", 1000, FILE_READ_DATA, 0666, 0464 },
		{ "read-owner", 0, FILE_READ_DATA, 0666, 0664 },
		{ "deny", 1000, FILE_READ_DATA, 0666, 0064, .deny = true },
		{ "only", 1000, FILE_WRITE_DATA, 0666, 0644, .no_owner = true },
		{ "posix-user", 1000, FILE_WRITE_DATA, 0666, 0664, .no_xattr = true },
		{ "posix-private", 1000, FILE_WRITE_DATA, 0600, 0600, .no_xattr = true },
		{ "posix-read-user", 1000, FILE_READ_DATA, 0666, 0464, .no_xattr = true },
		{ "posix-read-owner", 0, FILE_READ_DATA, 0666, 0664, .no_xattr = true },
		{ "posix-only", 1000, FILE_WRITE_DATA, 0666, 0644,
		  .no_owner = true, .no_xattr = true },
	};
	struct path parent;
	int i, j, rc;

	test_inherit_parent(test, &parent);
	for (i = 0; i < ARRAY_SIZE(tests); i++) {
		DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 3);
		struct path child = { .mnt = parent.mnt };
		bool xattr = !tests[i].no_xattr;
		struct ksmbd_ace *ace = sd->aces;
		const struct cred *old;
		struct inode *inode;
		struct cred *cred;

		sd->dacl = KSMBD_ACL_PRESENT;
		if (tests[i].no_owner) {
			sd->num_aces = 2;
		} else {
			ace->sid = &test_owner_sid;
			ace++->mask = FILE_READ_DATA | FILE_WRITE_DATA;
		}
		ace->sid = &test_authusers_sid;
		ace++->mask = tests[i].mask;
		ace->sid = &test_everyone_sid;
		ace->mask = FILE_READ_DATA;
		for (j = 0; j < sd->num_aces; j++) {
			sd->aces[j].type = ACCESS_ALLOWED_ACE_TYPE;
			sd->aces[j].flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE |
					    INHERIT_ONLY_ACE;
		}
		if (tests[i].deny)
			ace[-1].type = ACCESS_DENIED_ACE_TYPE;
		rc = test_set_dacl(&parent, sd, xattr ? KSMBD_SHARE_FLAG_ACL_XATTR : 0);
		KUNIT_ASSERT_EQ(test, rc, 0);

		child.dentry = test_create_child(test, &parent, tests[i].name, tests[i].mode);
		inode = d_inode(child.dentry);
		inode->i_uid = KUIDT_INIT(tests[i].uid);

		cred = prepare_creds();
		KUNIT_ASSERT_NOT_NULL(test, cred);
		cred->fsuid = inode->i_uid;
		old = override_creds(cred);
		if (xattr)
			rc = smb_inherit_dacl(NULL, &child, tests[i].mode, !tests[i].guest);
		else
			rc = smb_inherit_posix_acl(&child, tests[i].mode, false);
		put_cred(revert_creds(old));

		KUNIT_EXPECT_EQ(test, rc, 0);
		KUNIT_EXPECT_EQ_MSG(test, inode->i_mode & 0777, tests[i].expected,
				    "%s", tests[i].name);
		dput(child.dentry);
	}
}

static void ksmbd_dacl_named_user_mask_test(struct kunit *test)
{
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 1);
	struct file *file __free(fput) = NULL;
	struct posix_acl *acl;
	struct inode *inode;

	file = shmem_file_setup("ksmbd-dacl-user", 0, mk_vma_flags(VMA_NORESERVE_BIT));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	inode = file_inode(file);
	if (!IS_POSIXACL(inode))
		kunit_skip(test, "tmpfs POSIX ACLs disabled");
	inode->i_uid = KUIDT_INIT(1000);
	inode->i_mode = S_IFREG | 0600;

	/* Only root has a SID that does not depend on the server domain. */
	sd->dacl = KSMBD_ACL_PRESENT;
	sd->aces[0].sid = &test_owner_sid;
	sd->aces[0].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[0].mask = FILE_READ_DATA | FILE_WRITE_DATA;
	KUNIT_ASSERT_EQ(test, test_set_dacl(&file->f_path, sd, 0), 0);
	KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, 0660);
	acl = get_inode_acl(inode, ACL_TYPE_ACCESS);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, acl);
	KUNIT_EXPECT_EQ(test, acl->a_count, 5);
	if (acl->a_count == 5) {
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_tag, ACL_USER);
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_perm, ACL_READ | ACL_WRITE);
		KUNIT_EXPECT_EQ(test, acl->a_entries[2].e_tag, ACL_GROUP_OBJ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[2].e_perm, 0);
		KUNIT_EXPECT_EQ(test, acl->a_entries[3].e_tag, ACL_MASK);
		KUNIT_EXPECT_EQ(test, acl->a_entries[3].e_perm, ACL_READ | ACL_WRITE);
	}
	posix_acl_release(acl);

	/* The owning group must not keep the mask once the ACL is gone. */
	sd->aces[0].sid = &test_everyone_sid;
	sd->aces[0].mask = FILE_READ_DATA;
	KUNIT_ASSERT_EQ(test, test_set_dacl(&file->f_path, sd, 0), 0);
	KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, 0644);

	sd->aces[0].sid = &test_owner_sid;
	sd->aces[0].mask = FILE_READ_DATA | FILE_WRITE_DATA;
	KUNIT_ASSERT_EQ(test, test_set_dacl(&file->f_path, sd, 0), 0);
	KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, 0664);
	sd->num_aces = 0;
	KUNIT_ASSERT_EQ(test, test_set_dacl(&file->f_path, sd, 0), 0);
	KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, 0604);
}

static void ksmbd_dacl_restore_owner_write_test(struct kunit *test)
{
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct file *file __free(fput) = NULL;
	struct inode *inode;
	int i;

	file = shmem_file_setup("ksmbd-dacl-owner", 0, mk_vma_flags(VMA_NORESERVE_BIT));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	inode = file_inode(file);
	inode->i_uid = GLOBAL_ROOT_UID;
	inode->i_mode = S_IFREG | 0640;

	sd->dacl = KSMBD_ACL_PRESENT;
	sd->aces[0].sid = &test_owner_sid;
	sd->aces[0].mask = FILE_WRITE_DATA;
	sd->aces[1].sid = &test_owner_sid;
	sd->aces[1].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[1].mask = FILE_READ_DATA;
	for (i = 0; i < 2; i++) {
		umode_t mode = i ? 0640 : 0440;
		struct posix_acl *acl;

		sd->aces[0].type = i ? ACCESS_ALLOWED_ACE_TYPE : ACCESS_DENIED_ACE_TYPE;
		KUNIT_ASSERT_EQ(test, test_set_dacl(&file->f_path, sd, 0), 0);
		/* The mask covers the named entry for the owner. */
		if (IS_POSIXACL(inode))
			mode = i ? 0660 : 0440;
		KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, mode);
		if (!IS_POSIXACL(inode))
			continue;
		acl = get_inode_acl(inode, ACL_TYPE_ACCESS);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, acl);
		KUNIT_EXPECT_EQ(test, acl->a_entries[0].e_tag, ACL_USER_OBJ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[0].e_perm, mode >> 6);
		posix_acl_release(acl);
	}
}

static void ksmbd_dacl_restore_read_test(struct kunit *test)
{
	DEFINE_FLEX(struct ksmbd_sd, deny, aces, num_aces, 1);
	DEFINE_FLEX(struct ksmbd_sd, allow, aces, num_aces, 1);
	struct file *file __free(fput) = NULL;
	struct posix_acl *acl;
	struct inode *inode;

	file = shmem_file_setup("ksmbd-dacl-read", 0, mk_vma_flags(VMA_NORESERVE_BIT));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	inode = file_inode(file);
	inode->i_mode = S_IFREG | 0444;

	deny->dacl = KSMBD_ACL_PRESENT;
	deny->aces[0].sid = &test_everyone_sid;
	deny->aces[0].type = ACCESS_DENIED_ACE_TYPE;
	deny->aces[0].mask = GENERIC_ALL;
	allow->dacl = KSMBD_ACL_PRESENT;
	allow->aces[0].sid = &test_everyone_sid;
	allow->aces[0].type = ACCESS_ALLOWED_ACE_TYPE;
	allow->aces[0].mask = FILE_READ_DATA;

	KUNIT_ASSERT_EQ(test, test_set_dacl(&file->f_path, deny, 0), 0);
	KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, 0000);
	KUNIT_ASSERT_EQ(test, test_set_dacl(&file->f_path, allow, 0), 0);
	KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, 0444);

	allow->group = &test_group_sid;
	allow->aces[0].sid = allow->group;
	KUNIT_ASSERT_EQ(test, test_set_dacl(&file->f_path, deny, 0), 0);
	KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, 0000);
	KUNIT_ASSERT_EQ(test, test_set_dacl(&file->f_path, allow, 0), 0);
	KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, 0040);
	if (!IS_POSIXACL(inode))
		return;
	acl = get_inode_acl(inode, ACL_TYPE_ACCESS);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, acl);
	KUNIT_EXPECT_EQ(test, acl->a_count, 5);
	if (acl->a_count == 5) {
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_tag, ACL_GROUP_OBJ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_perm, ACL_READ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[3].e_tag, ACL_MASK);
		KUNIT_EXPECT_EQ(test, acl->a_entries[3].e_perm, ACL_READ);
	}
	posix_acl_release(acl);
}

static void ksmbd_dacl_group_mask_test(struct kunit *test)
{
	DEFINE_FLEX(struct ksmbd_sd, sd, aces, num_aces, 2);
	struct file *file __free(fput) = NULL;
	struct inode *inode;

	sd->dacl = KSMBD_ACL_PRESENT;
	sd->group = &test_group_sid;
	sd->aces[0].sid = &test_everyone_sid;
	sd->aces[0].type = ACCESS_DENIED_ACE_TYPE;
	sd->aces[0].mask = FILE_READ_DATA;
	sd->aces[1].sid = sd->group;
	sd->aces[1].type = ACCESS_ALLOWED_ACE_TYPE;
	sd->aces[1].mask = FILE_READ_DATA;

	file = shmem_file_setup("ksmbd-dacl-group", 0, mk_vma_flags(VMA_NORESERVE_BIT));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);
	inode = file_inode(file);
	inode->i_mode = S_IFREG | 0440;
	KUNIT_ASSERT_EQ(test, test_set_dacl(&file->f_path, sd, 0), 0);
	if (IS_POSIXACL(inode)) {
		struct posix_acl *acl = get_inode_acl(inode, ACL_TYPE_ACCESS);

		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, acl);
		KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, 0000);
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_tag, ACL_GROUP_OBJ);
		KUNIT_EXPECT_EQ(test, acl->a_entries[1].e_perm, 0);
		posix_acl_release(acl);
	} else {
		KUNIT_EXPECT_EQ(test, inode->i_mode & 0777, 0000);
	}
}

static struct kunit_case ksmbd_smbacl_test_cases[] = {
	KUNIT_CASE(ksmbd_dacl_to_mode_test),
	KUNIT_CASE(ksmbd_dacl_inheritance_test),
	KUNIT_CASE(ksmbd_dacl_parent_ids_test),
	KUNIT_CASE(ksmbd_dacl_inherit_owner_test),
	KUNIT_CASE(ksmbd_dacl_inherit_group_test),
	KUNIT_CASE(ksmbd_dacl_group_deny_order_test),
	KUNIT_CASE(ksmbd_dacl_inherit_authusers_test),
	KUNIT_CASE(ksmbd_dacl_named_user_mask_test),
	KUNIT_CASE(ksmbd_dacl_inherit_type_test),
	KUNIT_CASE(ksmbd_dacl_posix_scope_test),
	KUNIT_CASE(ksmbd_dacl_local_default_test),
	KUNIT_CASE(ksmbd_dacl_no_propagate_test),
	KUNIT_CASE(ksmbd_dacl_everyone_default_test),
	KUNIT_CASE(ksmbd_dacl_creator_test),
	KUNIT_CASE(ksmbd_dacl_creator_named_group_test),
	KUNIT_CASE(ksmbd_dacl_root_sid_test),
	KUNIT_CASE(ksmbd_dacl_named_root_test),
	KUNIT_CASE(ksmbd_dacl_implicit_owner_test),
	KUNIT_CASE(ksmbd_dacl_implicit_group_test),
	KUNIT_CASE(ksmbd_dacl_restore_owner_write_test),
	KUNIT_CASE(ksmbd_dacl_restore_read_test),
	KUNIT_CASE(ksmbd_dacl_group_mask_test),
	KUNIT_CASE(ksmbd_dacl_walk_must_stop_at_declared_size),
	KUNIT_CASE(ksmbd_smb_check_perm_dacl_boundary_test),
	KUNIT_CASE(ksmbd_smb_check_perm_dacl_maximal_boundary_test),
	KUNIT_CASE(ksmbd_smb_check_perm_dacl_maximal_test),
	KUNIT_CASE(ksmbd_vfs_set_sd_xattr_keeps_caller_sd_test),
	KUNIT_CASE(ksmbd_smb_check_perm_dacl_maximal_sid_prefix_test),
	{}
};

static struct kunit_suite ksmbd_smbacl_test_suite = {
	.name = "ksmbd-smbacl",
	.test_cases = ksmbd_smbacl_test_cases,
};

kunit_test_suite(ksmbd_smbacl_test_suite);

MODULE_DESCRIPTION("KUnit tests for ksmbd smbacl helpers");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
