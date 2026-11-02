// SPDX-License-Identifier: GPL-2.0
/*
 * Landlock tests - POSIX message queue scoping
 *
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/landlock.h>
#include <mqueue.h>
#include <sched.h>
#include <stddef.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common.h"
#include "scoped_common.h"

static void set_mq_name(char *const name, const size_t size)
{
	snprintf(name, size, "/selftests-landlock-mq-tid%d", sys_gettid());
}

FIXTURE(scoped_domains)
{
	char mq_name[NAME_MAX];
};

#include "scoped_base_variants.h"

FIXTURE_SETUP(scoped_domains)
{
	drop_caps(_metadata);

	set_mq_name(self->mq_name, sizeof(self->mq_name));
	/* Removes a possibly stale queue from a previous run. */
	mq_unlink(self->mq_name);
}

FIXTURE_TEARDOWN(scoped_domains)
{
}

/*
 * The parent creates the message queue, then the child tries
 * to open it, with scoped domain(s) or no domain at all.
 */
TEST_F(scoped_domains, open_parent_queue)
{
	pid_t child;
	int status;
	int pipe_parent[2], pipe_child[2];
	char buf;
	mqd_t mq;

	ASSERT_EQ(0, pipe2(pipe_parent, O_CLOEXEC));
	ASSERT_EQ(0, pipe2(pipe_child, O_CLOEXEC));

	if (variant->domain_both)
		create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);

	child = fork();
	ASSERT_LE(0, child);
	if (child == 0) {
		mqd_t mq_child;

		EXPECT_EQ(0, close(pipe_parent[1]));
		EXPECT_EQ(0, close(pipe_child[0]));

		if (variant->domain_child)
			create_scoped_domain(_metadata,
					     LANDLOCK_SCOPE_POSIX_MSG_QUEUE);

		/* Waits for the parent to create the queue. */
		ASSERT_EQ(1, read(pipe_parent[0], &buf, 1));

		mq_child = mq_open(self->mq_name, O_RDWR);
		if (!variant->domain_child) {
			EXPECT_LE(0, mq_child);
			if (mq_child >= 0)
				EXPECT_EQ(0, mq_close(mq_child));
		} else {
			EXPECT_EQ(-1, mq_child);
			EXPECT_EQ(EPERM, errno);
		}

		ASSERT_EQ(1, write(pipe_child[1], ".", 1));
		_exit(_metadata->exit_code);
		return;
	}
	EXPECT_EQ(0, close(pipe_parent[0]));
	EXPECT_EQ(0, close(pipe_child[1]));

	if (variant->domain_parent)
		create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);

	mq = mq_open(self->mq_name, O_CREAT | O_RDWR, 0600, NULL);
	ASSERT_LE(0, mq);

	ASSERT_EQ(1, write(pipe_parent[1], ".", 1));
	ASSERT_EQ(1, read(pipe_child[0], &buf, 1));

	ASSERT_EQ(child, waitpid(child, &status, 0));
	EXPECT_EQ(0, mq_close(mq));
	EXPECT_EQ(0, mq_unlink(self->mq_name));

	if (WIFSIGNALED(status) || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != EXIT_SUCCESS)
		_metadata->exit_code = KSFT_FAIL;
}

/*
 * The child creates the message queue, then the parent tries
 * to open it, with scoped domain(s) or no domain at all.
 */
