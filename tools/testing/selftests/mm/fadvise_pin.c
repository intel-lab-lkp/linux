// SPDX-License-Identifier: GPL-2.0

/**
 * @file
 *
 * @author Nabil S. Alramli
 */

/*
 * Test for POSIX_FADV_PIN / POSIX_FADV_UNPIN. The test opens two sets
 * of files, and launches a thread for each file to continuously run IO
 * operations. One set of files is pinned while the other is not. Optionally,
 * the test can allocate a variable sized buffer to induce memory pressure. At
 * the end of the test, the total number of IO operations is reported for each
 * set, therefore allowing us to compare the pinned vs. non-pinned set.
 *
 * Example command line, on a machine with 1GB of physical memory, consume
 * 512MB then run the test on all cores for 10 seconds using 4MB buffers.
 *
 * ./fadvise_pin \
 *   --num-threads $(nproc) \
 *   --io-buffer-size $((4*1024*1024)) \
 *   --timeout_s 10 \
 *   --writer-init-disable \
 *   --writer-disable \
 *   --consume $((512*1024*1024))
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <assert.h>
#include <getopt.h>
#include <linux/limits.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a)	(sizeof(a) / sizeof(a[0]))
#endif

#ifndef MIN
#define MIN(X, Y) ((X) < (Y) ? (X) : (Y))
#define MAX(X, Y) ((X) > (Y) ? (X) : (Y))
#endif

#define POSIX_FADV_PIN		8 /* Pin these pages.  */
#define POSIX_FADV_UNPIN	9 /* Unpin these pages.  */

