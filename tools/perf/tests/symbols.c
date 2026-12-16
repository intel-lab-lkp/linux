// SPDX-License-Identifier: GPL-2.0
#include <linux/compiler.h>
#include <linux/list.h>
#include <linux/string.h>
#include <linux/zalloc.h>
#include <sys/mman.h>
#include <elf.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "annotate.h"
#include "debug.h"
#include "dso.h"
#include "env.h"
#include "machine.h"
#include "session.h"
#include "srcline.h"
#include "thread.h"
#include "symbol.h"
#include "map.h"
#include "map_symbol.h"
#include "util.h"
#include "vdso.h"
#include "tests.h"

struct test_info {
	struct perf_env host_env;
	struct machine *machine;
	struct thread *thread;
};

static int init_test_info(struct test_info *ti)
{
	perf_env__init(&ti->host_env);
	ti->machine = machine__new_host(&ti->host_env);
	if (!ti->machine) {
		pr_debug("machine__new_host() failed!\n");
		perf_env__exit(&ti->host_env);
		return TEST_FAIL;
	}

	/* Create a dummy thread */
	ti->thread = machine__findnew_thread(ti->machine, 100, 100);
	if (!ti->thread) {
		pr_debug("machine__findnew_thread() failed!\n");
		perf_env__exit(&ti->host_env);
		return TEST_FAIL;
	}

	return TEST_OK;
}

static void exit_test_info(struct test_info *ti)
{
	thread__put(ti->thread);
	machine__delete(ti->machine);
	perf_env__exit(&ti->host_env);
}

struct dso_map {
	struct dso *dso;
	struct map *map;
};

static int find_map_cb(struct map *map, void *d)
{
	struct dso_map *data = d;

	if (map__dso(map) != data->dso)
		return 0;
	data->map = map;
	return 1;
}

static struct map *find_module_map(struct machine *machine, struct dso *dso)
{
	struct dso_map data = { .dso = dso };

	machine__for_each_kernel_map(machine, find_map_cb, &data);

	return data.map;
}

static void get_test_dso_filename(char *filename, size_t max_sz)
{
	if (dso_to_test)
		strlcpy(filename, dso_to_test, max_sz);
	else
		perf_exe(filename, max_sz);
}

static int create_map(struct test_info *ti, char *filename, struct map **map_p)
{
	struct dso *dso = machine__findnew_dso(ti->machine, filename);

	/*
	 * If 'filename' matches a current kernel module, must use a kernel
	 * map. Find the one that already exists.
	 */
	if (dso && dso__kernel(dso) != DSO_SPACE__USER) {
		*map_p = find_module_map(ti->machine, dso);
		dso__put(dso);
		if (!*map_p) {
			pr_debug("Failed to find map for current kernel module %s",
				 filename);
			return TEST_FAIL;
		}
		map__get(*map_p);
		return TEST_OK;
	}

	dso__put(dso);

	/* Create a dummy map at 0x100000 */
	*map_p = map__new(ti->machine, 0x100000, 0xffffffff, 0, &dso_id_empty,
			  PROT_EXEC, /*flags=*/0, filename, ti->thread);
	if (!*map_p) {
		pr_debug("Failed to create map!");
		return TEST_FAIL;
	}

	return TEST_OK;
}

struct test_dso_args {
	struct symbol *last_sym;
	int ret;
};

static int test_dso_cb(struct symbol *sym, void *data)
{
	struct test_dso_args *args = data;
	struct symbol *last_sym = args->last_sym;

	if (symbol__type(sym) != STT_FUNC && symbol__type(sym) != STT_GNU_IFUNC)
		return 0;

	/* Check for overlapping function symbols */
	if (last_sym && sym->start < last_sym->end) {
		pr_debug("Overlapping symbols:\n");
		symbol__fprintf(last_sym, stderr);
		symbol__fprintf(sym, stderr);
		args->ret = TEST_FAIL;
	}
	/* Check for zero-length function symbol */
	if (sym->start == sym->end) {
		pr_debug("Zero-length symbol:\n");
		symbol__fprintf(sym, stderr);
		args->ret = TEST_FAIL;
	}
	args->last_sym = sym;
	return 0;
}

static int test_dso(struct dso *dso)
{
	struct test_dso_args args = {
		.last_sym = NULL,
		.ret = TEST_OK,
	};

	/* dso__fprintf() prints all the symbols */
	if (verbose > 1)
		dso__fprintf(dso, stderr);

	dso__for_each_symbol(dso, test_dso_cb, &args);

	return args.ret;
}

static int subdivided_dso_cb(struct dso *dso, struct machine *machine __maybe_unused, void *d)
{
	struct dso *text_dso = d;

	if (dso != text_dso && strstarts(dso__short_name(dso), dso__short_name(text_dso)))
		if (test_dso(dso) != TEST_OK)
			return -1;

	return 0;
}

static int process_subdivided_dso(struct machine *machine, struct dso *dso)
{
	int ret;

	ret = machine__for_each_dso(machine, subdivided_dso_cb, dso);

	return ret < 0 ? TEST_FAIL : TEST_OK;
}

static int noop_visit_cb(struct symbol *sym __maybe_unused, void *data __maybe_unused)
{
	return 0;
}

static int test_symbols_shrink(void)
	__context_unsafe(/* single-threaded white-box test */)
{
	struct symbols symbols;
	struct symbol *sym1, *sym2, *sym3;
	int ret = TEST_FAIL;

	symbols__init(&symbols);

	sym1 = symbol__new(0x100, 0x50, STB_GLOBAL, STT_FUNC, "sym1");
	sym2 = symbol__new(0x200, 0x50, STB_GLOBAL, STT_FUNC, "sym2");
	sym3 = symbol__new(0x300, 0x50, STB_GLOBAL, STT_FUNC, "sym3");
	if (!sym1 || !sym2 || !sym3) {
		symbol__delete(sym1);
		symbol__delete(sym2);
		symbol__delete(sym3);
		goto out;
	}

	symbols__insert(&symbols, sym1);
	symbols__insert(&symbols, sym2);
	symbols__insert(&symbols, sym3);
	symbols__visit_by_name(&symbols, noop_visit_cb, NULL);
	if (!symbols.symbols_by_name || symbols.allocated <= symbols.cnt) {
		pr_debug("Expected populated symbols_by_name and excess capacity!\n");
		goto out;
	}

	/*
	 * First shrink: reclaims symbols_by_name and trims excess capacity in
	 * symbols.symbols while keeping all 3 symbols intact.
	 */
	if (symbols__shrink(&symbols) != 2 || symbols.cnt != 3 ||
	    symbols.allocated != 3 || symbols.symbols_by_name != NULL) {
		pr_debug("First symbols__shrink failed (cnt=%u, allocated=%u)!\n",
			 symbols.cnt, symbols.allocated);
		goto out;
	}

	/*
	 * Second shrink with no symbols_by_name and no excess capacity is a no-op.
	 */
	if (symbols__shrink(&symbols) != 0 || symbols.cnt != 3) {
		pr_debug("Second symbols__shrink failed (cnt=%u)!\n", symbols.cnt);
		goto out;
	}

	/*
	 * Verify symbols__try_delete_unannotated() skips deletion when any
	 * symbol has an entry in the annotations hashmap and deletes all
	 * symbols once unannotated.
	 */
	if (!symbol__annotation(sym1) || !symbol__annotated(sym1)) {
		pr_debug("symbol__annotation(sym1) failed!\n");
		goto out;
	}
	if (symbols__try_delete_unannotated(&symbols, NULL, NULL) || symbols.cnt != 3) {
		pr_debug("symbols__try_delete_unannotated deleted annotated table!\n");
		goto out;
	}
	symbol__annotation_delete(sym1);
	if (symbol__annotated(sym1) ||
	    !symbols__try_delete_unannotated(&symbols, NULL, NULL) ||
	    symbols.cnt != 0) {
		pr_debug("symbols__try_delete_unannotated failed after clearing annotation!\n");
		goto out;
	}

	ret = TEST_OK;
out:
	symbols__exit(&symbols);
	return ret;
}