TEST_F(scoped_domains, open_child_queue)
{
	pid_t child;
	bool can_open_child_queue;
	int status;
	int pipe_parent[2], pipe_child[2];
	char buf;
	mqd_t mq;

	can_open_child_queue = !variant->domain_parent;

	ASSERT_EQ(0, pipe2(pipe_parent, O_CLOEXEC));
	ASSERT_EQ(0, pipe2(pipe_child, O_CLOEXEC));

	if (variant->domain_both)
		create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);

	child = fork();
	ASSERT_LE(0, child);
	if (child == 0) {
		mqd_t mq_child;

		EXPECT_EQ(0, close(pipe_parent[1]));
		EXPECT_EQ(0, close(pipe_child[0]));

		if (variant->domain_child)
			create_scoped_domain(_metadata,
					     LANDLOCK_SCOPE_POSIX_MSG_QUEUE);

		/* Waits for the parent to be in a domain, if any. */
		ASSERT_EQ(1, read(pipe_parent[0], &buf, 1));

		mq_child = mq_open(self->mq_name, O_CREAT | O_RDWR, 0600, NULL);
		ASSERT_LE(0, mq_child);

		ASSERT_EQ(1, write(pipe_child[1], ".", 1));

		ASSERT_EQ(1, read(pipe_parent[0], &buf, 1));
		EXPECT_EQ(0, mq_close(mq_child));
		EXPECT_EQ(0, mq_unlink(self->mq_name));
		_exit(_metadata->exit_code);
		return;
	}
	EXPECT_EQ(0, close(pipe_parent[0]));
	EXPECT_EQ(0, close(pipe_child[1]));

	if (variant->domain_parent)
		create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);

	/* Signals that the parent is in a domain, if any. */
	ASSERT_EQ(1, write(pipe_parent[1], ".", 1));

	/* Waits for the child to create the queue. */
	ASSERT_EQ(1, read(pipe_child[0], &buf, 1));

	mq = mq_open(self->mq_name, O_RDWR);
	if (can_open_child_queue) {
		EXPECT_LE(0, mq);
		if (mq >= 0)
			EXPECT_EQ(0, mq_close(mq));
	} else {
		EXPECT_EQ(-1, mq);
		EXPECT_EQ(EPERM, errno);
	}

	/* Signals to the child that the open attempt is done. */
	ASSERT_EQ(1, write(pipe_parent[1], ".", 1));

	ASSERT_EQ(child, waitpid(child, &status, 0));
	if (WIFSIGNALED(status) || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != EXIT_SUCCESS)
		_metadata->exit_code = KSFT_FAIL;
}

/*
 * O_CREAT must not bypass message queue scoping when the named queue already
 * exists.  In this case mq_open() opens the existing object instead of
 * creating a new one.
 */
TEST(open_existing_queue_with_create)
{
	char mq_name[NAME_MAX];
	int pipe_parent[2], status;
	pid_t child;
	mqd_t mq;

	drop_caps(_metadata);
	set_mq_name(mq_name, sizeof(mq_name));
	mq_unlink(mq_name);
	ASSERT_EQ(0, pipe2(pipe_parent, O_CLOEXEC));

	child = fork();
	ASSERT_LE(0, child);
	if (child == 0) {
		char buf;

		EXPECT_EQ(0, close(pipe_parent[1]));
		create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);
		ASSERT_EQ(1, read(pipe_parent[0], &buf, 1));

		mq = mq_open(mq_name, O_CREAT | O_RDWR, 0600, NULL);
		EXPECT_EQ(-1, mq);
		EXPECT_EQ(EPERM, errno);

		_exit(_metadata->exit_code);
		return;
	}
	EXPECT_EQ(0, close(pipe_parent[0]));

	mq = mq_open(mq_name, O_CREAT | O_EXCL | O_RDWR, 0600, NULL);
	ASSERT_LE(0, mq);
	ASSERT_EQ(1, write(pipe_parent[1], ".", 1));
	EXPECT_EQ(0, close(pipe_parent[1]));

	ASSERT_EQ(child, waitpid(child, &status, 0));
	EXPECT_EQ(0, mq_close(mq));
	EXPECT_EQ(0, mq_unlink(mq_name));
	if (WIFSIGNALED(status) || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != EXIT_SUCCESS)
		_metadata->exit_code = KSFT_FAIL;
}

/*
 * Unlinking a queue while it is still open must detach its creator domain.
 * Reusing the same name for a queue created in a sibling domain must associate
 * the new queue with the new creator without affecting the unlinked object.
 */
