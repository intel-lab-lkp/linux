// SPDX-License-Identifier: GPL-2.0-only
/*
 * scg_pipe_hint.bpf.c -- hint a cache group for tasks exchanging pipe data.
 *
 * One LRU hash entry per anonymous pipe, keyed by the pipe_inode_info
 * address, holds the tasks seen on each side of it:
 *
 *	nwriters, writers[], wcnt[]	the writers and their write counts
 *	nreaders, readers[], rcnt[]	the readers and their read counts
 *	anchor				the first member to pass its
 *					threshold
 *	pending				bit i: writers[i] not linked
 *					yet, bit MAX_WRITERS + j:
 *					readers[j] not linked yet
 *
 * Every task that touches the pipe takes a slot on its own side and is
 * counted there.  It is admitted once its own traffic on this pipe passes
 * HINT_THRESHOLD, and dropped if it arrives when its side is full.
 *
 * Either hook may submit, so neither side waits for the other.  A pending
 * member is hinted once, against the anchor, never as a pair: hints merge
 * transitively, so N members need at most N-1 hints, and a reader switch
 * cannot resubmit the set the way a per-reader bitmap would.  A member that
 * has already exited is skipped; a hint is advisory, so a lost one is not
 * worth retrying.
 *
 * Cost.  A call below the threshold costs one slot scan and one saturated
 * counter bump; a member already linked costs the same scan plus two
 * compares.  No task is resolved in either case.  The metrics map is looked
 * up on every call and exists only to price this program.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

/* kernel kfuncs: connect two tasks in one accounting group */
extern s32 scg_bpf_submit_hint(u32 tid1, u32 tid2) __ksym;
extern s32 scg_bpf_submit_hint_tsk(struct task_struct *t1,
				   struct task_struct *t2) __ksym;

#define MAX_PIPES	4096
/* Writes or reads one task needs on a pipe before it is admitted. */
#define HINT_THRESHOLD	100
/* Slots per pipe, each side.  A task that arrives when its side is full is
 * dropped, never displacing a member already there.
 */
#define MAX_WRITERS	16
#define MAX_READERS	16
#define MAX_MEMBERS	(MAX_WRITERS + MAX_READERS)
/* Per-slot counters saturate; past the threshold only "hot" matters. */
#define COUNT_MAX	255

struct pipe_state {
	u32 nwriters;			/* used slots in writers[] */
	u32 nreaders;			/* used slots in readers[] */
	u32 anchor;			/* first member; the star's centre */
	u32 pending;			/* bit i: writers[i] not linked yet,
					 * bit MAX_WRITERS + j: readers[j]
					 */
	u32 writers[MAX_WRITERS];	/* admitted writers, in arrival order */
	u32 readers[MAX_READERS];	/* admitted readers, in arrival order */
	u8 wcnt[MAX_WRITERS];		/* writes seen from writers[i] */
	u8 rcnt[MAX_READERS];		/* reads seen from readers[j] */
};

struct hint_stats {
	u64 accepted;
	u64 skipped;
	u64 slots_full;			/* task dropped, its side was full */
	u64 new_pipes;			/* write hook created the entry */
};

/* Per CPU: a shared element would be written from every CPU and cost more
 * than the work it measures.
 */
struct hint_metrics {
	u64 write_calls;
	u64 read_calls;
	u64 read_noop;			/* read returned without submitting */
	u64 submits;			/* hint attempts actually made */
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, MAX_PIPES);
	__type(key, u64);
	__type(value, struct pipe_state);
} pipes SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct hint_stats);
} stats SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct hint_metrics);
} metrics SEC(".maps");

/* The pipe_inode_info shared by both ends; identity only, never dereferenced. */
static __always_inline u64 pipe_id(struct kiocb *iocb)
{
	const struct file *filp = iocb->ki_filp;

	if (!filp)
		return 0;
	return (u64)(unsigned long)filp->private_data;
}

/* Index of @tid in p->writers[], or -1. */
static __always_inline int writer_slot(struct pipe_state *p, u32 tid)
{
	int i;

	for (i = 0; i < MAX_WRITERS; i++) {
		if (i >= p->nwriters)
			break;
		if (p->writers[i] == tid)
			return i;
	}
	return -1;
}

/* Index of @tid in p->readers[], or -1. */
static __always_inline int reader_slot(struct pipe_state *p, u32 tid)
{
	int i;

	for (i = 0; i < MAX_READERS; i++) {
		if (i >= p->nreaders)
			break;
		if (p->readers[i] == tid)
			return i;
	}
	return -1;
}

/* Bump @cnt and report whether this call admitted the task.  A task is
 * admitted exactly once, so the caller sets the pending bit on the true
 * return only.
 */
static __always_inline bool just_admitted(u8 *cnt)
{
	if (*cnt > HINT_THRESHOLD)
		return false;
	if (*cnt < COUNT_MAX)
		*cnt = *cnt + 1;
	return *cnt > HINT_THRESHOLD;
}

/* Hint @tid against @anchor_task; clear its pending bit either way. */
static __always_inline void link_member(struct pipe_state *p, u32 bit, u32 tid,
					struct task_struct *anchor_task,
					struct hint_stats *s,
					struct hint_metrics *m)
{
	struct task_struct *t;

	p->pending = p->pending & ~bit;

