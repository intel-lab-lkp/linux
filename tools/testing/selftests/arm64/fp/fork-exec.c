// SPDX-License-Identifier: GPL-2.0-only
/*
 * Fork, exec the program named on the command line and exit with its
 * status, so a test can read state two exec() generations down.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>

int main(int argc, char **argv)
{
	pid_t child;
	int status;

	if (argc != 2) {
		fprintf(stderr, "usage: %s program\n", argv[0]);
		return EXIT_FAILURE;
	}

	child = fork();
	if (child == -1) {
		fprintf(stderr, "fork() failed: %d (%s)\n",
			errno, strerror(errno));
		return EXIT_FAILURE;
	}

	if (child == 0) {
		execl(argv[1], argv[1], NULL);
		fprintf(stderr, "execl(%s) failed: %d (%s)\n",
			argv[1], errno, strerror(errno));
		_exit(EXIT_FAILURE);
	}

	if (waitpid(child, &status, 0) != child || !WIFEXITED(status))
		return EXIT_FAILURE;

	return WEXITSTATUS(status);
}