static int test_dsos_shrink(void)
	__context_unsafe(/* single-threaded white-box test */)
{
	struct dsos dsos;
	struct dso *dso1 = NULL, *dso2 = NULL, *vdso = NULL;
	struct dso *hit_dso = NULL, *kern_dso = NULL, *bid_dso = NULL, *ann_dso = NULL;
	struct symbol *ann_sym = NULL;
	int ret = TEST_FAIL;

	dsos__init(&dsos);

	dso1 = dsos__findnew_id(&dsos, "/tmp/perf_test_dso1", NULL);
	dso2 = dsos__findnew_id(&dsos, "/tmp/perf_test_dso2", NULL);
	vdso = dsos__findnew_id(&dsos, DSO__NAME_VDSO, NULL);
	hit_dso = dsos__findnew_id(&dsos, "/tmp/perf_test_dso_hit", NULL);
	kern_dso = dsos__findnew_id(&dsos, "/tmp/perf_test_dso_kern", NULL);
	bid_dso = dsos__findnew_id(&dsos, "/tmp/perf_test_dso_bid", NULL);
	ann_dso = dsos__findnew_id(&dsos, "/tmp/perf_test_dso_ann", NULL);
	if (!dso1 || !dso2 || !vdso || !hit_dso || !kern_dso || !bid_dso || !ann_dso)
		goto out_put_all;

	dso__set_hit(hit_dso);
	dso__set_kernel(kern_dso, DSO_SPACE__KERNEL);
	dso__set_header_build_id(bid_dso, true);

	dso__set_binary_type(ann_dso, DSO_BINARY_TYPE__SYSTEM_PATH_DSO);
	dso__set_symtab_type(ann_dso, DSO_BINARY_TYPE__SYSTEM_PATH_DSO);
	dso__set_loaded(ann_dso);
	ann_sym = symbol__new(0x1000, 0x100, STB_GLOBAL, STT_FUNC, "ann_sym");
	if (!ann_sym || !symbol__annotation(ann_sym)) {
		symbol__delete(ann_sym);
		goto out_put_all;
	}
	symbols__insert(dso__symbols(ann_dso), ann_sym);

	/*
	 * Keep the caller's active reference on dso1; drop caller references on
	 * all other DSOs so only dsos holds them (refcnt == 1).
	 */
	dso__zput(dso2);
	dso__zput(vdso);
	dso__zput(hit_dso);
	dso__zput(kern_dso);
	dso__zput(bid_dso);
	dso__zput(ann_dso);

	/*
	 * First shrink: dso2 has refcnt == 1 and no symbols, so it is evicted;
	 * dso1 (refcnt == 2), vdso, hit, kernel, header_build_id, and ann_dso
	 * (annotated symbol preserved by dso__shrink()) are all retained.
	 */
	if (dsos__shrink(&dsos) < 1 || dsos.cnt != 6) {
		pr_debug("First dsos__shrink failed (cnt=%u)!\n", dsos.cnt);
		goto out_put_all;
	}

	ann_dso = dsos__find(&dsos, "/tmp/perf_test_dso_ann", false);
	if (!ann_dso || !dso__has_symbols(ann_dso) || !dso__loaded(ann_dso)) {
		pr_debug("dso__shrink did not preserve annotated DSO symbols!\n");
		goto out_put_all;
	}

	/* Drop annotation and remaining caller references; both dso1 and ann_dso must evict. */
	symbol__annotation_delete(ann_sym);
	dso__zput(ann_dso);
	dso__zput(dso1);

	if (dsos__shrink(&dsos) < 2 || dsos.cnt != 4) {
		pr_debug("Second dsos__shrink failed (cnt=%u)!\n", dsos.cnt);
		goto out_put_all;
	}
	vdso = dsos__find(&dsos, DSO__NAME_VDSO, false);
	hit_dso = dsos__find(&dsos, "/tmp/perf_test_dso_hit", false);
	kern_dso = dsos__find(&dsos, "/tmp/perf_test_dso_kern", false);
	bid_dso = dsos__find(&dsos, "/tmp/perf_test_dso_bid", false);
	if (!vdso || !hit_dso || !kern_dso || !bid_dso) {
		pr_debug("Expected retained DSO missing after dsos__shrink!\n");
		goto out_put_all;
	}

	ret = TEST_OK;
out_put_all:
	dso__put(dso1);
	dso__put(dso2);
	dso__put(vdso);
	dso__put(hit_dso);
	dso__put(kern_dso);
	dso__put(bid_dso);
	dso__put(ann_dso);
	dsos__exit(&dsos);
	return ret;
}

struct shrink_lock_race_args {
	struct dso *dso;
	atomic_bool stop;
};

static void *shrink_lock_race_worker(void *arg)
{
	struct shrink_lock_race_args *args = arg;

	while (!atomic_load_explicit(&args->stop, memory_order_relaxed)) {
		mutex_lock(dso__lock(args->dso));
		RC_CHK_ACCESS(args->dso)->bintype_searched = 0;
		mutex_unlock(dso__lock(args->dso));
		dso__find_binary_type(args->dso);
		(void)dso__named_symbols(args->dso);
	}

	return NULL;
}

static int first_thread_tid_cb(struct thread *thread, void *data)
{
	*(pid_t *)data = thread__tid(thread);
	return 1;
}

