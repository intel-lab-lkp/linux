// SPDX-License-Identifier: GPL-2.0-only
/*
 * Each exec should place the executable, ld.so, the heap and the stack at
 * random, unless ADDR_NO_RANDOMIZE is set and the exec is not set-id. Each
 * case execs aslr-report repeatedly and counts the distinct placements of
 * one region.
 *
 * Runs unprivileged: the set-user-ID copy is owned by the caller. The
 * nosuid case usually needs root, to mount a nosuid tmpfs.
 */
#define _GNU_SOURCE
#include <sched.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include "binfmt_misc_common.h"	/* artifact_path(), copy_file() */
#include "kselftest_harness.h"

/*
 * Random placement needs RANDOM_MIN distinct values in SAMPLES execs, fixed
 * placement exactly one. The least entropy a region can have is 5 bits
 * (compat mmap_rnd_bits on powerpc with 256K pages); 64 samples of 32
 * values give fewer than 16 distinct with probability 4e-13.
 */
#define SAMPLES		64
#define RANDOM_MIN	16

/* How the helper is exec'd. */
#define NO_RAND	0x1	/* under ADDR_NO_RANDOMIZE */
#define NNP	0x2	/* under no_new_privs */
#define USERNS	0x4	/* in a new user namespace with no mappings */

/*
 * Architectures that select ARCH_HAS_ELF_RANDOMIZE randomize where the
 * executable, ld.so and heap go. Elsewhere only the stack is known to move.
 */
#if defined(__x86_64__) || defined(__i386__) || defined(__aarch64__) || \
	defined(__arm__) || defined(__s390__) || defined(__hppa__) || \
	defined(__powerpc__) || defined(__riscv) || defined(__mips__) || \
	defined(__loongarch__) || defined(__csky__)
#define ELF_RANDOMIZE	true
#else
#define ELF_RANDOMIZE	false
#endif

enum region { EXECUTABLE, LDSO, HEAP, ARGV_PAGE, ARGV_OFFSET };

struct sample {
	unsigned long entry;	/* AT_ENTRY */
	unsigned long ldso;	/* AT_BASE */
	unsigned long heap;	/* heap start minus end of .bss */
	unsigned long argv0;	/* address of argv[0] */
};

FIXTURE(aslr) {
	char report[PATH_MAX];	/* the helper */
	char dir[32];		/* private directory for the set-id copy */
	char setid[48];		/* set-user-ID copy of the helper */
	char nosuid[48];	/* nosuid tmpfs inside dir, if mounted */
	char nosuid_setid[64];	/* set-user-ID copy on a nosuid mount */
	bool have_dir, have_setid, dir_nosuid;
	int randomize_va_space;
};

FIXTURE_VARIANT(aslr) {
	enum region region;
	int min_randomize_va_space;	/* lowest setting that randomizes it */
	bool elf_randomize;		/* needs ARCH_HAS_ELF_RANDOMIZE */
};

FIXTURE_VARIANT_ADD(aslr, executable) {
	.region = EXECUTABLE,
	.min_randomize_va_space = 1,
	.elf_randomize = true,
};

FIXTURE_VARIANT_ADD(aslr, ldso) {
	.region = LDSO,
	.min_randomize_va_space = 1,
	.elf_randomize = true,
};

/* The heap only moves on its own with randomize_va_space=2. */
FIXTURE_VARIANT_ADD(aslr, heap) {
	.region = HEAP,
	.min_randomize_va_space = 2,
	.elf_randomize = true,
};

FIXTURE_VARIANT_ADD(aslr, argv_page) {
	.region = ARGV_PAGE,
	.min_randomize_va_space = 1,
};

/* The stack moves by whole pages; the strings move within their page. */
FIXTURE_VARIANT_ADD(aslr, argv_offset) {
	.region = ARGV_OFFSET,
	.min_randomize_va_space = 1,
};

static int read_randomize_va_space(void)
{
	FILE *f = fopen("/proc/sys/kernel/randomize_va_space", "r");
	int v = -1;

	if (f) {
		if (fscanf(f, "%d", &v) != 1)
			v = -1;
		fclose(f);
	}
	return v;
}