TEST(unlink_and_recreate_in_sibling_domain)
{
	char mq_name[NAME_MAX], buf;
	int pipe_parent[2], pipe_child[2], status;
	struct mq_attr attr;
	pid_t child;
	mqd_t old_mq, new_mq;

	drop_caps(_metadata);
	set_mq_name(mq_name, sizeof(mq_name));
	mq_unlink(mq_name);
	ASSERT_EQ(0, pipe2(pipe_parent, O_CLOEXEC));
	ASSERT_EQ(0, pipe2(pipe_child, O_CLOEXEC));

	/* Both processes inherit this common parent domain. */
	create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);
	child = fork();
	ASSERT_LE(0, child);
	if (child == 0) {
		EXPECT_EQ(0, close(pipe_parent[1]));
		EXPECT_EQ(0, close(pipe_child[0]));
		create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);

		/* Waits until the old queue has been unlinked. */
		ASSERT_EQ(1, read(pipe_parent[0], &buf, 1));
		new_mq =
			mq_open(mq_name, O_CREAT | O_EXCL | O_RDWR, 0600, NULL);
		ASSERT_LE(0, new_mq);
		ASSERT_EQ(1, write(pipe_child[1], ".", 1));

		/* Keeps the new queue alive until the parent checks its scope. */
		ASSERT_EQ(1, read(pipe_parent[0], &buf, 1));
		EXPECT_EQ(0, mq_close(new_mq));
		EXPECT_EQ(0, mq_unlink(mq_name));
		_exit(_metadata->exit_code);
		return;
	}
	EXPECT_EQ(0, close(pipe_parent[0]));
	EXPECT_EQ(0, close(pipe_child[1]));
	create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);

	old_mq = mq_open(mq_name, O_CREAT | O_EXCL | O_RDWR, 0600, NULL);
	ASSERT_LE(0, old_mq);
	ASSERT_EQ(0, mq_unlink(mq_name));
	ASSERT_EQ(1, write(pipe_parent[1], ".", 1));
	ASSERT_EQ(1, read(pipe_child[0], &buf, 1));

	new_mq = mq_open(mq_name, O_RDWR);
	EXPECT_EQ(-1, new_mq);
	EXPECT_EQ(EPERM, errno);
	/* The descriptor for the unlinked queue must remain usable. */
	EXPECT_EQ(0, mq_getattr(old_mq, &attr));

	ASSERT_EQ(1, write(pipe_parent[1], ".", 1));
	ASSERT_EQ(child, waitpid(child, &status, 0));
	EXPECT_EQ(0, mq_close(old_mq));
	if (WIFSIGNALED(status) || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != EXIT_SUCCESS)
		_metadata->exit_code = KSFT_FAIL;
}

/*
 * A queue must retain its creator domain after the creator exits.  A process
 * in the parent domain and an unsandboxed process may open the stale queue,
 * whereas a process in a new sibling domain must not.
 */
TEST(open_queue_after_creator_exits)
{
	char mq_name[NAME_MAX], buf;
	int pipe_unscoped[2], status;
	pid_t creator, sibling, unscoped;
	mqd_t mq;

	drop_caps(_metadata);
	set_mq_name(mq_name, sizeof(mq_name));
	mq_unlink(mq_name);
	ASSERT_EQ(0, pipe2(pipe_unscoped, O_CLOEXEC));

	/* Forks before entering a domain to retain an unsandboxed process. */
	unscoped = fork();
	ASSERT_LE(0, unscoped);
	if (unscoped == 0) {
		EXPECT_EQ(0, close(pipe_unscoped[1]));
		ASSERT_EQ(1, read(pipe_unscoped[0], &buf, 1));
		mq = mq_open(mq_name, O_RDWR);
		EXPECT_LE(0, mq);
		if (mq >= 0)
			EXPECT_EQ(0, mq_close(mq));
		_exit(_metadata->exit_code);
		return;
	}
	EXPECT_EQ(0, close(pipe_unscoped[0]));

	/* This domain is the parent of the creator and sibling domains. */
	create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);
	creator = fork();
	ASSERT_LE(0, creator);
	if (creator == 0) {
		create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);
		mq = mq_open(mq_name, O_CREAT | O_EXCL | O_RDWR, 0600, NULL);
		ASSERT_LE(0, mq);
		EXPECT_EQ(0, mq_close(mq));
		_exit(_metadata->exit_code);
		return;
	}
	ASSERT_EQ(creator, waitpid(creator, &status, 0));
	ASSERT_EQ(1, WIFEXITED(status));
	ASSERT_EQ(EXIT_SUCCESS, WEXITSTATUS(status));

	/* The parent domain may access a queue created in its subdomain. */
	mq = mq_open(mq_name, O_RDWR);
	ASSERT_LE(0, mq);
	EXPECT_EQ(0, mq_close(mq));

	sibling = fork();
	ASSERT_LE(0, sibling);
	if (sibling == 0) {
		create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);
		mq = mq_open(mq_name, O_RDWR);
		EXPECT_EQ(-1, mq);
		EXPECT_EQ(EPERM, errno);
		_exit(_metadata->exit_code);
		return;
	}
	ASSERT_EQ(sibling, waitpid(sibling, &status, 0));
	ASSERT_EQ(1, WIFEXITED(status));
	EXPECT_EQ(EXIT_SUCCESS, WEXITSTATUS(status));

	/* A process without a Landlock domain is not restricted by the scope. */
	ASSERT_EQ(1, write(pipe_unscoped[1], ".", 1));
	EXPECT_EQ(0, close(pipe_unscoped[1]));
	ASSERT_EQ(unscoped, waitpid(unscoped, &status, 0));
	ASSERT_EQ(1, WIFEXITED(status));
	EXPECT_EQ(EXIT_SUCCESS, WEXITSTATUS(status));
	EXPECT_EQ(0, mq_unlink(mq_name));
}