static int test_session_alloc_shrink(void)
{
	struct perf_session *session = zalloc(sizeof(*session));
	struct dso *dso;
	struct thread *th, *leader;
	pid_t pid = getpid();
	char tmpdir[] = "/tmp/perf-test-shrink-XXXXXX";
	char session_path[PATH_MAX], contended_path[PATH_MAX], evict_path[PATH_MAX];
	char *p1 = NULL, *p2 = NULL, *p3 = NULL, *s = NULL, *tmp;
	bool tmpdir_created = false;
	int ret = TEST_FAIL;

	if (!session)
		return TEST_FAIL;

	perf_env__init(&session->header.env);
	if (machines__init(&session->machines, session)) {
		perf_env__exit(&session->header.env);
		free(session);
		return TEST_FAIL;
	}
	session->machines.host.env = &session->header.env;
	if (machine__session(&session->machines.host) != session) {
		pr_debug("machine__session did not return owning session!\n");
		goto out;
	}

	if (!mkdtemp(tmpdir)) {
		pr_debug("mkdtemp failed!\n");
		goto out;
	}
	tmpdir_created = true;
	snprintf(session_path, sizeof(session_path), "%s/session_dso", tmpdir);
	snprintf(contended_path, sizeof(contended_path), "%s/contended_dso", tmpdir);
	snprintf(evict_path, sizeof(evict_path), "%s/evict_dso", tmpdir);

	dso = machine__findnew_dso(&session->machines.host, session_path);
	if (!dso)
		goto out;
	if (dso__session(dso) != session) {
		pr_debug("dso__session did not return owning session!\n");
		dso__put(dso);
		goto out;
	}
	dso__put(dso);

	p1 = perf_session__malloc(session, 64);
	p2 = perf_session__zalloc(session, 64);
	p3 = perf_session__calloc(session, 4, 16);
	s = perf_session__strdup(session, "perf_session_alloc_test");
	if (!p1 || !p2 || !p3 || !s || strcmp(s, "perf_session_alloc_test") != 0) {
		pr_debug("perf_session allocation wrappers failed!\n");
		goto out;
	}

	tmp = perf_session__realloc(session, p1, 128);
	if (!tmp) {
		pr_debug("perf_session__realloc failed!\n");
		goto out;
	}
	p1 = tmp;

	{
		unsigned long gen = perf_session__shrink_gen(session);

		if (!perf_session__try_shrink(session)) {
			pr_debug("perf_session__try_shrink failed to evict unreferenced DSO!\n");
			goto out;
		}
		if (!perf_session__try_shrink_since(session, gen)) {
			pr_debug("perf_session__try_shrink_since missed completed reclaim!\n");
			goto out;
		}
	}
	if (perf_session__shrink(session) != 0) {
		pr_debug("perf_session__shrink unexpectedly reported freed on empty dsos!\n");
		goto out;
	}
	/*
	 * Verify the empty shrink armed the cooldown, then pin the deadline to
	 * UINT64_MAX so host preemption >100ms cannot flake the suppression
	 * check below.
	 */
	mutex_lock(&session->machines.shrink_lock);
	if (!session->machines.shrink_empty_until_ns) {
		mutex_unlock(&session->machines.shrink_lock);
		pr_debug("perf_session__shrink failed to arm empty-shrink cooldown!\n");
		goto out;
	}
	session->machines.shrink_empty_until_ns = UINT64_MAX;
	mutex_unlock(&session->machines.shrink_lock);

	dso = machine__findnew_dso(&session->machines.host, evict_path);
	if (!dso)
		goto out;
	dso__put(dso);
	if (perf_session__try_shrink(session)) {
		pr_debug("perf_session__try_shrink bypassed empty-shrink cooldown!\n");
		goto out;
	}
	down_read(&session->machines.host.dsos.lock);
	if (session->machines.host.dsos.cnt != 1) {
		up_read(&session->machines.host.dsos.lock);
		pr_debug("perf_session__try_shrink evicted DSO during cooldown!\n");
		goto out;
	}
	up_read(&session->machines.host.dsos.lock);

	/* Explicit perf_session__shrink() bypasses cooldown and clears it. */
	if (perf_session__shrink(session) == 0) {
		pr_debug("perf_session__shrink failed to evict unreferenced DSO!\n");
		goto out;
	}
	mutex_lock(&session->machines.shrink_lock);
	if (session->machines.shrink_empty_until_ns != 0) {
		mutex_unlock(&session->machines.shrink_lock);
		pr_debug("perf_session__shrink failed to clear empty-shrink cooldown!\n");
		goto out;
	}
	mutex_unlock(&session->machines.shrink_lock);
	down_read(&session->machines.host.dsos.lock);
	if (session->machines.host.dsos.cnt != 0) {
		up_read(&session->machines.host.dsos.lock);
		pr_debug("perf_session__shrink left unreferenced DSO behind!\n");
		goto out;
	}
	up_read(&session->machines.host.dsos.lock);

	/*
	 * Stress concurrent unlocked perf_session__shrink() (acquiring
	 * dsos->lock and trylocking dso__data_open_lock and dso__lock())
	 * against a worker thread acquiring dso__data_open_lock and
	 * dso__lock() via dso__find_binary_type() and dso__named_symbols().
	 */
	dso = machine__findnew_dso(&session->machines.host, contended_path);
	if (!dso)
		goto out;
	{
		bool was_singlethreaded = perf_singlethreaded;
		bool saved_lazy = symbol_conf.lazy_load_symbols;
		struct shrink_lock_race_args race_args = {
			.dso = dso,
			.stop = false,
		};
		pthread_t worker;

		symbol_conf.lazy_load_symbols = true;
		perf_set_multithreaded();
		if (pthread_create(&worker, NULL, shrink_lock_race_worker, &race_args) != 0) {
			if (was_singlethreaded)
				perf_set_singlethreaded();
			symbol_conf.lazy_load_symbols = saved_lazy;
			dso__put(dso);
			goto out;
		}
		for (int i = 0; i < 200; i++) {
			struct dso *evict = machine__findnew_dso(&session->machines.host,
								 evict_path);

			dso__put(evict);
			perf_session__shrink(session);
		}
		atomic_store_explicit(&race_args.stop, true, memory_order_relaxed);
		pthread_join(worker, NULL);
		if (was_singlethreaded)
			perf_set_singlethreaded();
		symbol_conf.lazy_load_symbols = saved_lazy;
	}
	dso__put(dso);
	perf_session__shrink(session);

	/*
	 * Verify perf_session__e_machine() -> threads__for_each_thread() does
	 * not self-deadlock on table->lock when a non-leader thread looks up
	 * its leader thread in the same shard via machine__find_thread() and
	 * updates table->last_match under down_write(&table->lock).
	 */
	{
		bool was_singlethreaded = perf_singlethreaded;
		struct threads_table_entry *table =
			&session->machines.host.threads.table[(unsigned int)pid %
							      THREADS__TABLE_SIZE];
		bool last_match_was_th = false, last_match_updated = false;
		uint16_t e_machine;
		pid_t tid = 0;

		perf_set_multithreaded();
		leader = machine__findnew_thread(&session->machines.host, pid, pid);
		th = NULL;
		if (!leader) {
			if (was_singlethreaded)
				perf_set_singlethreaded();
			goto out;
		}
		/*
		 * Pick a non-leader tid in the same shard that
		 * threads__for_each_thread() visits before @leader so
		 * perf_session__e_machine_cb() does not short-circuit on
		 * @leader first.
		 */
		for (int k = 1; k <= 64; k++) {
			pid_t cand_tid = pid + k * THREADS__TABLE_SIZE;
			pid_t first_tid = -1;
			struct thread *cand = machine__findnew_thread(&session->machines.host,
								      pid, cand_tid);
			if (!cand)
				break;
			threads__for_each_thread(&session->machines.host.threads,
						 first_thread_tid_cb, &first_tid);
			if (first_tid == cand_tid) {
				th = cand;
				tid = cand_tid;
				break;
			}
			machine__remove_thread(&session->machines.host, cand);
			thread__put(cand);
		}
		if (!th) {
			thread__put(leader);
			if (was_singlethreaded)
				perf_set_singlethreaded();
			pr_debug("failed to place non-leader thread before leader in shard!\n");
			goto out;
		}
		/*
		 * Creating @th ran thread__init_maps() which reset
		 * table->last_match back to @leader. Look up @th so
		 * table->last_match points to @th before calling
		 * perf_session__e_machine(), forcing threads__find(pid) to miss
		 * last_match and acquire down_write(&table->lock) to set
		 * table->last_match = @leader.
		 */
		thread__put(machine__find_thread(&session->machines.host, pid, tid));
		down_read(&table->lock);
		last_match_was_th = table->last_match && RC_CHK_EQUAL(table->last_match, th);
		up_read(&table->lock);
		thread__put(th);

		e_machine = perf_session__e_machine(session, NULL);
		down_read(&table->lock);
		last_match_updated = table->last_match && RC_CHK_EQUAL(table->last_match, leader);
		up_read(&table->lock);
		thread__put(leader);
		if (was_singlethreaded)
			perf_set_singlethreaded();
		if (e_machine == EM_NONE || !last_match_was_th || !last_match_updated) {
			pr_debug("perf_session__e_machine failed (e_machine=%u, was_th=%d, updated=%d)!\n",
				 e_machine, last_match_was_th, last_match_updated);
			goto out;
		}
	}

	ret = TEST_OK;
out:
	if (tmpdir_created)
		rmdir(tmpdir);
	free(p1);
	free(p2);
	free(p3);
	free(s);
	machines__exit(&session->machines);
	perf_env__exit(&session->header.env);
	free(session);
	return ret;
}