FIXTURE_SETUP(aslr)
{
	struct statvfs sv;

	ASSERT_EQ(artifact_path(self->report, sizeof(self->report),
				"aslr-report"), 0);
	self->randomize_va_space = read_randomize_va_space();

	/* A private directory keeps the set-user-ID copy out of reach. */
	strcpy(self->dir, "aslr-tmp.XXXXXX");
	self->have_dir = mkdtemp(self->dir);
	if (!self->have_dir)
		return;
	snprintf(self->setid, sizeof(self->setid), "%s/setid", self->dir);
	self->have_setid = !copy_file(self->report, self->setid) &&
			   !chmod(self->setid, 04755);
	self->dir_nosuid = !statvfs(self->dir, &sv) && (sv.f_flag & ST_NOSUID);
}

FIXTURE_TEARDOWN(aslr)
{
	if (!self->have_dir)
		return;
	unlink(self->setid);
	if (self->nosuid[0]) {
		unlink(self->nosuid_setid);
		umount2(self->nosuid, MNT_DETACH);
		rmdir(self->nosuid);
	}
	rmdir(self->dir);
}

/* Does this kernel randomize the variant's region by default? */
static bool is_randomized(const FIXTURE_VARIANT(aslr) *variant,
			  int randomize_va_space)
{
	if (randomize_va_space < variant->min_randomize_va_space)
		return false;
	return ELF_RANDOMIZE || !variant->elf_randomize;
}

static unsigned long placement(const struct sample *s, enum region region)
{
	switch (region) {
	case EXECUTABLE:
		return s->entry;
	case LDSO:
		return s->ldso;
	case HEAP:
		return s->heap;
	case ARGV_PAGE:
		return s->argv0 / sysconf(_SC_PAGESIZE);
	case ARGV_OFFSET:
		return s->argv0 % sysconf(_SC_PAGESIZE);
	}
	return 0;
}

/* Exec @path as @how says and parse what it reports. */
static int sample(const char *path, int how, struct sample *s)
{
	int pfd[2], status;
	char buf[128];
	ssize_t n;
	pid_t pid;

	if (pipe(pfd))
		return -1;
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		char *argv[] = { (char *)path, NULL };
		char *envp[] = { NULL };
		int persona = personality(0xffffffff) & ~ADDR_NO_RANDOMIZE;

		/* Inherited ADDR_NO_RANDOMIZE (setarch -R) must not leak in. */
		if (how & NO_RAND)
			persona |= ADDR_NO_RANDOMIZE;
		if (personality(persona) < 0)
			_exit(2);
		if ((how & NNP) && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
			_exit(2);
		if ((how & USERNS) && unshare(CLONE_NEWUSER))
			_exit(2);
		dup2(pfd[1], STDOUT_FILENO);
		execve(path, argv, envp);
		_exit(3);
	}
	close(pfd[1]);
	n = read(pfd[0], buf, sizeof(buf) - 1);
	close(pfd[0]);
	waitpid(pid, &status, 0);
	if (n <= 0 || !WIFEXITED(status) || WEXITSTATUS(status))
		return -1;
	buf[n] = '\0';
	return sscanf(buf, "%lx %lx %lx %lx", &s->entry, &s->ldso, &s->heap,
		      &s->argv0) == 4 ? 0 : -1;
}

/* Exec @path SAMPLES times; the variant's region must move iff @random. */
static void check(struct __test_metadata *_metadata,
		  const FIXTURE_VARIANT(aslr) *variant, const char *path,
		  int how, bool random)
{
	unsigned long seen[SAMPLES];
	int i, j, distinct = 0;
	struct sample s;

	for (i = 0; i < SAMPLES; i++) {
		ASSERT_EQ(sample(path, how, &s), 0)
			TH_LOG("exec of %s failed", path);
		seen[i] = placement(&s, variant->region);
		for (j = 0; j < i && seen[j] != seen[i]; j++)
			;
		distinct += j == i;
	}
	if (random) {
		EXPECT_GE(distinct, RANDOM_MIN)
			TH_LOG("%d distinct placements in %d execs, expected random",
			       distinct, SAMPLES);
	} else {
		EXPECT_EQ(distinct, 1)
			TH_LOG("%d distinct placements in %d execs, expected fixed",
			       distinct, SAMPLES);
	}
}