/*
 * A child domain must not open a queue created by its parent domain, including
 * after the process that created the queue has exited.
 */
TEST(open_queue_from_child_after_creator_exits)
{
	char mq_name[NAME_MAX], buf, result;
	int pipe_ready[2], pipe_access[2], pipe_result[2], status;
	pid_t creator;

	drop_caps(_metadata);
	set_mq_name(mq_name, sizeof(mq_name));
	mq_unlink(mq_name);
	ASSERT_EQ(0, pipe2(pipe_ready, O_CLOEXEC));
	ASSERT_EQ(0, pipe2(pipe_access, O_CLOEXEC));
	ASSERT_EQ(0, pipe2(pipe_result, O_CLOEXEC));

	creator = fork();
	ASSERT_LE(0, creator);
	if (creator == 0) {
		pid_t manager;
		mqd_t mq;

		EXPECT_EQ(0, close(pipe_ready[1]));
		EXPECT_EQ(0, close(pipe_access[1]));
		EXPECT_EQ(0, close(pipe_result[0]));
		create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);
		mq = mq_open(mq_name, O_CREAT | O_EXCL | O_RDWR, 0600, NULL);
		ASSERT_LE(0, mq);
		EXPECT_EQ(0, mq_close(mq));

		manager = fork();
		ASSERT_LE(0, manager);
		if (manager == 0) {
			int child_status;
			pid_t child;

			/* Retains the creator domain until a child can be created. */
			ASSERT_EQ(1, write(pipe_result[1], ".", 1));
			ASSERT_EQ(1, read(pipe_access[0], &buf, 1));

			child = fork();
			ASSERT_LE(0, child);
			if (child == 0) {
				create_scoped_domain(
					_metadata,
					LANDLOCK_SCOPE_POSIX_MSG_QUEUE);
				mq = mq_open(mq_name, O_RDWR);
				if (mq == -1 && errno == EPERM)
					result = KSFT_PASS;
				else
					result = KSFT_FAIL;
				if (mq >= 0)
					EXPECT_EQ(0, mq_close(mq));
				_exit(result);
				return;
			}
			ASSERT_EQ(child, waitpid(child, &child_status, 0));
			if (WIFEXITED(child_status))
				result = WEXITSTATUS(child_status);
			else
				result = KSFT_FAIL;
			ASSERT_EQ(1, write(pipe_result[1], &result, 1));
			_exit(_metadata->exit_code);
			return;
		}

		/* Exits once the same-domain manager is ready. */
		ASSERT_EQ(1, read(pipe_ready[0], &buf, 1));
		_exit(_metadata->exit_code);
		return;
	}
	EXPECT_EQ(0, close(pipe_ready[0]));
	EXPECT_EQ(0, close(pipe_access[0]));
	EXPECT_EQ(0, close(pipe_result[1]));

	/* Relays the manager's ready notification to the creator. */
	ASSERT_EQ(1, read(pipe_result[0], &buf, 1));
	ASSERT_EQ(1, write(pipe_ready[1], ".", 1));
	ASSERT_EQ(creator, waitpid(creator, &status, 0));
	ASSERT_EQ(1, WIFEXITED(status));
	ASSERT_EQ(EXIT_SUCCESS, WEXITSTATUS(status));

	ASSERT_EQ(1, write(pipe_access[1], ".", 1));
	ASSERT_EQ(1, read(pipe_result[0], &result, 1));
	EXPECT_EQ(KSFT_PASS, result);
	EXPECT_EQ(0, mq_unlink(mq_name));
}