struct shrink_reload_find_args {
	struct symbol *kept;
	u64 first_start;
	u64 second_start;
	char *second_name;
	u64 max_end;
};

static int shrink_reload_find_cb(struct symbol *sym, void *data)
{
	struct shrink_reload_find_args *args = data;

	if (!args->kept) {
		args->kept = sym;
		args->first_start = sym->start;
		args->max_end = sym->end;
		return 0;
	}
	if (!args->second_name && sym->start >= args->max_end) {
		args->second_start = sym->start;
		args->second_name = strdup(sym->name);
		if (!args->second_name)
			return -ENOMEM;
	}
	if (sym->end > args->max_end)
		args->max_end = sym->end;
	return 0;
}

static int test_dso_shrink_and_reload(struct test_info *ti, char *filename, struct map **map_p)
	__context_unsafe(/* single-threaded white-box test */)
{
	struct shrink_reload_find_args args = {
		.kept = NULL,
		.first_start = 0,
		.second_start = 0,
		.second_name = NULL,
		.max_end = 0,
	};
	struct map *map = *map_p;
	struct dso *dso = map__dso(map);
	struct symbols *syms = dso__symbols(dso);
	struct symbol *sym, *reloaded;
	unsigned int initial_cnt;

	if (!dso__can_shrink_symbols(dso) || dso__kernel(dso))
		return TEST_SKIP;
	initial_cnt = syms->cnt;
	if (dso__for_each_symbol(dso, shrink_reload_find_cb, &args) < 0)
		return TEST_FAIL;
	if (!args.second_name)
		return TEST_SKIP;

	/*
	 * While dso is referenced by map (refcnt > 1), dso__shrink() reclaims
	 * auxiliary buffers (such as symbols_by_name) while keeping all symbols
	 * and their pointers valid.
	 */
	dso__sort_by_name(dso);
	if (!syms->symbols_by_name || syms->cnt < 2) {
		free(args.second_name);
		return TEST_FAIL;
	}
	{
		size_t idx = 0;
		struct symbol *expected_next = syms->symbols_by_name[1];
		u8 hdr_byte = 0;
		bool has_data;

		/*
		 * Populate dso data fd and cache so dso__shrink() reclaims them
		 * too. Separate debuginfo ELFs (SHT_NOBITS .text) or non-ELF
		 * --dso targets do not expose a readable backing binary via
		 * dso__data_read_offset(), so only assert fd/cache reclamation
		 * when the read succeeds.
		 */
		has_data = dso__data_read_offset(dso, ti->machine, 0, &hdr_byte, 1) == 1;
		if (has_data &&
		    (dso__data(dso)->fd < 0 || RB_EMPTY_ROOT(&dso__data(dso)->cache))) {
			pr_debug("dso__data_read_offset failed to populate fd/cache!\n");
			free(args.second_name);
			return TEST_FAIL;
		}

		if (dso__shrink(dso) < (has_data ? 2U : 1U) ||
		    syms->cnt != initial_cnt || syms->symbols_by_name != NULL ||
		    (has_data && (dso__data(dso)->fd >= 0 ||
				  !RB_EMPTY_ROOT(&dso__data(dso)->cache)))) {
			pr_debug("dso__shrink on referenced DSO failed!\n");
			free(args.second_name);
			return TEST_FAIL;
		}
		if (dso__next_symbol_by_name(dso, &idx) != expected_next || idx != 1) {
			pr_debug("dso__next_symbol_by_name failed to rebuild symbols_by_name!\n");
			free(args.second_name);
			return TEST_FAIL;
		}
		dso__shrink(dso);
	}

	sym = dso__find_symbol(dso, args.first_start);
	if (sym != args.kept) {
		pr_debug("Symbol pointer changed after dso__shrink on referenced DSO!\n");
		free(args.second_name);
		return TEST_FAIL;
	}

	/*
	 * Verify struct dso_symbol retains a reference on its owning DSO even
	 * after the map reference is dropped, preventing dsos__shrink() from
	 * evicting the DSO's symbol table until dso_symbol__exit() is called.
	 */
	dso__set_hit(dso);
	{
		struct dso_symbol src = {
			.dso = dso,
			.sym = args.kept,
		};
		struct dso_symbol pinned;
		struct inline_node *inode;
		struct symbol *inlined_sym;
		char *srcline;

		dso_symbol__copy(&pinned, &src);
		map__zput(*map_p);
		dsos__shrink(&ti->machine->dsos);
		if (!dso__loaded(pinned.dso) ||
		    dso__symbols(pinned.dso)->cnt != initial_cnt ||
		    dso__find_symbol(pinned.dso, args.first_start) != pinned.sym) {
			pr_debug("dso_symbol failed to pin DSO symbols across dsos__shrink!\n");
			dso_symbol__exit(&pinned);
			free(args.second_name);
			return TEST_FAIL;
		}

		/*
		 * Populate dso->inlined_nodes (referencing both a base symbol
		 * from dso->symbols and an owned inlined symbol) and
		 * dso->srclines so dsos__shrink() exercises freeing inlines
		 * before freeing the underlying symbol table.
		 */
		inode = zalloc(sizeof(*inode));
		inlined_sym = new_inline_sym(pinned.dso, pinned.sym, "inlined_helper");
		srcline = strdup("test.c:1");
		if (!inode || !inlined_sym || !srcline) {
			free(inode);
			if (inlined_sym && symbol__inlined(inlined_sym))
				symbol__delete(inlined_sym);
			free(srcline);
			dso_symbol__exit(&pinned);
			free(args.second_name);
			return TEST_FAIL;
		}
		inode->addr = args.first_start;
		INIT_LIST_HEAD(&inode->val);
		if (inline_list__append(inlined_sym, SRCLINE_UNKNOWN, inode) < 0) {
			if (symbol__inlined(inlined_sym))
				symbol__delete(inlined_sym);
			inline_node__delete(inode);
			free(srcline);
			dso_symbol__exit(&pinned);
			free(args.second_name);
			return TEST_FAIL;
		}
		if (inline_list__append(pinned.sym, SRCLINE_UNKNOWN, inode) < 0) {
			inline_node__delete(inode);
			free(srcline);
			dso_symbol__exit(&pinned);
			free(args.second_name);
			return TEST_FAIL;
		}
		inlines__tree_insert(dso__inlined_nodes(pinned.dso), inode);
		srcline__tree_insert(dso__srclines(pinned.dso), args.first_start, srcline);
		dso_symbol__exit(&pinned);
	}

	if (dsos__shrink(&ti->machine->dsos) == 0) {
		pr_debug("dsos__shrink did not reclaim unreferenced DSO symbols!\n");
		free(args.second_name);
		return TEST_FAIL;
	}

	if (create_map(ti, filename, map_p) != TEST_OK) {
		free(args.second_name);
		return TEST_FAIL;
	}
	map = *map_p;
	dso = map__dso(map);
	syms = dso__symbols(dso);
	if (!dso__hit(dso) || syms->cnt != 0 || dso__loaded(dso) ||
	    inlines__tree_find(dso__inlined_nodes(dso), args.first_start) != NULL ||
	    srcline__tree_find(dso__srclines(dso), args.first_start) != NULL) {
		pr_debug("Unreferenced hit DSO state mismatch after dsos__shrink!\n");
		free(args.second_name);
		return TEST_FAIL;
	}

	/* Lookup via map__find_symbol transparently reloads the DSO. */
	reloaded = map__find_symbol(map, args.second_start);
	if (!reloaded || strcmp(reloaded->name, args.second_name) != 0) {
		pr_debug("Failed to reload evicted symbol %s!\n", args.second_name);
		free(args.second_name);
		return TEST_FAIL;
	}

	if (syms->cnt != initial_cnt || syms->sorted_cnt != syms->cnt || !dso__loaded(dso)) {
		pr_debug("Reloaded symbol table state mismatch (cnt=%u vs %u, sorted_cnt=%u, loaded=%d)!\n",
			 syms->cnt, initial_cnt, syms->sorted_cnt, dso__loaded(dso));
		free(args.second_name);
		return TEST_FAIL;
	}
	for (unsigned int i = 1; i < syms->cnt; i++) {
		if (syms->symbols[i - 1]->start > syms->symbols[i]->start) {
			pr_debug("Reloaded symbols out of order at %u!\n", i);
			free(args.second_name);
			return TEST_FAIL;
		}
	}

	free(args.second_name);
	return TEST_OK;
}

