// SPDX-License-Identifier: GPL-2.0-only
/*
 * scg_pipe_hint_user.c -- load, attach and report the pipe-hint policy
 *
 * usage: scg_pipe_hint [seconds] [object]
 *
 * Attaches every program in the object, keeps it loaded for the given number
 * of seconds or until SIGINT/SIGTERM, and prints the counters once a second.
 * A final line is printed on the way out so a harness can read the totals
 * from the log without parsing the per-second samples.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>

/* Must match struct hint_stats in scg_pipe_hint.bpf.c. */
struct hint_stats {
	__u64 accepted;
	__u64 skipped;
	__u64 slots_full;
	__u64 new_pipes;
};

/* Must match struct hint_metrics in scg_pipe_hint.bpf.c. */
struct hint_metrics {
	__u64 write_calls;
	__u64 read_calls;
	__u64 read_noop;
	__u64 submits;
};

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static int ncpus;

/* Per-CPU array values are padded to 8 bytes each. */
#define PERCPU_STRIDE	((sizeof(struct hint_metrics) + 7) & ~7UL)

/* Sum a per-CPU array's single element across all CPUs. */
static int sum_percpu(int fd, struct hint_metrics *out)
{
	size_t sz = PERCPU_STRIDE * (size_t)ncpus;
	void *buf = calloc(1, sz);
	__u32 zero = 0;
	int cpu;

	if (!buf)
		return -1;
	if (bpf_map_lookup_elem(fd, &zero, buf)) {
		free(buf);
		return -1;
	}
	memset(out, 0, sizeof(*out));
	for (cpu = 0; cpu < ncpus; cpu++) {
		struct hint_metrics *m =
			(void *)((char *)buf + (size_t)cpu * PERCPU_STRIDE);

		out->write_calls += m->write_calls;
		out->read_calls  += m->read_calls;
		out->read_noop   += m->read_noop;
		out->submits     += m->submits;
	}
	free(buf);
	return 0;
}

static void report(int stats_fd, int metrics_fd, __u32 stats_val_sz)
{
	struct hint_metrics mt;
	struct hint_stats st;
	__u32 zero = 0;

	memset(&st, 0, sizeof(st));
	if (stats_fd >= 0 && stats_val_sz &&
	    !bpf_map_lookup_elem(stats_fd, &zero, &st))
		printf("hints accepted=%llu skipped=%llu "
		       "slots_full=%llu new_pipes=%llu\n",
		       (unsigned long long)st.accepted,
		       (unsigned long long)st.skipped,
		       (unsigned long long)(stats_val_sz > 2 * sizeof(__u64) ?
					    st.slots_full : 0),
		       (unsigned long long)(stats_val_sz > 3 * sizeof(__u64) ?
					    st.new_pipes : 0));
	fflush(stdout);

	if (metrics_fd >= 0 && !sum_percpu(metrics_fd, &mt))
		printf("calls write=%llu read=%llu noop=%llu submits=%llu\n",
		       (unsigned long long)mt.write_calls,
		       (unsigned long long)mt.read_calls,
		       (unsigned long long)mt.read_noop,
		       (unsigned long long)mt.submits);
	fflush(stdout);
}

int main(int argc, char **argv)
{
	const char *file = argc > 2 ? argv[2] : "scg_pipe_hint.bpf.o";
	int seconds = argc > 1 ? atoi(argv[1]) : 30;
	struct bpf_object *obj;
	struct bpf_program *prog;
	struct bpf_link **links;
	int nlinks, i, attached = 0;
	struct bpf_map *stats, *metrics;
	int stats_fd = -1, metrics_fd = -1;
	__u32 stats_val_sz = 0;
	long err;

	ncpus = libbpf_num_possible_cpus();
	if (ncpus < 1) {
		fprintf(stderr, "scg_pipe_hint: cannot count CPUs: %d\n", ncpus);
		return 1;
	}

	obj = bpf_object__open_file(file, NULL);
	err = libbpf_get_error(obj);
	if (err) {
		fprintf(stderr, "scg_pipe_hint: cannot open %s: %ld\n", file, err);
		return 1;
	}
	err = bpf_object__load(obj);
	if (err) {
		fprintf(stderr, "scg_pipe_hint: verifier rejected the object: %ld\n",
			err);
		bpf_object__close(obj);
		return 1;
	}

	/* Links are owned by the loader, not by the object. */
	nlinks = 0;
	bpf_object__for_each_program(prog, obj)
		nlinks++;
	if (!nlinks) {
		fprintf(stderr, "scg_pipe_hint: %s has no programs\n", file);
		bpf_object__close(obj);
		return 1;
	}

	links = calloc(nlinks, sizeof(*links));
	if (!links) {
		fprintf(stderr, "scg_pipe_hint: out of memory\n");
		bpf_object__close(obj);
		return 1;
	}

	bpf_object__for_each_program(prog, obj) {
		struct bpf_link *link = bpf_program__attach(prog);

		err = libbpf_get_error(link);
		if (err) {
			fprintf(stderr, "scg_pipe_hint: cannot attach %s: %ld\n",
				bpf_program__name(prog), err);
			goto out_destroy;
		}
		links[attached++] = link;
		fprintf(stderr, "scg_pipe_hint: attached %s\n",
			bpf_program__name(prog));
	}

	stats = bpf_object__find_map_by_name(obj, "stats");
	metrics = bpf_object__find_map_by_name(obj, "metrics");
	if (stats) {
		stats_fd = bpf_map__fd(stats);
		stats_val_sz = bpf_map__value_size(stats);
	}
	if (metrics)
		metrics_fd = bpf_map__fd(metrics);
	if (stats_fd < 0)
		fprintf(stderr, "scg_pipe_hint: no stats map, running blind\n");

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);

	if (seconds > 0)
		fprintf(stderr, "scg_pipe_hint: running for %ds\n", seconds);
	else if (seconds == 0)
		fprintf(stderr, "scg_pipe_hint: running\n");

	for (i = 0; (i < seconds || seconds <= 0) && !stop; i++) {
		report(stats_fd, metrics_fd, stats_val_sz);
		sleep(1);
	}

	printf("FINAL ");
	report(stats_fd, metrics_fd, stats_val_sz);

	for (i = 0; i < attached; i++)
		bpf_link__destroy(links[i]);
	free(links);
	bpf_object__close(obj);
	return 0;

out_destroy:
	for (i = 0; i < attached; i++)
		bpf_link__destroy(links[i]);
	free(links);
	bpf_object__close(obj);
	return 1;
}