/*
 * Destroying an IPC namespace containing a queue tagged with a Landlock domain
 * must release both the queue object and its retained domain reference.
 */
TEST(posix_mqueue_ipc_namespace_lifetime)
{
	int status;
	pid_t child;

	child = fork();
	ASSERT_LE(0, child);
	if (child == 0) {
		char mq_name[NAME_MAX];
		mqd_t mq;

		if (unshare(CLONE_NEWIPC)) {
			if (errno == EPERM || errno == EINVAL)
				_exit(KSFT_SKIP);
			TH_LOG("Failed to create an IPC namespace: %s",
			       strerror(errno));
			_exit(KSFT_FAIL);
		}
		drop_caps(_metadata);
		create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);
		set_mq_name(mq_name, sizeof(mq_name));
		mq = mq_open(mq_name, O_CREAT | O_EXCL | O_RDWR, 0600, NULL);
		ASSERT_LE(0, mq);
		EXPECT_EQ(0, mq_close(mq));

		/* Exiting destroys the IPC namespace with the queue still linked. */
		_exit(_metadata->exit_code);
		return;
	}

	ASSERT_EQ(child, waitpid(child, &status, 0));
	ASSERT_EQ(1, WIFEXITED(status));
	if (WEXITSTATUS(status) == KSFT_SKIP)
		SKIP(return, "IPC namespaces are unavailable or not permitted");
	EXPECT_EQ(EXIT_SUCCESS, WEXITSTATUS(status));
}

/*
 * A process must always be able to open a queue it created within its own
 * domain, whatever the enforced scope is.
 */
TEST(create_and_open_same_domain)
{
	char mq_name[NAME_MAX];
	mqd_t mq_create, mq_open_again;

	drop_caps(_metadata);
	set_mq_name(mq_name, sizeof(mq_name));
	mq_unlink(mq_name);

	create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);

	mq_create = mq_open(mq_name, O_CREAT | O_RDWR, 0600, NULL);
	ASSERT_LE(0, mq_create);

	mq_open_again = mq_open(mq_name, O_RDWR);
	EXPECT_LE(0, mq_open_again);
	if (mq_open_again >= 0)
		EXPECT_EQ(0, mq_close(mq_open_again));

	EXPECT_EQ(0, mq_close(mq_create));
	EXPECT_EQ(0, mq_unlink(mq_name));
}

/*
 * Queue scoping and filesystem access must both allow an open.  A same-domain
 * queue is denied by READ_FILE, and an outside queue is denied by scoping.
 */