static int test_dso_lazy_shrink_and_reload(char *filename)
	__context_unsafe(/* single-threaded white-box test */)
{
	bool saved_lazy = symbol_conf.lazy_load_symbols;
	struct test_info ti;
	struct map *map = NULL;
	struct dso *dso;
	struct symbols *syms;
	struct symbol *sym = NULL, *reloaded;
	unsigned int initial_cnt;
	u64 addr = 0;
	char *expected_name = NULL;
	int ret = TEST_FAIL;

	symbol_conf.lazy_load_symbols = true;

	ret = init_test_info(&ti);
	if (ret != TEST_OK) {
		symbol_conf.lazy_load_symbols = saved_lazy;
		return ret;
	}

	ret = create_map(&ti, filename, &map);
	if (ret != TEST_OK)
		goto out;

	dso = map__dso(map);
	if (dso__load(dso, map) <= 0 || !dso__can_shrink_symbols(dso) ||
	    dso__kernel(dso) || dso__lazy_names(dso) != DSO_LAZY_NAMES__PENDING) {
		ret = TEST_SKIP;
		goto out;
	}

	syms = dso__symbols(dso);
	initial_cnt = syms->cnt;
	for (unsigned int i = 0; i < syms->cnt; i++) {
		addr = syms->symbols[i]->start;
		sym = map__find_symbol(map, addr);
		if (sym)
			break;
	}
	if (!sym) {
		ret = TEST_SKIP;
		goto out;
	}

	expected_name = strdup(sym->name);
	if (!expected_name) {
		ret = TEST_FAIL;
		goto out;
	}

	/* Shrinking while referenced keeps lazy_names pending. */
	dso__shrink(dso);
	if (syms->cnt != initial_cnt || dso__lazy_names(dso) != DSO_LAZY_NAMES__PENDING) {
		pr_debug("Lazy DSO shrink while referenced changed state unexpectedly!\n");
		ret = TEST_FAIL;
		goto out;
	}

	/*
	 * Evicting an unreferenced hit DSO resets dso->lazy_names to
	 * DSO_LAZY_NAMES__NONE along with dso->loaded = false.
	 */
	dso__set_hit(dso);
	map__zput(map);
	if (dsos__shrink(&ti.machine->dsos) == 0) {
		pr_debug("dsos__shrink did not reclaim lazy DSO symbols!\n");
		ret = TEST_FAIL;
		goto out;
	}

	ret = create_map(&ti, filename, &map);
	if (ret != TEST_OK)
		goto out;

	dso = map__dso(map);
	syms = dso__symbols(dso);
	if (dso__loaded(dso) || syms->cnt != 0 ||
	    dso__lazy_names(dso) != DSO_LAZY_NAMES__NONE) {
		pr_debug("Evicted lazy DSO state mismatch (loaded=%d, cnt=%u, lazy=%d)!\n",
			 dso__loaded(dso), syms->cnt, dso__lazy_names(dso));
		ret = TEST_FAIL;
		goto out;
	}

	/* Transparent reload restores lazy loading and resolves the symbol name. */
	reloaded = map__find_symbol(map, addr);
	if (!reloaded || strcmp(reloaded->name, expected_name) != 0 ||
	    !dso__loaded(dso) || syms->cnt != initial_cnt ||
	    dso__lazy_names(dso) != DSO_LAZY_NAMES__PENDING) {
		pr_debug("Lazy DSO reload mismatch for %s (loaded=%d, cnt=%u/%u, lazy=%d)!\n",
			 expected_name, dso__loaded(dso), syms->cnt, initial_cnt,
			 dso__lazy_names(dso));
		ret = TEST_FAIL;
		goto out;
	}

	/*
	 * Calling dso__next_symbol_by_name() directly on a lazily loaded DSO
	 * after dso__shrink() must promote lazy names via dso__named_symbols().
	 */
	if (syms->cnt >= 2) {
		size_t idx = 0;
		struct symbol *next;

		dso__shrink(dso);
		next = dso__next_symbol_by_name(dso, &idx);
		if (!next || !next->name || idx != 1 ||
		    dso__lazy_names(dso) != DSO_LAZY_NAMES__EAGER) {
			pr_debug("dso__next_symbol_by_name failed on lazy DSO!\n");
			ret = TEST_FAIL;
			goto out;
		}
	}

	ret = TEST_OK;
out:
	free(expected_name);
	map__put(map);
	exit_test_info(&ti);
	symbol_conf.lazy_load_symbols = saved_lazy;
	return ret;
}

static int test_file(struct test_info *ti, char *filename)
{
	struct map *map = NULL;
	int ret, nr;
	struct dso *dso;

	pr_debug("Testing %s\n", filename);

	ret = create_map(ti, filename, &map);
	if (ret != TEST_OK)
		return ret;

	dso = map__dso(map);
	nr = dso__load(dso, map);
	if (nr < 0) {
		pr_debug("dso__load() failed!\n");
		ret = TEST_FAIL;
		goto out_put;
	}

	if (nr == 0) {
		pr_debug("DSO has no symbols!\n");
		ret = TEST_SKIP;
		goto out_put;
	}

	ret = test_dso(dso);

	/* Module dso is split into many dsos by section */
	if (ret == TEST_OK && dso__kernel(dso) != DSO_SPACE__USER)
		ret = process_subdivided_dso(ti->machine, dso);

	if (ret == TEST_OK) {
		int shrink_ret = test_dso_shrink_and_reload(ti, filename, &map);

		if (shrink_ret != TEST_SKIP)
			ret = shrink_ret;
	}
out_put:
	map__put(map);

	return ret;
}