/* Can this process create a user namespace? */
static bool have_userns(void)
{
	int status;
	pid_t pid = fork();

	if (pid == 0)
		_exit(unshare(CLONE_NEWUSER) ? 1 : 0);
	return pid > 0 && waitpid(pid, &status, 0) == pid &&
	       WIFEXITED(status) && !WEXITSTATUS(status);
}

/*
 * Put a set-user-ID copy on a nosuid tmpfs in a private mount namespace,
 * unless the private directory is on a nosuid mount already. Needs root.
 */
static bool setid_on_nosuid(FIXTURE_DATA(aslr) *self)
{
	if (self->dir_nosuid) {
		strcpy(self->nosuid_setid, self->setid);
		return true;
	}
	if (unshare(CLONE_NEWNS) ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
		return false;
	snprintf(self->nosuid, sizeof(self->nosuid), "%s/nosuid", self->dir);
	if (mkdir(self->nosuid, 0700) ||
	    mount("tmpfs", self->nosuid, "tmpfs", MS_NOSUID, NULL)) {
		rmdir(self->nosuid);
		self->nosuid[0] = '\0';
		return false;
	}
	snprintf(self->nosuid_setid, sizeof(self->nosuid_setid), "%s/setid",
		 self->nosuid);
	return !copy_file(self->report, self->nosuid_setid) &&
	       !chmod(self->nosuid_setid, 04755);
}

/* By default the region is random. */
TEST_F(aslr, random_by_default)
{
	if (!is_randomized(variant, self->randomize_va_space))
		SKIP(return, "not randomized with randomize_va_space=%d",
		     self->randomize_va_space);
	check(_metadata, variant, self->report, 0, true);
}

/* For an exec that is not set-id, ADDR_NO_RANDOMIZE keeps the region fixed. */
TEST_F(aslr, fixed_under_addr_no_randomize)
{
	check(_metadata, variant, self->report, NO_RAND, false);
}

/* A set-id exec clears ADDR_NO_RANDOMIZE, so the region is random again. */
TEST_F(aslr, setid_ignores_addr_no_randomize)
{
	if (!is_randomized(variant, self->randomize_va_space))
		SKIP(return, "not randomized with randomize_va_space=%d",
		     self->randomize_va_space);
	if (!self->have_setid)
		SKIP(return, "cannot create a set-user-ID copy");
	if (self->dir_nosuid)
		SKIP(return, "set-user-ID copy is on a nosuid mount");
	check(_metadata, variant, self->setid, NO_RAND, true);
}

/* On a nosuid mount the exec gains nothing, so the flag holds. */
TEST_F(aslr, setid_on_nosuid_stays_fixed)
{
	if (!self->have_setid || !setid_on_nosuid(self))
		SKIP(return, "cannot put a set-user-ID copy on a nosuid mount");
	check(_metadata, variant, self->nosuid_setid, NO_RAND, false);
}

/* no_new_privs makes the exec ignore the set-id bit. */
TEST_F(aslr, setid_under_no_new_privs_stays_fixed)
{
	if (!self->have_setid)
		SKIP(return, "cannot create a set-user-ID copy");
	check(_metadata, variant, self->setid, NO_RAND | NNP, false);
}

/* The copy's owner has no mapping there, so the set-id bit is ignored. */
TEST_F(aslr, setid_in_user_namespace_stays_fixed)
{
	if (!self->have_setid)
		SKIP(return, "cannot create a set-user-ID copy");
	if (!have_userns())
		SKIP(return, "cannot create a user namespace");
	check(_metadata, variant, self->setid, NO_RAND | USERNS, false);
}

TEST_HARNESS_MAIN