TEST(posix_mqueue_scope_with_read_file_denied)
{
	const struct landlock_ruleset_attr ruleset_attr = {
		.handled_access_fs = LANDLOCK_ACCESS_FS_READ_FILE,
		.scoped = LANDLOCK_SCOPE_POSIX_MSG_QUEUE,
	};
	char outside_name[NAME_MAX], inside_name[NAME_MAX];
	char file_path[] = "/tmp/landlock-mq-read-XXXXXX";
	mqd_t outside_mq, inside_mq, reopened_mq;
	int fd;

	drop_caps(_metadata);
	set_mq_name(outside_name, sizeof(outside_name));
	ASSERT_LT(0, snprintf(inside_name, sizeof(inside_name),
			      "/selftests-landlock-mq-inside-tid%d",
			      sys_gettid()));
	mq_unlink(outside_name);
	mq_unlink(inside_name);

	outside_mq =
		mq_open(outside_name, O_CREAT | O_EXCL | O_RDONLY, 0600, NULL);
	if (outside_mq < 0 && errno == ENOSYS)
		SKIP(return, "POSIX message queues are not supported");
	ASSERT_LE(0, outside_mq);

	fd = mkstemp(file_path);
	ASSERT_LE(0, fd);
	EXPECT_EQ(0, close(fd));
	fd = open(file_path, O_RDONLY | O_CLOEXEC);
	ASSERT_LE(0, fd);
	EXPECT_EQ(0, close(fd));

	drop_access_rights(_metadata, &ruleset_attr);

	fd = open(file_path, O_RDONLY | O_CLOEXEC);
	EXPECT_EQ(-1, fd);
	EXPECT_EQ(EACCES, errno);
	if (fd >= 0)
		EXPECT_EQ(0, close(fd));
	EXPECT_EQ(0, unlink(file_path));

	/* Create without requesting the denied READ_FILE access. */
	inside_mq =
		mq_open(inside_name, O_CREAT | O_EXCL | O_WRONLY, 0600, NULL);
	ASSERT_LE(0, inside_mq);
	reopened_mq = mq_open(inside_name, O_RDONLY);
	EXPECT_EQ(-1, reopened_mq);
	EXPECT_EQ(EACCES, errno);
	if (reopened_mq >= 0)
		EXPECT_EQ(0, mq_close(reopened_mq));

	reopened_mq = mq_open(outside_name, O_RDONLY);
	EXPECT_EQ(-1, reopened_mq);
	EXPECT_EQ(EPERM, errno);
	if (reopened_mq >= 0)
		EXPECT_EQ(0, mq_close(reopened_mq));

	EXPECT_EQ(0, mq_close(inside_mq));
	EXPECT_EQ(0, mq_close(outside_mq));
	EXPECT_EQ(0, mq_unlink(inside_name));
	EXPECT_EQ(0, mq_unlink(outside_name));
}

/* Granted filesystem access must still be subject to queue scoping. */
TEST(posix_mqueue_scope_with_read_file_allowed)
{
	const struct landlock_ruleset_attr ruleset_attr = {
		.handled_access_fs = LANDLOCK_ACCESS_FS_READ_FILE,
		.scoped = LANDLOCK_SCOPE_POSIX_MSG_QUEUE,
	};
	struct landlock_path_beneath_attr path_beneath = {
		.allowed_access = LANDLOCK_ACCESS_FS_READ_FILE,
	};
	char outside_name[NAME_MAX], inside_name[NAME_MAX], path[PATH_MAX];
	struct stat queue_stat, path_stat;
	mqd_t outside_mq, inside_mq, reopened_mq;
	int ruleset_fd, fd;

	drop_caps(_metadata);
	set_mq_name(outside_name, sizeof(outside_name));
	ASSERT_LT(0, snprintf(inside_name, sizeof(inside_name),
			      "/selftests-landlock-mq-inside-tid%d",
			      sys_gettid()));
	ASSERT_LT(0,
		  snprintf(path, sizeof(path), "/dev/mqueue%s", outside_name));
	mq_unlink(outside_name);
	mq_unlink(inside_name);
	outside_mq =
		mq_open(outside_name, O_CREAT | O_EXCL | O_RDONLY, 0600, NULL);
	if (outside_mq < 0 && errno == ENOSYS)
		SKIP(return, "POSIX message queues are not supported");
	ASSERT_LE(0, outside_mq);
	ASSERT_EQ(0, fstat(outside_mq, &queue_stat));
	if (stat(path, &path_stat) || queue_stat.st_dev != path_stat.st_dev ||
	    queue_stat.st_ino != path_stat.st_ino) {
		EXPECT_EQ(0, mq_close(outside_mq));
		EXPECT_EQ(0, mq_unlink(outside_name));
		SKIP(return, "/dev/mqueue does not expose this IPC namespace");
	}
	fd = open(path, O_RDONLY | O_CLOEXEC);
	ASSERT_LE(0, fd);
	EXPECT_EQ(0, close(fd));

	ruleset_fd =
		landlock_create_ruleset(&ruleset_attr, sizeof(ruleset_attr), 0);
	ASSERT_LE(0, ruleset_fd);
	path_beneath.parent_fd = open("/dev/mqueue", O_PATH | O_CLOEXEC);
	ASSERT_LE(0, path_beneath.parent_fd);
	ASSERT_EQ(0, landlock_add_rule(ruleset_fd, LANDLOCK_RULE_PATH_BENEATH,
				       &path_beneath, 0));
	EXPECT_EQ(0, close(path_beneath.parent_fd));
	enforce_ruleset(_metadata, ruleset_fd);
	EXPECT_EQ(0, close(ruleset_fd));

	inside_mq =
		mq_open(inside_name, O_CREAT | O_EXCL | O_RDONLY, 0600, NULL);
	ASSERT_LE(0, inside_mq);
	reopened_mq = mq_open(inside_name, O_RDONLY);
	EXPECT_LE(0, reopened_mq);
	if (reopened_mq >= 0)
		EXPECT_EQ(0, mq_close(reopened_mq));

	reopened_mq = mq_open(outside_name, O_RDONLY);
	EXPECT_EQ(-1, reopened_mq);
	EXPECT_EQ(EPERM, errno);
	if (reopened_mq >= 0)
		EXPECT_EQ(0, mq_close(reopened_mq));

	/* Filesystem permission does not override the outside queue's scope. */
	fd = open(path, O_RDONLY | O_CLOEXEC);
	EXPECT_EQ(-1, fd);
	EXPECT_EQ(EPERM, errno);
	if (fd >= 0)
		EXPECT_EQ(0, close(fd));

	ASSERT_LT(0,
		  snprintf(path, sizeof(path), "/dev/mqueue%s", inside_name));
	fd = open(path, O_RDONLY | O_CLOEXEC);
	EXPECT_LE(0, fd);
	if (fd >= 0)
		EXPECT_EQ(0, close(fd));

	EXPECT_EQ(0, mq_close(inside_mq));
	EXPECT_EQ(0, mq_close(outside_mq));
	EXPECT_EQ(0, mq_unlink(inside_name));
	EXPECT_EQ(0, mq_unlink(outside_name));
}