static int test_symbols_sorted_insert(void)
	__context_unsafe(/* single-threaded white-box test */)
{
	struct dso *dso = dso__new("/tmp/perf_test_sorted_insert");
	struct symbols *symbols;
	int ret = TEST_FAIL;

	if (!dso)
		return TEST_FAIL;

	symbols = dso__symbols(dso);

	/*
	 * Insert 100 odd-indexed symbols in ascending order via
	 * symbols__insert(), then insert 5 even-indexed symbols out of order via
	 * dso__insert_symbol() and verify they land in the secondary sorted run.
	 */
	for (unsigned int i = 0; i < 100; i++) {
		char name[32];
		u64 addr = (u64)(i * 2 + 1) * 0x100;
		struct symbol *sym;

		snprintf(name, sizeof(name), "sym_%u", i * 2 + 1);
		sym = symbol__new(addr, 0x40, STB_GLOBAL, STT_FUNC, name);
		if (!sym || symbols__insert(symbols, sym))
			goto out;
	}
	if (symbols->sorted_cnt != 100 || symbols->cnt != 100) {
		pr_debug("Expected sorted_cnt=100, cnt=100 after ordered inserts\n");
		goto out;
	}

	for (unsigned int i = 0; i < 5; i++) {
		char name[32];
		u64 addr = (u64)(i * 20) * 0x100;
		struct symbol *sym;

		snprintf(name, sizeof(name), "ins_%u", i * 20);
		sym = symbol__new(addr, 0x40, STB_GLOBAL, STT_FUNC, name);
		if (!sym || dso__insert_symbol(dso, sym))
			goto out;
		if (symbols->sorted_cnt + symbols->sorted_tail_cnt != symbols->cnt) {
			pr_debug("dso__insert_symbol did not preserve sorted runs!\n");
			goto out;
		}
	}

	/*
	 * Now append 95 remaining even-indexed symbols in descending order via
	 * symbols__insert() to exercise the unsorted append + sort-on-lookup path.
	 */
	for (unsigned int i = 99; i > 0; i--) {
		char name[32];
		u64 addr;
		struct symbol *sym;

		if ((i * 2) % 20 == 0 && (i * 2) < 100)
			continue;
		addr = (u64)(i * 2) * 0x100;
		snprintf(name, sizeof(name), "ins_%u", i * 2);
		sym = symbol__new(addr, 0x40, STB_GLOBAL, STT_FUNC, name);
		if (!sym || symbols__insert(symbols, sym))
			goto out;
	}
	if (symbols->sorted_cnt + symbols->sorted_tail_cnt >= symbols->cnt ||
	    symbols->cnt != 200) {
		pr_debug("Unexpected sorted_cnt=%u sorted_tail_cnt=%u cnt=%u before lookup\n",
			 symbols->sorted_cnt, symbols->sorted_tail_cnt, symbols->cnt);
		goto out;
	}

	for (unsigned int i = 0; i < 200; i++) {
		u64 addr = (u64)i * 0x100 + 0x10;
		struct symbol *sym = dso__find_symbol(dso, addr);

		if (!sym || sym->start != (u64)i * 0x100) {
			pr_debug("Lookup failed at idx %u (addr=%#" PRIx64 ")\n", i, addr);
			goto out;
		}
	}

	/*
	 * Insert dynamic symbols into the unmerged secondary sorted run and
	 * verify lookups match merged-array semantics in all prefix/tail
	 * overlap and equal-start cases:
	 * - [0x0, 0x40) in prefix + [0x20, 0x30) in tail: 0x24 -> inner,
	 *   0x34 -> NULL (closer tail start shadows outer prefix symbol).
	 * - [0x100, 0x140) in prefix + [0x80, 0x180) in tail: 0x150 -> NULL
	 *   (closer prefix start shadows outer tail symbol).
	 * - [0x200, 0x240) in prefix + [0x200, 0x260) in tail: 0x250 -> alias
	 *   (equal-start group spans prefix and tail).
	 */
	{
		struct symbol *inner = symbol__new(0x20, 0x10, STB_GLOBAL, STT_FUNC,
						   "inner_tail_sym");
		struct symbol *outer = symbol__new(0x80, 0x100, STB_GLOBAL, STT_FUNC,
						   "outer_tail_sym");
		struct symbol *alias = symbol__new(0x200, 0x60, STB_GLOBAL, STT_FUNC,
						   "longer_tail_alias");

		if (!inner || dso__insert_symbol(dso, inner)) {
			symbol__delete(outer);
			symbol__delete(alias);
			goto out;
		}
		if (!outer || dso__insert_symbol(dso, outer)) {
			symbol__delete(alias);
			goto out;
		}
		if (!alias || dso__insert_symbol(dso, alias))
			goto out;
		if (symbols->sorted_tail_cnt == 0 || symbols->sorted_cnt >= symbols->cnt) {
			pr_debug("Expected unmerged secondary sorted run!\n");
			goto out;
		}
		if (dso__find_symbol(dso, 0x24) != inner ||
		    dso__find_symbol(dso, 0x34) != NULL ||
		    dso__find_symbol(dso, 0x150) != NULL ||
		    dso__find_symbol(dso, 0x250) != alias) {
			pr_debug("Unmerged tail lookup mismatch!\n");
			goto out;
		}
		symbols__sort_read_lock(symbols);
		up_read(&symbols->lock);
		if (dso__find_symbol(dso, 0x24) != inner ||
		    dso__find_symbol(dso, 0x34) != NULL ||
		    dso__find_symbol(dso, 0x150) != NULL ||
		    dso__find_symbol(dso, 0x250) != alias) {
			pr_debug("Merged lookup mismatch!\n");
			goto out;
		}
	}

	ret = TEST_OK;
out:
	dso__put(dso);
	return ret;
}