	t = bpf_task_from_pid(tid);
	if (!t) {
		if (s)
			s->skipped++;
		return;
	}

	if (m)
		m->submits++;
	if (scg_bpf_submit_hint_tsk(anchor_task, t) == 0) {
		if (s)
			s->accepted++;
	}
	bpf_task_release(t);
}

/* Link every admitted member that is not linked yet.  The first pending one
 * becomes the anchor if there is none; it is a member by definition, so its
 * own bit is cleared rather than linked to itself.
 */
static __always_inline void link_pending(struct pipe_state *p,
					 struct hint_stats *s,
					 struct hint_metrics *m)
{
	struct task_struct *anchor_task;
	int i;

	if (!p->pending)
		return;

	if (!p->anchor) {
		for (i = 0; i < MAX_MEMBERS; i++) {
			if (p->pending & (1u << i))
				break;
		}
		if (i >= MAX_MEMBERS) {
			p->pending = 0;
			return;
		}
		p->anchor = (i < MAX_WRITERS) ? p->writers[i] :
					       p->readers[i - MAX_WRITERS];
		p->pending = p->pending & ~(1u << i);
		if (!p->pending)
			return;
	}

	anchor_task = bpf_task_from_pid(p->anchor);
	if (!anchor_task) {
		/* The anchor is gone; forget it and pick a new one next time. */
		p->anchor = 0;
		return;
	}

	for (i = 0; i < MAX_MEMBERS; i++) {
		u32 bit = 1u << i;
		u32 tid;

		if (!p->pending)
			break;
		if (!(p->pending & bit))
			continue;
		if (i < MAX_WRITERS) {
			if (i >= p->nwriters)
				continue;
			tid = p->writers[i];
		} else {
			if (i - MAX_WRITERS >= p->nreaders)
				continue;
			tid = p->readers[i - MAX_WRITERS];
		}
		if (tid == p->anchor) {
			p->pending = p->pending & ~bit;
			continue;
		}
		link_member(p, bit, tid, anchor_task, s, m);
	}

	bpf_task_release(anchor_task);
}

SEC("fentry/anon_pipe_write")
int BPF_PROG(pipe_write, struct kiocb *iocb, struct iov_iter *from)
{
	struct hint_metrics *m;
	struct pipe_state *p;
	u64 id = pipe_id(iocb);
	u32 zero = 0;
	u32 me;
	int i;

	m = bpf_map_lookup_elem(&metrics, &zero);
	if (m)
		m->write_calls++;

	if (!id)
		return 0;

	me = (u32)bpf_get_current_pid_tgid();	/* low half: the tid */
	p = bpf_map_lookup_elem(&pipes, &id);
	if (!p) {
		struct hint_stats *s;
		struct pipe_state fresh = {};

		fresh.writers[0] = me;
		fresh.nwriters = 1;
		fresh.wcnt[0] = 1;
		bpf_map_update_elem(&pipes, &id, &fresh, BPF_NOEXIST);
		s = bpf_map_lookup_elem(&stats, &zero);
		if (s)
			s->new_pipes++;
		return 0;
	}

	i = writer_slot(p, me);
	if (i < 0) {
		/* writers[] full: drop this task rather than track it. */
		if (p->nwriters >= MAX_WRITERS) {
			struct hint_stats *s = bpf_map_lookup_elem(&stats, &zero);

			if (s)
				s->slots_full++;
			return 0;
		}
		i = p->nwriters;
		p->writers[i] = me;
		p->wcnt[i] = 1;
		p->nwriters = p->nwriters + 1;
		return 0;
	}

	if (just_admitted(&p->wcnt[i]))
		p->pending = p->pending | (1u << i);

	if (p->pending) {
		struct hint_stats *s = bpf_map_lookup_elem(&stats, &zero);

		link_pending(p, s, m);
	}
	return 0;
}

SEC("fentry/anon_pipe_read")
int BPF_PROG(pipe_read, struct kiocb *iocb, struct iov_iter *to)
{
	struct hint_metrics *m;
	struct pipe_state *p;
	u64 id = pipe_id(iocb);
	u32 zero = 0;
	u32 me_pid;
	int j;

	m = bpf_map_lookup_elem(&metrics, &zero);
	if (m)
		m->read_calls++;

	if (!id)
		return 0;

	p = bpf_map_lookup_elem(&pipes, &id);
	me_pid = (u32)bpf_get_current_pid_tgid();
	if (!p) {
		if (m)
			m->read_noop++;
		return 0;
	}

	j = reader_slot(p, me_pid);
	if (j < 0) {
		/* readers[] full: drop this task rather than track it. */
		if (p->nreaders >= MAX_READERS) {
			if (m)
				m->read_noop++;
			return 0;
		}
		j = p->nreaders;
		p->readers[j] = me_pid;
		p->rcnt[j] = 1;
		p->nreaders = p->nreaders + 1;
		if (m)
			m->read_noop++;
		return 0;
	}

	if (just_admitted(&p->rcnt[j]))
		p->pending = p->pending | (1u << (MAX_WRITERS + j));

	if (p->pending) {
		struct hint_stats *s = bpf_map_lookup_elem(&stats, &zero);

		link_pending(p, s, m);
	} else if (m) {
		m->read_noop++;
	}
	return 0;
}

char LICENSE[] SEC("license") = "GPL";