/* Both mq_open() and ordinary path-based opens must enforce queue scoping. */
TEST(posix_mqueue_path_open)
{
	char outside_name[NAME_MAX], inside_name[NAME_MAX];
	char outside_path[PATH_MAX], inside_path[PATH_MAX];
	struct stat queue_stat, path_stat;
	mqd_t outside_mq, inside_mq;
	int fd;

	drop_caps(_metadata);
	set_mq_name(outside_name, sizeof(outside_name));
	ASSERT_LT(0,
		  snprintf(inside_name, sizeof(inside_name),
			   "/selftests-landlock-mq-path-tid%d", sys_gettid()));
	ASSERT_LT(0, snprintf(outside_path, sizeof(outside_path),
			      "/dev/mqueue%s", outside_name));
	ASSERT_LT(0, snprintf(inside_path, sizeof(inside_path), "/dev/mqueue%s",
			      inside_name));
	mq_unlink(outside_name);
	mq_unlink(inside_name);
	outside_mq =
		mq_open(outside_name, O_CREAT | O_EXCL | O_RDWR, 0600, NULL);
	if (outside_mq < 0 && errno == ENOSYS)
		SKIP(return, "POSIX message queues are not supported");
	ASSERT_LE(0, outside_mq);
	ASSERT_EQ(0, fstat(outside_mq, &queue_stat));
	if (stat(outside_path, &path_stat) ||
	    queue_stat.st_dev != path_stat.st_dev ||
	    queue_stat.st_ino != path_stat.st_ino) {
		EXPECT_EQ(0, mq_close(outside_mq));
		EXPECT_EQ(0, mq_unlink(outside_name));
		SKIP(return, "/dev/mqueue does not expose this IPC namespace");
	}
	fd = open(outside_path, O_RDWR | O_CLOEXEC);
	ASSERT_LE(0, fd);
	EXPECT_EQ(0, close(fd));

	create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);
	fd = open(outside_path, O_RDWR | O_CLOEXEC);
	EXPECT_EQ(-1, fd);
	EXPECT_EQ(EPERM, errno);
	if (fd >= 0)
		EXPECT_EQ(0, close(fd));

	inside_mq = mq_open(inside_name, O_CREAT | O_EXCL | O_RDWR, 0600, NULL);
	ASSERT_LE(0, inside_mq);
	fd = open(inside_path, O_RDWR | O_CLOEXEC);
	ASSERT_LE(0, fd);
	EXPECT_EQ(0, close(fd));
	EXPECT_EQ(0, mq_close(inside_mq));
	EXPECT_EQ(0, mq_close(outside_mq));
	EXPECT_EQ(0, mq_unlink(inside_name));
	EXPECT_EQ(0, mq_unlink(outside_name));
}