static int test_symbols_equal_start_aliases(void)
{
	struct dso *dso = dso__new("/tmp/perf_test_equal_start_aliases");
	struct map *map = NULL;
	struct symbols *symbols;
	struct symbol *sized_sym, *zero_alias, *last_sized, *last_short, *found;
	int ret = TEST_FAIL;

	if (!dso)
		return TEST_FAIL;

	map = map__new2(0, dso);
	if (!map)
		goto out;

	symbols = dso__symbols(dso);
	sized_sym = symbol__new(0x1000, 0x40, STB_GLOBAL, STT_FUNC, "sized_sym");
	zero_alias = symbol__new(0x1000, 0, STB_GLOBAL, STT_FUNC, "zero_alias");
	last_sized = symbol__new(0x2000, 0x80, STB_GLOBAL, STT_FUNC, "last_sized");
	if (!sized_sym || !zero_alias || !last_sized) {
		symbol__delete(sized_sym);
		symbol__delete(zero_alias);
		symbol__delete(last_sized);
		goto out;
	}

	if (symbols__insert(symbols, sized_sym)) {
		symbol__delete(zero_alias);
		symbol__delete(last_sized);
		goto out;
	}
	if (symbols__insert(symbols, zero_alias)) {
		symbol__delete(last_sized);
		goto out;
	}
	if (symbols__insert(symbols, last_sized))
		goto out;

	/*
	 * With 3 entries [0x1000..0x1040, 0x1000..0x1000, 0x2000..0x2080], a
	 * lookup at 0x1020 must rewind past the trailing zero-length alias at
	 * 0x1000 and find sized_sym.
	 */
	found = dso__find_symbol(dso, 0x1020);
	if (found != sized_sym) {
		pr_debug("Expected sized_sym at 0x1020, got %s\n",
			 found ? found->name : "NULL");
		goto out;
	}

	/*
	 * symbols__fixup_end() must not inflate zero_alias to 0x2000 when
	 * sized_sym already provides a non-zero size at 0x1000.
	 */
	symbols__fixup_end(symbols, /*is_kallsyms=*/false);
	if (zero_alias->end != 0x1000) {
		pr_debug("zero_alias inflated to %#" PRIx64 "\n", zero_alias->end);
		goto out;
	}
	symbols__fixup_duplicate(symbols);
	found = dso__find_symbol(dso, 0x1020);
	if (found != sized_sym || found->end != 0x1040) {
		pr_debug("After dedup expected sized_sym [0x1000, 0x1040), got %s\n",
			 found ? found->name : "NULL");
		goto out;
	}

	/*
	 * Append a shorter alias at the final start address 0x2000 (as when
	 * symbol_conf.allow_aliases is set) and verify map__fixup_end() uses
	 * the maximum end across the equal-start group.
	 */
	last_short = symbol__new(0x2000, 0x10, STB_WEAK, STT_FUNC, "last_short");
	if (!last_short || symbols__insert(symbols, last_short))
		goto out;

	map__fixup_end(map);
	if (map__end(map) != 0x2080) {
		pr_debug("Expected map end 0x2080, got %#" PRIx64 "\n", map__end(map));
		goto out;
	}

	ret = TEST_OK;
out:
	map__put(map);
	dso__put(dso);
	return ret;
}

static int test__symbols(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	char filename[PATH_MAX];
	struct test_info ti;
	int ret;

	ret = test_symbols_sorted_insert();
	if (ret != TEST_OK)
		return ret;

	ret = test_symbols_equal_start_aliases();
	if (ret != TEST_OK)
		return ret;

	ret = test_symbols_shrink();
	if (ret != TEST_OK)
		return ret;

	ret = test_dsos_shrink();
	if (ret != TEST_OK)
		return ret;

	ret = test_session_alloc_shrink();
	if (ret != TEST_OK)
		return ret;

	ret = init_test_info(&ti);
	if (ret != TEST_OK)
		return ret;

	get_test_dso_filename(filename, sizeof(filename));

	ret = test_file(&ti, filename);

	exit_test_info(&ti);

	if (ret == TEST_OK) {
		int lazy_ret = test_dso_lazy_shrink_and_reload(filename);

		if (lazy_ret != TEST_SKIP)
			ret = lazy_ret;
	}

	return ret;
}

struct kallsyms_sym {
	u64 start;
	u8 binding;
	const char *name;
};

/*
 * kallsyms from an x86 host where nf_tables was loaded in the page right
 * after the last symbol of dca, plus a kernel symbol followed closely by a
 * module, weak/global alias pairs at the same address in both orderings, and a
 * module far away from the others.
 */
static const struct kallsyms_sym kallsyms_syms[] = {
	{ 0xffffffff81000000, STB_GLOBAL, "_stext" },
	{ 0xffffffff81000500, STB_WEAK, "weak_alias_symbol" },
	{ 0xffffffff81000500, STB_GLOBAL, "global_target_symbol" },
	{ 0xffffffff81000800, STB_GLOBAL, "global_first_symbol" },
	{ 0xffffffff81000800, STB_WEAK, "weak_second_symbol" },
	{ 0xffffffff81000ff0, STB_GLOBAL, "last_kernel_symbol" },
	{ 0xffffffff81001000, STB_GLOBAL, "near_module_symbol\t[near]" },
	{ 0xffffffffc0c4aa40, STB_GLOBAL, "dca_exit\t[dca]" },
	{ 0xffffffffc0c4aa50, STB_GLOBAL, "dca_sysfs_exit\t[dca]" },
	{ 0xffffffffc0c4b000, STB_GLOBAL, "__nft_trace_packet\t[nf_tables]" },
	{ 0xffffffffc0c4b0b0, STB_GLOBAL, "nft_do_chain\t[nf_tables]" },
	{ 0xffffffffc0c4b4e0, STB_GLOBAL, "nf_tables_core_module_exit\t[nf_tables]" },
	{ 0xffffffffc2000000, STB_GLOBAL, "far_module_symbol\t[far]" },
};

static int check_symbol(struct dso *dso, u64 addr, const char *name, u64 end)
{
	struct symbol *sym = dso__find_symbol_nocache(dso, addr);

	if (!sym || strcmp(sym->name, name)) {
		pr_debug("%#" PRIx64 ": expected %s, got %s\n", addr, name,
			 sym ? sym->name : "no symbol");
		return TEST_FAIL;
	}
	if (sym->end != end) {
		pr_debug("%s: expected end %#" PRIx64 ", got %#" PRIx64 "\n",
			 name, end, sym->end);
		return TEST_FAIL;
	}
	return TEST_OK;
}

static int test__kallsyms_fixup_end(struct test_suite *test __maybe_unused,
				    int subtest __maybe_unused)
{
	struct dso *dso = dso__new("[kernel.kallsyms]");
	int ret = TEST_FAIL;

	if (!dso)
		return TEST_FAIL;

	for (unsigned int i = 0; i < ARRAY_SIZE(kallsyms_syms); i++) {
		struct symbol *sym = symbol__new(kallsyms_syms[i].start, 0,
						 kallsyms_syms[i].binding, STT_FUNC,
						 kallsyms_syms[i].name);

		if (!sym)
			goto out;
		symbols__insert(dso__symbols(dso), sym);
	}

	symbols__fixup_end(dso__symbols(dso), true);
	symbols__fixup_duplicate(dso__symbols(dso));

	ret = TEST_OK;
	/* Same-address weak/global alias pairs resolve to the global symbol in both orders. */
	if (check_symbol(dso, 0xffffffff81000510, "global_target_symbol",
			 0xffffffff81000800))
		ret = TEST_FAIL;
	if (check_symbol(dso, 0xffffffff81000810, "global_first_symbol",
			 0xffffffff81000ff0))
		ret = TEST_FAIL;
	/* The next symbol is too close for the end of the page. */
	if (check_symbol(dso, 0xffffffff81000ff8, "last_kernel_symbol",
			 0xffffffff81001000))
		ret = TEST_FAIL;
	if (check_symbol(dso, 0xffffffffc0c4aa58, "dca_sysfs_exit\t[dca]",
			 0xffffffffc0c4b000))
		ret = TEST_FAIL;
	if (check_symbol(dso, 0xffffffffc0c4b280, "nft_do_chain\t[nf_tables]",
			 0xffffffffc0c4b4e0))
		ret = TEST_FAIL;

	/* Far from the next module, the end of the page is still used. */
	if (check_symbol(dso, 0xffffffffc0c4b4f0,
			 "nf_tables_core_module_exit\t[nf_tables]",
			 0xffffffffc0c4d000))
		ret = TEST_FAIL;
	if (check_symbol(dso, 0xffffffff81001008, "near_module_symbol\t[near]",
			 0xffffffff81002000))
		ret = TEST_FAIL;
out:
	dso__put(dso);
	return ret;
}