#define LOG(level, fmt, ...) \
	do { \
		struct timespec ts = {0}; \
		char _time_str[24] = ""; \
		\
		(void)clock_gettime(CLOCK_REALTIME, &ts); \
		strftime(_time_str, sizeof(_time_str), "%Y-%m-%d %H:%M:%S", \
			gmtime(&ts.tv_sec)); \
		fprintf(stderr, "%5s %s.%03ld %16s:%-4d - " fmt "\n", \
			#level, _time_str, ts.tv_nsec / 1000000L, __FILE__, __LINE__, \
			##__VA_ARGS__); \
	} while (0)

static const struct timespec ts_100us = {0L, 100000L};
static const struct timespec ts_10ms = {0L, 10000000L};
static const struct timespec ts_100ms = {0L, 100000000L};
static const struct timespec ts_1s = {1L, 0L};

struct app_args {
	volatile uint8_t is_running;
	volatile size_t mem_free_cur;
	volatile size_t mem_avail_cur;
	char fpath_reg[PATH_MAX];
	char fpath_fadv[PATH_MAX];
	uint8_t file_tmp_disable;
	size_t pagesize;
	size_t io_buf_len;
	size_t io_buf_pages;
	uint8_t writer_init_disable;
	uint8_t writer_disable;
	uint8_t reader_disable;
	size_t consume_len;
};
static struct app_args global_args = {0};

struct thread_mem_allocator_args {
	void *buf;
	size_t buf_len;
};

static void *mem_allocator(void *arg)
{
	struct thread_mem_allocator_args *th_args = arg;
	void *buf_tmp = NULL;
	size_t i = 0;

	LOG(INFO, "%s - Enter", __func__);

	if (!th_args)
		goto mem_allocator_1;

	buf_tmp = calloc(global_args.pagesize, sizeof(uint8_t));
	if (!buf_tmp) {
		LOG(ERROR, "Failed to allocate memory");
		goto mem_allocator_1;
	}

	for (i = 0; i < th_args->buf_len; i += global_args.pagesize) {
		if (!global_args.is_running)
			break;

		memset(buf_tmp, (uint8_t)random(), global_args.pagesize);
		memcpy(th_args->buf + i, buf_tmp, MIN(th_args->buf_len - i,
		       global_args.pagesize));
	}

	LOG(INFO, "Allocated %zu Bytes of memory",
		th_args->buf_len);

mem_allocator_1:

	if (buf_tmp)
		free(buf_tmp);

	LOG(INFO, "%s - Exit ", __func__);
	return NULL;
}

struct thread_args {
	char fpath[PATH_MAX];
	char fd_name[PATH_MAX];
	uint8_t is_pinned;
	int main_fd;
	int writer_fd;
	uint64_t writer_ops;
	int reader_fd;
	uint64_t reader_ops;
};

static void *initial_writer(void *arg)
{
	static const char fmt[] = "%.*s/fadvise_%s_XXXXXX";
	struct thread_args *th_args = arg;
	uint8_t *buf = NULL;
	size_t  buf_pages = 1;
	size_t i = 0;
	int rc = 0;
	int fd = -1;

	snprintf(th_args->fd_name, sizeof(th_args->fd_name), fmt,
		 (int)(sizeof(th_args->fpath) - sizeof(fmt) - 1),
		 th_args->fpath, th_args->is_pinned ? "f" : "r");

	fd = mkstemp(th_args->fd_name);
	if (fd < 0) {
		LOG(ERROR, "Failed in mkstemp(%s), error %d:%s\n",
		    th_args->fd_name, errno, strerror(errno));
		goto initial_writer_1;
	}

	rc = ftruncate(fd, global_args.io_buf_len);
	if (rc != 0) {
		LOG(ERROR, "Failed in ftruncate(%s) failed, error %d:'%s'",
		    th_args->fd_name, errno, strerror(errno));
		goto initial_writer_1;
	}

	if (!global_args.writer_init_disable) {
		buf = calloc(global_args.pagesize * buf_pages, sizeof(uint8_t));
		if (!buf) {
			LOG(ERROR, "Failed to allocate memory");
			goto initial_writer_1;
		}

		LOG(INFO, "Writing file=%s fd=%d",
			th_args->fd_name, fd);
		for (i = 0; i < global_args.io_buf_pages; i++) {
			memset(buf, (uint8_t)random(), global_args.pagesize * buf_pages);
			lseek(fd, i * global_args.pagesize * buf_pages, SEEK_SET);
			write(fd, buf, global_args.pagesize * buf_pages);
		}
		fsync(fd);
	}

initial_writer_1:

	if (buf)
		free(buf);

	if (fd >= 0)
		close(fd);

	return NULL;
}

static void *writer(void *arg)
{
	uint8_t *buf = NULL;
	size_t  buf_pages = 1;
	size_t buf_pos = 0;
	uint8_t buf_value = 0;
	struct thread_args *th_args = arg;

	LOG(INFO, "%s - Enter", __func__);

	if (!th_args)
		goto writer_1;

	buf = calloc(global_args.pagesize * buf_pages, sizeof(uint8_t));
	if (!buf) {
		LOG(ERROR, "Failed to allocate memory");
		goto writer_1;
	}

	while (global_args.is_running) {
		buf_value++;
		memset(buf, buf_value, global_args.pagesize);
		buf_pos = ((size_t)random() % (global_args.io_buf_pages - buf_pages)) *
			  global_args.pagesize;
		lseek(th_args->writer_fd, buf_pos, SEEK_SET);
		write(th_args->writer_fd, buf, global_args.pagesize * buf_pages);
		th_args->writer_ops++;
		nanosleep(&ts_10ms, NULL);
	}

writer_1:

	if (buf)
		free(buf);

	LOG(INFO, "%s - Exit ", __func__);
	return NULL;
}

static void *reader(void *arg)
{
	struct thread_args *th_args = arg;
	uint8_t *buf = NULL;
	size_t  buf_pages = 1;
	size_t buf_pos = 0;

	LOG(INFO, "%s - Enter", __func__);

	if (!th_args)
		goto reader_1;

	buf = calloc(global_args.pagesize * buf_pages, sizeof(uint8_t));
	if (!buf) {
		LOG(ERROR, "Failed to allocate memory");
		goto reader_1;
	}

	while (global_args.is_running) {
		buf_pos = ((size_t)random() % (global_args.io_buf_pages - buf_pages)) *
			  global_args.pagesize;
		lseek(th_args->reader_fd, buf_pos, SEEK_SET);
		read(th_args->reader_fd, buf, global_args.pagesize * buf_pages);
		th_args->reader_ops++;
	}

reader_1:

	if (buf)
		free(buf);

	LOG(INFO, "%s - Exit ", __func__);
	return NULL;
}

static void signal_handler(int signum)
{
	if (signum == SIGINT || signum == SIGPIPE || signum == SIGTERM) {
		LOG(INFO, "%s - Signal %d received, preparing to exit...",
		    __func__, signum);
		global_args.is_running = UINT8_C(0);
	}
}

static struct option opts[] = {
	{"help",                   no_argument,       NULL, 0 },
	{"num-threads",            required_argument, NULL, 0 },
	{"io-buffer-size",         required_argument, NULL, 0 },
	{"timeout_s",              required_argument, NULL, 0 },
	{"fpath-reg",              required_argument, NULL, 0 },
	{"fpath-fadv",             required_argument, NULL, 0 },
	{"file-tmp-disable",       no_argument,       NULL, 0 },
	{"writer-init-disable",    no_argument,       NULL, 0 },
	{"writer-disable",         no_argument,       NULL, 0 },
	{"reader-disable",         no_argument,       NULL, 0 },
	{"consume",                required_argument, NULL, 0 },
	{NULL,                     0,                 NULL, 0 }
};

static char *opts_str[] = {
	"",
	"(default: 1) Number of concurrent tests to run",
	"(default: 2 * sysconf(_SC_PAGESIZE)) Size of IO buffer in bytes",
	"(default: 1) Timeout in seconds",
	"(default: current folder) Path to reg file",
	"(default: current folder) Path to fadvise file",
	"(default: enabled) Create tmp files in fpath-* and initialize them",
	"(default: enabled) Disable initialization writer",
	"(default: enabled) Disable writer",
	"(default: enabled) Disable reader",
	"(default: disabled) Allocate this set amount of memory",
	"",
};

static void log_usage(char *exe_name)
{
	size_t i = 0;

	fprintf(stderr, "Usage:\n");
	fprintf(stderr, "  %s\n", exe_name);

	for (i = 0 ; i < ARRAY_SIZE(opts) - 1; i++) {
		fprintf(stderr, "    --%s%s - %s\n",
			opts[i].name, opts[i].has_arg ? " <arg>" : "", opts_str[i]);
	}
}

int main(int argc, char *argv[])
{
	struct rlimit rlim = {0};
	int rc = 0;
	size_t i = 0;
	size_t num_threads = 1;
	struct thread_mem_allocator_args *th_args_mem_allocator = NULL;
	pthread_t *th_mem_allocator = NULL;
	struct thread_args *th_args_reg = NULL;
	pthread_t *th_initial_writers = NULL;
	pthread_t *th_writers_reg = NULL;
	pthread_t *th_readers_reg = NULL;
	uint64_t writer_reg_ops_total = 0;
	uint64_t reader_reg_ops_total = 0;
	struct thread_args *th_args_fadv = NULL;
	pthread_t *th_initial_writers_fadv = NULL;
	pthread_t *th_writers_fadv = NULL;
	pthread_t *th_readers_fadv = NULL;
	uint64_t writer_fadv_ops_total = 0;
	uint64_t reader_fadv_ops_total = 0;
	unsigned long timeout_s = 0LU;
	struct timespec ts_timeout = {0};
	struct stat fd_stat = {0};
	int fd_open_mode = O_RDWR;

	srandom(time(NULL));

	signal(SIGINT, signal_handler);
	signal(SIGFPE, signal_handler);
	signal(SIGTERM, signal_handler);

	rc = getrlimit(RLIMIT_NOFILE, &rlim);
	if (rc) {
		LOG(ERROR, "getrlimit failed, error %d:'%s'",
		    errno, strerror(errno));
		goto main_1;
	}
	rlim.rlim_cur = rlim.rlim_max;
	LOG(INFO, "Updating RLIMIT_NOFILE from %lu to %lu",
	    rlim.rlim_cur, rlim.rlim_max);
	rc = setrlimit(RLIMIT_NOFILE, &rlim);
	if (rc) {
		LOG(ERROR, "setrlimit failed, error %d:'%s'",
		    errno, strerror(errno));
		goto main_1;
	}

	global_args.is_running = UINT8_C(1);
	global_args.pagesize = sysconf(_SC_PAGESIZE);
	global_args.io_buf_len = 2 * global_args.pagesize;
	strncpy(global_args.fpath_reg, ".",
		sizeof(global_args.fpath_reg));
	strncpy(global_args.fpath_fadv, ".",
		sizeof(global_args.fpath_fadv));

	optind = 0;
	while (1) {
		int idx = 0;

		rc = getopt_long(argc, argv, "", opts, &idx);
		if (rc == -1)
			break;

		switch (rc) {
		case 0:
			switch (idx) {
			case 0:
				log_usage(argv[0]);
				return 0;

			case 1:
				num_threads = strtoul(optarg, NULL, 10);
				break;

			case 2:
				global_args.io_buf_len = strtoul(optarg, NULL, 10);
				if (global_args.io_buf_len < global_args.pagesize)
					global_args.io_buf_len = global_args.pagesize;
				break;

			case 3:
				timeout_s = strtoul(optarg, NULL, 10);
				break;

			case 4:
				strncpy(global_args.fpath_reg, optarg,
					sizeof(global_args.fpath_reg) - strlen(optarg));
				break;

			case 5:
				strncpy(global_args.fpath_fadv, optarg,
					sizeof(global_args.fpath_fadv) - strlen(optarg));
				break;

			case 6:
				global_args.file_tmp_disable = UINT8_C(1);
				global_args.writer_disable = UINT8_C(1);
				fd_open_mode = O_RDONLY;
				break;

			case 7:
				global_args.writer_init_disable = UINT8_C(1);
				break;

			case 8:
				global_args.writer_disable = UINT8_C(1);
				fd_open_mode = O_RDONLY;
				break;

			case 9:
				global_args.reader_disable = UINT8_C(1);
				break;

			case 10:
				global_args.consume_len = strtoul(optarg, NULL, 10);
				break;

			default:
				log_usage(argv[0]);
				break;
			}

			break;

		case '?':
			log_usage(argv[0]);
			goto main_1;

		default:
			log_usage(argv[0]);
			goto main_1;
		}
	}

	global_args.io_buf_pages = global_args.io_buf_len / global_args.pagesize;

	LOG(INFO, "Setting pagesize=%zu",
	    global_args.pagesize);

	LOG(INFO, "Setting io_buf_len=%zu",
	    global_args.io_buf_len);

	LOG(INFO, "Setting io_buf_pages=%zu",
	    global_args.io_buf_pages);

	if (global_args.consume_len) {
		th_args_mem_allocator = calloc(
			num_threads, sizeof(struct thread_args));
		if (!th_args_mem_allocator) {
			LOG(ERROR, "Failed to allocate memory");
			goto main_1;
		}
		for (i = 0; i < num_threads; i++) {
			th_args_mem_allocator[i].buf_len = global_args.consume_len / num_threads;
			th_args_mem_allocator[i].buf =
				calloc(th_args_mem_allocator[i].buf_len, sizeof(uint8_t));
			if (!th_args_mem_allocator[i].buf) {
				LOG(ERROR, "Failed to allocate memory");
				goto main_1;
			}
		}

		th_mem_allocator = calloc(num_threads, sizeof(pthread_t));
		if (!th_mem_allocator) {
			LOG(ERROR, "Failed to allocate memory");
			goto main_1;
		}

		for (i = 0; i < num_threads; i++) {
			rc = pthread_create(&th_mem_allocator[i],
				NULL, mem_allocator, &th_args_mem_allocator[i]);
			if (rc != 0) {
				LOG(ERROR, "Failed in pthread_create, error %d:'%s'",
				    errno, strerror(errno));
				goto main_1;
			}
		}

		if (clock_gettime(CLOCK_MONOTONIC, &ts_timeout) != 0) {
			LOG(ERROR, "clock_gettime() failed, error %d:'%s'",
			    errno, strerror(errno));
			goto main_1;
		}
		ts_timeout.tv_sec += timeout_s + 601L;

		for (i = 0; i < num_threads; i++) {
			rc = pthread_clockjoin_np(th_mem_allocator[i], NULL,
						  CLOCK_MONOTONIC, &ts_timeout);
			if (rc != 0) {
				LOG(WARN, "pthread_clockjoin_np(%lu) failed, error %d:'%s'",
				    th_mem_allocator[i], rc, strerror(rc));
				pthread_cancel(th_mem_allocator[i]);
			}
		}
	}

	th_args_reg = calloc(num_threads, sizeof(struct thread_args));
	if (!th_args_reg) {
		LOG(ERROR, "Failed to allocate memory");
		goto main_1;
	}
	for (i = 0; i < num_threads; i++) {
		strncpy(th_args_reg[i].fpath,
			global_args.fpath_reg,
			sizeof(th_args_reg[i].fpath));
		th_args_reg[i].main_fd = -1;
		th_args_reg[i].writer_fd = -1;
		th_args_reg[i].reader_fd = -1;
	}

	th_args_fadv = calloc(num_threads, sizeof(struct thread_args));
	if (!th_args_fadv) {
		LOG(ERROR, "Failed to allocate memory");
		goto main_1;
	}
	for (i = 0; i < num_threads; i++) {
		strncpy(th_args_fadv[i].fpath,
			global_args.fpath_fadv,
			sizeof(th_args_fadv[i].fpath));
		th_args_fadv[i].main_fd = -1;
		th_args_fadv[i].writer_fd = -1;
		th_args_fadv[i].reader_fd = -1;
		th_args_fadv[i].is_pinned = 1;
	}

	if (global_args.file_tmp_disable) {
		for (i = 0; i < num_threads; i++) {
			strncpy(th_args_reg[i].fd_name,
				global_args.fpath_reg,
				sizeof(th_args_reg[i].fd_name));
			strncpy(th_args_fadv[i].fd_name,
				global_args.fpath_fadv,
				sizeof(th_args_fadv[i].fd_name));
		}
	} else {
		th_initial_writers = calloc(num_threads, sizeof(pthread_t));
		if (!th_initial_writers) {
			LOG(ERROR, "Failed to allocate memory");
			goto main_1;
		}

		th_initial_writers_fadv = calloc(num_threads, sizeof(pthread_t));
		if (!th_initial_writers_fadv) {
			LOG(ERROR, "Failed to allocate memory");
			goto main_1;
		}

		for (i = 0; i < num_threads; i++) {
			rc = pthread_create(&th_initial_writers[i],
					    NULL, initial_writer, &th_args_reg[i]);
			if (rc != 0) {
				LOG(ERROR, "Failed in pthread_create, error %d:'%s'",
					errno, strerror(errno));
				goto main_1;
			}

			rc = pthread_create(&th_initial_writers_fadv[i],
				NULL, initial_writer, &th_args_fadv[i]);
			if (rc != 0) {
				LOG(ERROR, "Failed in pthread_create, error %d:'%s'",
				    errno, strerror(errno));
				goto main_1;
			}
		}

		if (clock_gettime(CLOCK_MONOTONIC, &ts_timeout) != 0) {
			LOG(ERROR, "clock_gettime() failed, error %d:'%s'",
			     errno, strerror(errno));
			goto main_1;
		}
		ts_timeout.tv_sec += timeout_s + 601L;

		for (i = 0; i < num_threads; i++) {
			rc = pthread_clockjoin_np(th_initial_writers[i], NULL,
						  CLOCK_MONOTONIC, &ts_timeout);
			if (rc != 0) {
				LOG(WARN, "pthread_clockjoin_np(%lu) failed, error %d:'%s'",
				    th_initial_writers[i], rc, strerror(rc));
				pthread_cancel(th_initial_writers[i]);
			}

			rc = pthread_clockjoin_np(th_initial_writers_fadv[i], NULL,
						  CLOCK_MONOTONIC, &ts_timeout);
			if (rc != 0) {
				LOG(WARN, "pthread_clockjoin_np(%lu) failed, error %d:'%s'",
				    th_initial_writers_fadv[i], rc, strerror(rc));
				pthread_cancel(th_initial_writers_fadv[i]);
			}
		}
	}

	for (i = 0; i < num_threads; i++) {
		th_args_reg[i].main_fd = open(th_args_reg[i].fd_name,
			fd_open_mode);
		if (th_args_reg[i].main_fd < 0) {
			LOG(ERROR, "Failed in open(%s), error %d:%s\n",
			    th_args_reg[i].fd_name,
			    errno, strerror(errno));
			goto main_1;
		}

		th_args_fadv[i].main_fd = open(th_args_fadv[i].fd_name,
			fd_open_mode);
		if (th_args_fadv[i].main_fd < 0) {
			LOG(ERROR, "Failed in open(%s), error %d:%s\n",
			    th_args_fadv[i].fd_name,
			    errno, strerror(errno));
			goto main_1;
		}
	}

	if (!global_args.writer_disable) {
		th_writers_reg = calloc(num_threads, sizeof(pthread_t));
		if (!th_writers_reg) {
			LOG(ERROR, "Failed to allocate memory");
			goto main_1;
		}

		for (i = 0; i < num_threads; i++) {
			th_args_reg[i].writer_fd = dup(th_args_reg[i].main_fd);
			if (th_args_reg[i].writer_fd < 0) {
				LOG(ERROR, "Failed in dup, error %d:%s\n",
				    errno, strerror(errno));
				goto main_1;
			}
		}

		th_writers_fadv = calloc(num_threads, sizeof(pthread_t));
		if (!th_writers_fadv) {
			LOG(ERROR, "Failed to allocate memory");
			goto main_1;
		}

		for (i = 0; i < num_threads; i++) {
			th_args_fadv[i].writer_fd = dup(th_args_fadv[i].main_fd);
			if (th_args_fadv[i].writer_fd < 0) {
				LOG(ERROR, "Failed in dup, error %d:%s\n",
				    errno, strerror(errno));
				goto main_1;
			}

			rc = posix_fadvise(th_args_fadv[i].writer_fd, 0,
					   global_args.io_buf_len, POSIX_FADV_PIN);
			if (rc)
				LOG(ERROR, "Failed in posix_fadvise(%d), error %d:%s\n",
				    th_args_fadv[i].writer_fd, errno, strerror(errno));
		}
	}

	if (!global_args.writer_disable) {
		for (i = 0; i < num_threads; i++) {
			rc = pthread_create(&th_writers_reg[i], NULL,
					    writer, &th_args_reg[i]);
			if (rc != 0) {
				LOG(ERROR, "Failed in pthread_create, error %d:'%s'",
				    errno, strerror(errno));
				goto main_1;
			}

			rc = pthread_create(&th_writers_fadv[i], NULL,
					    writer, &th_args_fadv[i]);
			if (rc != 0) {
				LOG(ERROR, "Failed in pthread_create, error %d:'%s'",
				    errno, strerror(errno));
				goto main_1;
			}
		}

		nanosleep(&ts_100us, NULL);
	}

	if (!global_args.reader_disable) {
		th_readers_reg = calloc(num_threads, sizeof(pthread_t));
		if (!th_readers_reg) {
			LOG(ERROR, "Failed to allocate memory");
			goto main_1;
		}

		for (i = 0; i < num_threads; i++) {
			th_args_reg[i].reader_fd = dup(th_args_reg[i].main_fd);
			if (th_args_reg[i].reader_fd < 0) {
				LOG(ERROR, "Failed in dup, error %d:%s\n",
				    errno, strerror(errno));
				goto main_1;
			}
		}

		th_readers_fadv = calloc(num_threads, sizeof(pthread_t));
		if (!th_readers_fadv) {
			LOG(ERROR, "Failed to allocate memory");
			goto main_1;
		}

		for (i = 0; i < num_threads; i++) {
			th_args_fadv[i].reader_fd = dup(th_args_fadv[i].main_fd);
			if (th_args_fadv[i].reader_fd < 0) {
				LOG(ERROR, "Failed in dup, error %d:%s\n",
				    errno, strerror(errno));
				goto main_1;
			}

			rc = posix_fadvise(th_args_fadv[i].reader_fd, 0,
					   global_args.io_buf_len, POSIX_FADV_PIN);
			if (rc)
				LOG(ERROR, "Failed in posix_fadvise(%d), error %d:%s\n",
				    th_args_fadv[i].reader_fd, errno, strerror(errno));
		}
	}

	if (!global_args.reader_disable) {
		for (i = 0; i < num_threads; i++) {
			rc = pthread_create(&th_readers_reg[i], NULL,
					    reader, &th_args_reg[i]);
			if (rc != 0) {
				LOG(ERROR, "Failed in pthread_create, error %d:'%s'",
				    errno, strerror(errno));
				goto main_1;
			}

			rc = pthread_create(&th_readers_fadv[i], NULL,
					    reader, &th_args_fadv[i]);
			if (rc != 0) {
				LOG(ERROR, "Failed in pthread_create, error %d:'%s'",
				    errno, strerror(errno));
				goto main_1;
			}
		}

		nanosleep(&ts_100us, NULL);
	}

	LOG(INFO, "The test is starting now");

	if (clock_gettime(CLOCK_MONOTONIC, &ts_timeout) != 0) {
		LOG(ERROR, "clock_gettime() failed, error %d:'%s'",
		    errno, strerror(errno));
		goto main_1;
	}
	ts_timeout.tv_sec += timeout_s + 1L;

	while (global_args.is_running) {
		long time_diff = 0L;
		struct timespec ts_cur = {0};

		if (clock_gettime(CLOCK_MONOTONIC, &ts_cur) != 0) {
			LOG(WARN, "clock_gettime() failed, error %d:'%s'",
			    errno, strerror(errno));
			continue;
		}

		time_diff = 1000000000L * (ts_timeout.tv_sec - ts_cur.tv_sec) +
			    ts_timeout.tv_nsec - ts_cur.tv_nsec;

		if (time_diff <= 0L) {
			LOG(INFO, "The timeout period has elapsed");
			break;
		}
	}

main_1:

	global_args.is_running = UINT8_C(0);

	nanosleep(&ts_100us, NULL);

	if (clock_gettime(CLOCK_MONOTONIC, &ts_timeout) != 0) {
		LOG(ERROR, "clock_gettime() failed, error %d:'%s'",
		    errno, strerror(errno));
		goto main_1;
	}
	ts_timeout.tv_sec += timeout_s + 1L;

	if (th_readers_reg) {
		for (i = 0; i < num_threads; i++) {
			if (th_readers_reg[i]) {
				rc = pthread_clockjoin_np(th_readers_reg[i],
							  NULL, CLOCK_MONOTONIC, &ts_timeout);
				if (rc != 0) {
					LOG(WARN, "pthread_clockjoin_np(%lu) failed, error %d:'%s'",
					    th_readers_reg[i], rc, strerror(rc));
					pthread_cancel(th_readers_reg[i]);
				}
			}
		}

		free(th_readers_reg);
	}

	if (th_readers_fadv) {
		for (i = 0; i < num_threads; i++) {
			if (th_readers_fadv[i]) {
				rc = pthread_clockjoin_np(th_readers_fadv[i],
							  NULL, CLOCK_MONOTONIC, &ts_timeout);
				if (rc != 0) {
					LOG(WARN, "pthread_clockjoin_np(%lu) failed, error %d:'%s'",
					    th_readers_fadv[i], rc, strerror(rc));
					pthread_cancel(th_readers_fadv[i]);
				}
			}
		}

		free(th_readers_fadv);
	}

	nanosleep(&ts_100us, NULL);

	if (th_mem_allocator)
		free(th_mem_allocator);

	if (th_args_mem_allocator) {
		for (i = 0; i < num_threads; i++) {
			if (th_args_mem_allocator[i].buf)
				free(th_args_mem_allocator[i].buf);
		}

		free(th_args_mem_allocator);
	}

	if (th_initial_writers)
		free(th_initial_writers);

	if (th_initial_writers_fadv)
		free(th_initial_writers_fadv);

	if (th_writers_reg) {
		for (i = 0; i < num_threads; i++) {
			if (th_writers_reg[i]) {
				rc = pthread_clockjoin_np(th_writers_reg[i], NULL,
							  CLOCK_MONOTONIC, &ts_timeout);
				if (rc != 0) {
					LOG(WARN, "pthread_clockjoin_np(%lu) failed, error %d:'%s'",
					    th_writers_reg[i], rc, strerror(rc));
					pthread_cancel(th_writers_reg[i]);
				}
			}
		}

		free(th_writers_reg);
	}

	if (th_writers_fadv) {
		for (i = 0; i < num_threads; i++) {
			if (th_writers_fadv[i]) {
				rc = pthread_clockjoin_np(th_writers_fadv[i], NULL,
							  CLOCK_MONOTONIC, &ts_timeout);
				if (rc != 0) {
					LOG(WARN, "pthread_clockjoin_np(%lu) failed, error %d:'%s'",
					    th_writers_fadv[i], rc, strerror(rc));
					pthread_cancel(th_writers_fadv[i]);
				}
			}
		}

		free(th_writers_fadv);
	}

	if (th_args_reg) {
		for (i = 0; i < num_threads; i++) {
			if (th_args_reg[i].main_fd >= 0)
				close(th_args_reg[i].main_fd);

			if (th_args_reg[i].writer_fd >= 0)
				close(th_args_reg[i].writer_fd);

			if (th_args_reg[i].reader_fd >= 0)
				close(th_args_reg[i].reader_fd);

			if (!global_args.file_tmp_disable) {
				rc = stat(th_args_reg[i].fd_name, &fd_stat);
				if (rc != 0) {
					LOG(WARN, "stat(%s) failed, error %d:'%s'",
					    th_args_reg[i].fd_name, errno, strerror(errno));
				}
				LOG(INFO, "Deleting file=%s with size=%zu",
				    th_args_reg[i].fd_name, fd_stat.st_size);
				unlink(th_args_reg[i].fd_name);
			}

			writer_reg_ops_total += th_args_reg[i].writer_ops;
			reader_reg_ops_total += th_args_reg[i].reader_ops;
		}

		free(th_args_reg);
	}

	if (th_args_fadv) {
		for (i = 0; i < num_threads; i++) {
			if (th_args_fadv[i].main_fd >= 0)
				close(th_args_fadv[i].main_fd);

			if (th_args_fadv[i].writer_fd >= 0) {
				rc = posix_fadvise(th_args_fadv[i].writer_fd, 0,
						   global_args.io_buf_len, POSIX_FADV_UNPIN);
				if (rc)
					LOG(ERROR, "Failed in posix_fadvise(%d), error %d:%s\n",
					    th_args_fadv[i].writer_fd, errno, strerror(errno));

				close(th_args_fadv[i].writer_fd);
			}

			if (th_args_fadv[i].reader_fd >= 0) {
				rc = posix_fadvise(th_args_fadv[i].reader_fd, 0,
						   global_args.io_buf_len, POSIX_FADV_UNPIN);
				if (rc)
					LOG(ERROR, "Failed in posix_fadvise(%d), error %d:%s\n",
					    th_args_fadv[i].reader_fd, errno, strerror(errno));

				close(th_args_fadv[i].reader_fd);
			}

			if (!global_args.file_tmp_disable) {
				rc = stat(th_args_fadv[i].fd_name, &fd_stat);
				if (rc != 0) {
					LOG(WARN, "stat(%s) failed, error %d:'%s'",
					    th_args_fadv[i].fd_name, errno, strerror(errno));
				}
				LOG(INFO, "Deleting file=%s with size=%zu",
				    th_args_fadv[i].fd_name, fd_stat.st_size);
				unlink(th_args_fadv[i].fd_name);
			}

			writer_fadv_ops_total += th_args_fadv[i].writer_ops;
			reader_fadv_ops_total += th_args_fadv[i].reader_ops;
		}

		free(th_args_fadv);
	}

	LOG(INFO, "regular  writer_ops=%12lu reader_ops=%12lu",
	    writer_reg_ops_total, reader_reg_ops_total);
	LOG(INFO, "fadv     writer_ops=%12lu reader_ops=%12lu",
	    writer_fadv_ops_total, reader_fadv_ops_total);

	if (!global_args.reader_disable)
		assert(reader_fadv_ops_total > reader_reg_ops_total);

	return 0;
}