FIXTURE(posix_mqueue_descriptor)
{
	char name[NAME_MAX];
	mqd_t mq;
};

FIXTURE_VARIANT(posix_mqueue_descriptor)
{
	bool pass_fd;
};

/* clang-format off */
FIXTURE_VARIANT_ADD(posix_mqueue_descriptor, inherited) {
	/* clang-format on */
	.pass_fd = false,
};

/* clang-format off */
FIXTURE_VARIANT_ADD(posix_mqueue_descriptor, passed) {
	/* clang-format on */
	.pass_fd = true,
};

FIXTURE_SETUP(posix_mqueue_descriptor)
{
	const struct mq_attr attr = {
		.mq_maxmsg = 1,
		.mq_msgsize = 1,
	};

	drop_caps(_metadata);
	set_mq_name(self->name, sizeof(self->name));
	mq_unlink(self->name);
	self->mq = mq_open(self->name, O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK,
			   0600, &attr);
	if (self->mq < 0 && errno == ENOSYS)
		SKIP(return, "POSIX message queues are not supported");
	ASSERT_LE(0, self->mq);
}

FIXTURE_TEARDOWN(posix_mqueue_descriptor)
{
	EXPECT_EQ(0, mq_close(self->mq));
	EXPECT_EQ(0, mq_unlink(self->name));
}

/* Existing descriptors remain usable even when reopening the queue is denied. */
TEST_F(posix_mqueue_descriptor, use_outside_queue)
{
	int sockets[2], status;
	char ready;
	pid_t child;

	ASSERT_EQ(0,
		  socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets));
	child = fork();
	ASSERT_LE(0, child);
	if (child == 0) {
		mqd_t mq = self->mq, reopened;
		char message;

		EXPECT_EQ(0, close(sockets[0]));
		/* Ensure the passed variant cannot use an inherited queue FD. */
		if (variant->pass_fd)
			ASSERT_EQ(0, mq_close(mq));
		create_scoped_domain(_metadata, LANDLOCK_SCOPE_POSIX_MSG_QUEUE);
		reopened = mq_open(self->name, O_RDWR);
		EXPECT_EQ(-1, reopened);
		EXPECT_EQ(EPERM, errno);
		if (reopened >= 0)
			EXPECT_EQ(0, mq_close(reopened));

		/* The parent sends the FD only after the child enters its scope. */
		ASSERT_EQ(1, write(sockets[1], ".", 1));
		if (variant->pass_fd) {
			mq = recv_fd(sockets[1]);
			ASSERT_LE(0, mq);
		}
		ASSERT_EQ(0, mq_send(mq, "q", 1, 0));
		ASSERT_EQ(1, mq_receive(mq, &message, sizeof(message), NULL));
		EXPECT_EQ('q', message);
		EXPECT_EQ(0, mq_close(mq));
		EXPECT_EQ(0, close(sockets[1]));
		_exit(_metadata->exit_code);
	}
	EXPECT_EQ(0, close(sockets[1]));
	ASSERT_EQ(1, read(sockets[0], &ready, 1));
	if (variant->pass_fd)
		ASSERT_EQ(0, send_fd(sockets[0], self->mq));
	EXPECT_EQ(0, close(sockets[0]));
	ASSERT_EQ(child, waitpid(child, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	EXPECT_EQ(EXIT_SUCCESS, WEXITSTATUS(status));
}

TEST_HARNESS_MAIN