#ifdef HAVE_LIBELF_SUPPORT
static int write_test_elf(int fd)
{
	static const char shstrtab[] = "\0.shstrtab\0.text\0.strtab\0.symtab\0.dynsym";
	static const char strtab[] = "\0zfun\0efun\0after_fun";
	struct {
		Elf64_Ehdr ehdr;
		Elf64_Shdr shdrs[6];
		char shstr[sizeof(shstrtab)];
		char str[sizeof(strtab)];
		Elf64_Sym symtab[3];
		Elf64_Sym dynsym[2];
		u8 text[0x60];
	} img;

	memset(&img, 0, sizeof(img));
	memcpy(img.ehdr.e_ident, ELFMAG, SELFMAG);
	img.ehdr.e_ident[EI_CLASS] = ELFCLASS64;
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	img.ehdr.e_ident[EI_DATA] = ELFDATA2MSB;
#else
	img.ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
#endif
	img.ehdr.e_ident[EI_VERSION] = EV_CURRENT;
	img.ehdr.e_type = ET_DYN;
	img.ehdr.e_machine = EM_X86_64;
	img.ehdr.e_version = EV_CURRENT;
	img.ehdr.e_shoff = offsetof(typeof(img), shdrs);
	img.ehdr.e_ehsize = sizeof(Elf64_Ehdr);
	img.ehdr.e_shentsize = sizeof(Elf64_Shdr);
	img.ehdr.e_shnum = ARRAY_SIZE(img.shdrs);
	img.ehdr.e_shstrndx = 1;

	memcpy(img.shstr, shstrtab, sizeof(shstrtab));
	memcpy(img.str, strtab, sizeof(strtab));

	/* Section 1: .shstrtab */
	img.shdrs[1].sh_name = 1;
	img.shdrs[1].sh_type = SHT_STRTAB;
	img.shdrs[1].sh_offset = offsetof(typeof(img), shstr);
	img.shdrs[1].sh_size = sizeof(shstrtab);

	/* Section 2: .text */
	img.shdrs[2].sh_name = 11;
	img.shdrs[2].sh_type = SHT_PROGBITS;
	img.shdrs[2].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
	img.shdrs[2].sh_addr = 0x1000;
	img.shdrs[2].sh_offset = offsetof(typeof(img), text);
	img.shdrs[2].sh_size = sizeof(img.text);

	/* Section 3: .strtab */
	img.shdrs[3].sh_name = 17;
	img.shdrs[3].sh_type = SHT_STRTAB;
	img.shdrs[3].sh_flags = SHF_ALLOC;
	img.shdrs[3].sh_offset = offsetof(typeof(img), str);
	img.shdrs[3].sh_size = sizeof(strtab);

	/*
	 * Section 4: .symtab with zero-size zfun at 0x1010 and after_fun at
	 * 0x1040, but without efun (simulating objcopy --strip-symbol=efun or
	 * .gnu_debugdata minidebuginfo where exported symbols live only in
	 * .dynsym).
	 */
	img.shdrs[4].sh_name = 25;
	img.shdrs[4].sh_type = SHT_SYMTAB;
	img.shdrs[4].sh_offset = offsetof(typeof(img), symtab);
	img.shdrs[4].sh_size = sizeof(img.symtab);
	img.shdrs[4].sh_link = 3;
	img.shdrs[4].sh_info = 2;
	img.shdrs[4].sh_entsize = sizeof(Elf64_Sym);

	img.symtab[1].st_name = 1; /* zfun */
	img.symtab[1].st_info = ELF64_ST_INFO(STB_LOCAL, STT_FUNC);
	img.symtab[1].st_shndx = 2;
	img.symtab[1].st_value = 0x1010;
	img.symtab[1].st_size = 0;

	img.symtab[2].st_name = 11; /* after_fun */
	img.symtab[2].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
	img.symtab[2].st_shndx = 2;
	img.symtab[2].st_value = 0x1040;
	img.symtab[2].st_size = 0x10;

	/* Section 5: .dynsym with efun at 0x1020..0x1030 */
	img.shdrs[5].sh_name = 33;
	img.shdrs[5].sh_type = SHT_DYNSYM;
	img.shdrs[5].sh_flags = SHF_ALLOC;
	img.shdrs[5].sh_offset = offsetof(typeof(img), dynsym);
	img.shdrs[5].sh_size = sizeof(img.dynsym);
	img.shdrs[5].sh_link = 3;
	img.shdrs[5].sh_info = 1;
	img.shdrs[5].sh_entsize = sizeof(Elf64_Sym);

	img.dynsym[1].st_name = 6; /* efun */
	img.dynsym[1].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
	img.dynsym[1].st_shndx = 2;
	img.dynsym[1].st_value = 0x1020;
	img.dynsym[1].st_size = 0x10;

	return write(fd, &img, sizeof(img)) == (ssize_t)sizeof(img) ? 0 : -1;
}

static int test__elf_symtab_dynsym_fixup_end(struct test_suite *test __maybe_unused,
					     int subtest __maybe_unused)
{
	char tmpfile[] = "/tmp/perf-test-symtab-dynsym-XXXXXX";
	struct test_info ti;
	struct map *map = NULL;
	struct dso *dso;
	u64 text_offs;
	int fd, ret;

	fd = mkstemp(tmpfile);
	if (fd < 0)
		return TEST_FAIL;

	if (write_test_elf(fd)) {
		close(fd);
		unlink(tmpfile);
		return TEST_FAIL;
	}
	close(fd);

	ret = init_test_info(&ti);
	if (ret != TEST_OK) {
		unlink(tmpfile);
		return ret;
	}

	ret = create_map(&ti, tmpfile, &map);
	if (ret != TEST_OK)
		goto out_exit;

	dso = map__dso(map);
	if (dso__load(dso, map) <= 0) {
		ret = TEST_FAIL;
		goto out_put;
	}

	/* Verify no overlapping or zero-length symbols exist. */
	ret = test_dso(dso);
	text_offs = 0x1000 - dso__text_offset(dso);
	if (check_symbol(dso, text_offs + 0x14, "zfun", text_offs + 0x20))
		ret = TEST_FAIL;
	if (check_symbol(dso, text_offs + 0x24, "efun", text_offs + 0x30))
		ret = TEST_FAIL;
	if (check_symbol(dso, text_offs + 0x44, "after_fun", text_offs + 0x50))
		ret = TEST_FAIL;

out_put:
	map__put(map);
out_exit:
	exit_test_info(&ti);
	unlink(tmpfile);
	return ret;
}
#else
static int test__elf_symtab_dynsym_fixup_end(struct test_suite *test __maybe_unused,
					     int subtest __maybe_unused)
{
	return TEST_SKIP;
}
#endif

static struct test_case tests__symbols[] = {
	TEST_CASE("Symbols", symbols),
	TEST_CASE("Kallsyms symbol ends", kallsyms_fixup_end),
	TEST_CASE("ELF zero-size symbol end across .symtab and .dynsym",
		  elf_symtab_dynsym_fixup_end),
	{ .name = NULL, }
};

struct test_suite suite__symbols = {
	.desc = "Symbols",
	.test_cases = tests__symbols,
};
