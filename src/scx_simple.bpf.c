/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A simple scheduler.
 *
 * By default, it operates as a simple global weighted vtime scheduler and can
 * be switched to FIFO scheduling. It also demonstrates the following niceties.
 *
 * - Statistics tracking how many tasks are queued to local and global dsq's.
 * - Termination notification for userspace.
 *
 * While very simple, this scheduler should work reasonably well on CPUs with a
 * uniform L3 cache topology. While preemption is not implemented, the fact that
 * the scheduling queue is shared across all CPUs means that whatever is at the
 * front of the queue is likely to be executed fairly quickly given enough
 * number of CPUs. The FIFO scheduling mode may be beneficial to some workloads
 * but comes with the usual problems with FIFO scheduling where saturating
 * threads can easily drown out interactive ones.
 *
 * Copyright (c) 2022 Meta Platforms, Inc. and affiliates.
 * Copyright (c) 2022 Tejun Heo <tj@kernel.org>
 * Copyright (c) 2022 David Vernet <dvernet@meta.com>
 */
#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

const volatile bool fifo_sched;

static u64 vtime_now;
UEI_DEFINE(uei);

/*
 * Built-in DSQs such as SCX_DSQ_GLOBAL cannot be used as priority queues
 * (meaning, cannot be dispatched to with scx_bpf_dsq_insert_vtime()). We
 * therefore create a separate DSQ with ID 0 that we dispatch to and consume
 * from. If scx_simple only supported global FIFO scheduling, then we could just
 * use SCX_DSQ_GLOBAL.
 */
#define SHARED_DSQ 0

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(u32));
	__uint(value_size, sizeof(u64));
	__uint(max_entries, 2);			/* [local, global] */
} stats SEC(".maps");

static void stat_inc(u32 idx)
{
	u64 *cnt_p = bpf_map_lookup_elem(&stats, &idx);
	if (cnt_p)
		(*cnt_p)++;
}
/* what we remember about each task */
struct task_ctx {
	u64 started_at;	/* when it last got a CPU */
	u64 run_sum;	/* run time since it last slept */
	u64 avg_run;	/* average run time between sleeps */
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_ctx);
} task_ctxs SEC(".maps");

#define INTERACTIVE_DSQ	1
#define BATCH_DSQ	2
#define LIMIT_NS	2000000ULL	/* 2 ms */
#define BATCH_SLICE_NS	3000000ULL	/* 3 ms */

s32 BPF_STRUCT_OPS(simple_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags)
{
	bool is_idle = false;
	s32 cpu;

	cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);
	if (is_idle) {
		stat_inc(0);	/* count local queueing */
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SCX_SLICE_DFL, 0);
	}

	return cpu;
}

u64 nr_interactive, nr_batch;
void BPF_STRUCT_OPS(simple_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct task_ctx *tctx;
	u64 dsq = INTERACTIVE_DSQ;	/* new tasks start here */

	stat_inc(1);

	tctx = bpf_task_storage_get(&task_ctxs, p, 0, 0);
	if (tctx && (tctx->avg_run >= LIMIT_NS || tctx->run_sum >= LIMIT_NS))
		dsq = BATCH_DSQ;
    if (dsq == BATCH_DSQ)
		__sync_fetch_and_add(&nr_batch, 1);
	else
		__sync_fetch_and_add(&nr_interactive, 1);
	u64 slice = dsq == BATCH_DSQ ? BATCH_SLICE_NS : SCX_SLICE_DFL;

	scx_bpf_dsq_insert(p, dsq, slice, enq_flags);
}

#define BUDGET_NS	12000000ULL	/* 12 ms of interactive time */

/* one tally per CPU: interactive tasks served in a row */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, u64);
} served SEC(".maps");

void BPF_STRUCT_OPS(simple_dispatch, s32 cpu, struct task_struct *prev)
{
		u32 zero = 0;
	u64 *tally = bpf_map_lookup_elem(&served, &zero);

	if (!tally)
		return;

	/* batch's turn, if one is waiting */
	if (*tally >= BUDGET_NS && scx_bpf_dsq_move_to_local(BATCH_DSQ)) {
		*tally = 0;
		return;
	}
    if (scx_bpf_dsq_move_to_local(INTERACTIVE_DSQ))
		return;
	
	/* no interactive work: don't sit idle */
	if (scx_bpf_dsq_move_to_local(BATCH_DSQ))
		*tally = 0;
}



void BPF_STRUCT_OPS(simple_running, struct task_struct *p)
{
	struct task_ctx *tctx;

	tctx = bpf_task_storage_get(&task_ctxs, p, 0,
				    BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!tctx)
		return;

	tctx->started_at = bpf_ktime_get_ns();
}

void BPF_STRUCT_OPS(simple_stopping, struct task_struct *p, bool runnable)
{
	struct task_ctx *tctx;

	tctx = bpf_task_storage_get(&task_ctxs, p, 0, 0);
	if (!tctx)
		return;

	u64 ran = bpf_ktime_get_ns() - tctx->started_at;
	u32 zero = 0;
	u64 *tally = bpf_map_lookup_elem(&served, &zero);

	/* charge interactive run time against the budget */
	if (tally && tctx->avg_run < LIMIT_NS && tctx->run_sum < LIMIT_NS)
		*tally += ran;

	tctx->run_sum += ran;

	/* a CPU hog may never sleep, so count the current run too */
	

	if (!runnable) {	/* going to sleep */
		tctx->avg_run = tctx->avg_run ?
			(tctx->avg_run * 3 + tctx->run_sum) / 4 : tctx->run_sum;
		tctx->run_sum = 0;
	}
}

void BPF_STRUCT_OPS(simple_enable, struct task_struct *p)
{
	p->scx.dsq_vtime = vtime_now;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(simple_init)
{
		s32 ret = scx_bpf_create_dsq(INTERACTIVE_DSQ, -1);

	if (ret)
		return ret;
	return scx_bpf_create_dsq(BATCH_DSQ, -1);
}

void BPF_STRUCT_OPS(simple_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(simple_ops,
	       .select_cpu		= (void *)simple_select_cpu,
	       .enqueue			= (void *)simple_enqueue,
	       .dispatch		= (void *)simple_dispatch,
	       .running			= (void *)simple_running,
	       .stopping		= (void *)simple_stopping,
	       .enable			= (void *)simple_enable,
	       .init			= (void *)simple_init,
	       .exit			= (void *)simple_exit,
	       .name			= "twoqueue");
