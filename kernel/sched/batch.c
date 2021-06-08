// SPDX-License-Identifier: GPL-2.0
/*
 * Batch Scheduling Class (SCHED_BT)
 */
#include <linux/sched.h>
#include <linux/cpumask.h>
#include <linux/slab.h>
#include <linux/profile.h>
#include <linux/interrupt.h>
#include <linux/mempolicy.h>
#include <linux/migrate.h>
#include <linux/task_work.h>

#include <trace/events/sched.h>
#include "sched.h"
#include "fair.h"

static int idle_balance_bt(struct rq *rq, struct rq_flags *rf);

const struct sched_class bt_sched_class;

static inline struct task_struct *bt_task_of(struct sched_bt_entity *bt_se)
{
	return container_of(bt_se, struct task_struct, bt);
}

static inline struct rq *rq_of_bt_rq(struct bt_rq *bt_rq)
{
	return container_of(bt_rq, struct rq, bt);
}

#define bt_entity_is_task(bt)	1

#define for_each_sched_bt_entity(bt) \
		for (; bt; bt = NULL)

static inline struct bt_rq *task_bt_rq(struct task_struct *p)
{
	return &task_rq(p)->bt;
}

static inline struct bt_rq *bt_rq_of(struct sched_bt_entity *bt_se)
{
	struct task_struct *p = bt_task_of(bt_se);
	struct rq *rq = task_rq(p);

	return &rq->bt;
}

static inline struct sched_bt_entity *
parent_bt_entity(struct sched_bt_entity *bt)
{
	return NULL;
}

/**************************************************************
 * Scheduling class tree data structure manipulation methods:
 */

static inline int bt_entity_before(struct sched_bt_entity *a,
				   struct sched_bt_entity *b)
{
	return (s64)(a->vruntime - b->vruntime) < 0;
}

static void update_bt_min_vruntime(struct bt_rq *bt_rq)
{
	u64 vruntime = bt_rq->min_vruntime;

	if (bt_rq->curr)
		vruntime = bt_rq->curr->vruntime;

	if (bt_rq->rb_leftmost) {
		struct sched_bt_entity *bt_se = rb_entry(
			bt_rq->rb_leftmost, struct sched_bt_entity, run_node);

		if (!bt_rq->curr)
			vruntime = bt_se->vruntime;
		else
			vruntime = min_vruntime(vruntime, bt_se->vruntime);
	}

	/* ensure we never gain time by being placed backwards. */
	bt_rq->min_vruntime = max_vruntime(bt_rq->min_vruntime, vruntime);
#ifndef CONFIG_64BIT
	smp_wmb();
	bt_rq->min_vruntime_copy = bt_rq->min_vruntime;
#endif
}

static void __enqueue_bt_entity(struct bt_rq *bt_rq,
				struct sched_bt_entity *bt_se)
{
	struct rb_node **link = &bt_rq->tasks_timeline.rb_node;
	struct rb_node *parent = NULL;
	struct sched_bt_entity *entry;
	int leftmost = 1;

	/*
	 * Find the right place in the rbtree:
	 */
	while (*link) {
		parent = *link;
		entry = rb_entry(parent, struct sched_bt_entity, run_node);
		/*
		 * We dont care about collisions. Nodes with
		 * the same key stay together.
		 */
		if (bt_entity_before(bt_se, entry)) {
			link = &parent->rb_left;
		} else {
			link = &parent->rb_right;
			leftmost = 0;
		}
	}

	/*
	 * Maintain a cache of leftmost tree entries (it is frequently
	 * used):
	 */
	if (leftmost)
		bt_rq->rb_leftmost = &bt_se->run_node;

	rb_link_node(&bt_se->run_node, parent, link);
	rb_insert_color(&bt_se->run_node, &bt_rq->tasks_timeline);
}

static void __dequeue_bt_entity(struct bt_rq *bt_rq,
				struct sched_bt_entity *bt_se)
{
	if (bt_rq->rb_leftmost == &bt_se->run_node) {
		struct rb_node *next_node;

		next_node = rb_next(&bt_se->run_node);
		bt_rq->rb_leftmost = next_node;
	}

	rb_erase(&bt_se->run_node, &bt_rq->tasks_timeline);
}

struct sched_bt_entity *__pick_first_bt_entity(struct bt_rq *bt_rq)
{
	struct rb_node *left = bt_rq->rb_leftmost;

	if (!left)
		return NULL;

	return rb_entry(left, struct sched_bt_entity, run_node);
}

/*
 * delta /= w
 */
static inline unsigned long calc_delta_bt(unsigned long delta,
					  struct sched_bt_entity *bt_se)
{
	if (unlikely(bt_se->load.weight != NICE_0_LOAD))
		delta = __calc_delta(delta, NICE_0_LOAD, &bt_se->load);

	return delta;
}

/*
 * We calculate the wall-time slice from the period by taking a part
 * proportional to the weight.
 *
 * s = p*P[w/rw]
 */
static u64 sched_bt_slice(struct bt_rq *bt_rq, struct sched_bt_entity *se)
{
	u64 slice = __sched_period(bt_rq->nr_running + !se->on_rq);

	for_each_sched_bt_entity(se) {
		struct load_weight *load;
		struct load_weight lw;

		bt_rq = bt_rq_of(se);
		load = &bt_rq->load;

		if (unlikely(!se->on_rq)) {
			lw = bt_rq->load;

			update_load_add(&lw, se->load.weight);
			load = &lw;
		}
		slice = __calc_delta(slice, se->load.weight, load);
	}
	return slice;
}

/*
 * We calculate the vruntime slice of a to-be-inserted task.
 *
 * vs = s/w
 */
static u64 sched_bt_vslice(struct bt_rq *bt_rq, struct sched_bt_entity *se)
{
	return calc_delta_bt(sched_bt_slice(bt_rq, se), se);
}

static unsigned long wakeup_gran_bt(struct sched_bt_entity *curr,
				    struct sched_bt_entity *se)
{
	unsigned long gran = sysctl_sched_wakeup_granularity;

	return calc_delta_bt(gran, se);
}

static int wakeup_preempt_bt_entity(struct sched_bt_entity *curr,
				    struct sched_bt_entity *se)
{
	s64 gran, vdiff = curr->vruntime - se->vruntime;

	if (vdiff <= 0)
		return -1;

	gran = wakeup_gran_bt(curr, se);
	if (vdiff > gran)
		return 1;

	return 0;
}

static inline void __update_curr_bt(struct bt_rq *bt_rq,
				    struct sched_bt_entity *curr,
				    unsigned long delta_exec)
{
	unsigned long delta_exec_weighted;

	curr->sum_exec_runtime += delta_exec;
	delta_exec_weighted = calc_delta_bt(delta_exec, curr);

	curr->vruntime += delta_exec_weighted;
	update_bt_min_vruntime(bt_rq);
}

static void update_curr_bt(struct bt_rq *bt_rq)
{
	struct sched_bt_entity *curr = bt_rq->curr;
	u64 now = rq_of_bt_rq(bt_rq)->clock_task;
	unsigned long delta_exec;

	if (unlikely(!curr))
		return;

	delta_exec = (unsigned long)(now - curr->exec_start);
	if (!delta_exec)
		return;

	__update_curr_bt(bt_rq, curr, delta_exec);
	curr->exec_start = now;

	if (bt_entity_is_task(curr)) {
		struct task_struct *curtask = bt_task_of(curr);

		trace_sched_stat_runtime(curtask, delta_exec, curr->vruntime);
		cpuacct_charge(curtask, delta_exec);
	}
}

static void update_curr_cb_bt(struct rq *rq)
{
	update_curr_bt(bt_rq_of(&rq->curr->bt));
}

/*
 * We are picking a new current task - update its stats:
 */
static inline void update_stats_curr_start_bt(struct bt_rq *bt_rq,
					      struct sched_bt_entity *se)
{
	/*
	 * We are starting a new run period:
	 */
	se->exec_start = rq_of_bt_rq(bt_rq)->clock_task;
}

static void account_bt_entity_enqueue(struct bt_rq *bt_rq,
				      struct sched_bt_entity *se)
{
	update_load_add(&bt_rq->load, se->load.weight);

	bt_rq->nr_running++;
}

static void account_bt_entity_dequeue(struct bt_rq *bt_rq,
				      struct sched_bt_entity *se)
{
	update_load_sub(&bt_rq->load, se->load.weight);

	bt_rq->nr_running--;
}

void place_bt_entity(struct bt_rq *bt_rq, struct sched_bt_entity *se,
			    int initial)
{
	u64 vruntime = bt_rq->min_vruntime;

	/*
	 * The 'current' period is already promised to the current tasks,
	 * however the extra weight of the new task will slow them down a
	 * little, place the new task so that it fits in the slot that
	 * stays open at the end.
	 */
	if (initial && sched_feat(START_DEBIT))
		vruntime += sched_bt_vslice(bt_rq, se);

	/* sleeps up to a single latency don't count. */
	if (!initial) {
		unsigned long thresh = sysctl_sched_latency;

		/*
		 * Halve their sleep time's effect, to allow
		 * for a gentler effect of sleepers:
		 */
		if (sched_feat(GENTLE_FAIR_SLEEPERS))
			thresh >>= 1;

		vruntime -= thresh;
	}

	/* ensure we never gain time by being placed backwards. */
	se->vruntime = max_vruntime(se->vruntime, vruntime);
}

static void enqueue_bt_entity(struct bt_rq *bt_rq, struct sched_bt_entity *se,
			      int flags)
{
	/*
	 * Update the normalized vruntime before updating min_vruntime
	 * through callig update_curr().
	 */
	if (!(flags & ENQUEUE_WAKEUP) || (flags & ENQUEUE_MIGRATED))
		se->vruntime += bt_rq->min_vruntime;

	/*
	 * Update run-time statistics of the 'current'.
	 */
	update_curr_bt(bt_rq);
	account_bt_entity_enqueue(bt_rq, se);

	if (flags & ENQUEUE_WAKEUP)
		place_bt_entity(bt_rq, se, 0);

	if (se != bt_rq->curr)
		__enqueue_bt_entity(bt_rq, se);
	se->on_rq = 1;
}

static void dequeue_bt_entity(struct bt_rq *bt_rq, struct sched_bt_entity *se,
			      int flags)
{
	/*
	 * Update run-time statistics of the 'current'.
	 */
	update_curr_bt(bt_rq);

	if (se != bt_rq->curr)
		__dequeue_bt_entity(bt_rq, se);
	se->on_rq = 0;
	account_bt_entity_dequeue(bt_rq, se);

	/*
	 * Normalize the entity after updating the min_vruntime because the
	 * update can refer to the ->curr item and we need to reflect this
	 * movement in our normalized position.
	 */
	if (!(flags & DEQUEUE_SLEEP))
		se->vruntime -= bt_rq->min_vruntime;

	update_bt_min_vruntime(bt_rq);
}

/*
 * Preempt the current task with a newly woken task if needed:
 */
static void check_preempt_tick_bt(struct bt_rq *bt_rq,
				  struct sched_bt_entity *curr)
{
	unsigned long ideal_runtime, delta_exec;
	struct sched_bt_entity *se;
	s64 delta;

	ideal_runtime = sched_bt_slice(bt_rq, curr);
	delta_exec = curr->sum_exec_runtime - curr->prev_sum_exec_runtime;
	if (delta_exec > ideal_runtime) {
		resched_curr(rq_of_bt_rq(bt_rq));
		return;
	}

	/*
	 * Ensure that a task that missed wakeup preemption by a
	 * narrow margin doesn't have to wait for a full slice.
	 * This also mitigates buddy induced latencies under load.
	 */
	if (delta_exec < sysctl_sched_min_granularity)
		return;

	se = __pick_first_bt_entity(bt_rq);
	delta = curr->vruntime - se->vruntime;

	if (delta < 0)
		return;

	if (delta > ideal_runtime)
		resched_curr(rq_of_bt_rq(bt_rq));
}

static void set_next_bt_entity(struct bt_rq *bt_rq, struct sched_bt_entity *se)
{
	/* 'current' is not kept within the tree. */
	if (se->on_rq) {
		/*
		 * Any task has to be enqueued before it get to execute on
		 * a CPU. So account for the time it spent waiting on the
		 * runqueue.
		 */
		__dequeue_bt_entity(bt_rq, se);
	}

	update_stats_curr_start_bt(bt_rq, se);
	bt_rq->curr = se;
	se->prev_sum_exec_runtime = se->sum_exec_runtime;
}

static struct sched_bt_entity *pick_next_bt_entity(struct bt_rq *bt_rq)
{
	struct sched_bt_entity *se = __pick_first_bt_entity(bt_rq);
	return se;
}

static void put_prev_bt_entity(struct bt_rq *bt_rq,
			       struct sched_bt_entity *prev)
{
	if (prev->on_rq)
		update_curr_bt(bt_rq);

	if (prev->on_rq)
		__enqueue_bt_entity(bt_rq, prev);

	bt_rq->curr = NULL;
}

static void bt_entity_tick(struct bt_rq *bt_rq, struct sched_bt_entity *curr,
			   int queued)
{
	/*
	 * Update run-time statistics of the 'current'.
	 */
	update_curr_bt(bt_rq);

#ifdef CONFIG_SCHED_HRTICK
	/*
	 * queued ticks are scheduled to match the slice, so don't bother
	 * validating it and just reschedule.
	 */
	if (queued) {
		resched_curr(rq_of_bt_rq(bt_rq));
		return;
	}
#endif

	if (bt_rq->nr_running > 1)
		check_preempt_tick_bt(bt_rq, curr);
}

static void enqueue_task_bt(struct rq *rq, struct task_struct *p, int flags)
{
	struct bt_rq *bt_rq;
	struct sched_bt_entity *se = &p->bt;

	if (se->on_rq)
		return;

	bt_rq = bt_rq_of(se);
	enqueue_bt_entity(bt_rq, se, flags);
	bt_rq->h_nr_running++;

	rq->bt_nr_running++;
	add_nr_running(rq, 1);
	list_add(&se->group_node, &rq_of_bt_rq(bt_rq)->bt_tasks);
}

static void dequeue_task_bt(struct rq *rq, struct task_struct *p, int flags)
{
	struct bt_rq *bt_rq;
	struct sched_bt_entity *se = &p->bt;

	bt_rq = bt_rq_of(se);
	dequeue_bt_entity(bt_rq, se, flags);
	bt_rq->h_nr_running--;

	sub_nr_running(rq, 1);
	rq->bt_nr_running--;
	list_del_init(&se->group_node);
}

#ifdef CONFIG_SMP

/**
 * idle_cpu - is a given cpu idle currently?
 * @cpu: the processor in question.
 */
static int idle_cpu_bt(int cpu)
{
	struct rq *rq = cpu_rq(cpu);

	if (rq->curr != rq->idle)
		return 0;

	if (rq->nr_running)
		return 0;

#ifdef CONFIG_SMP
	if (!llist_empty(&rq->wake_list))
		return 0;
#endif

	return 1;
}

static int select_idle_cpu(struct task_struct *p, int target)
{
	struct sched_domain *sd;
	struct sched_group *sg;
	int i = task_cpu(p);

	if (idle_cpu_bt(target))
		return target;

	if (i != target && cpus_share_cache(i, target) && idle_cpu_bt(i))
		return i;

	sd = rcu_dereference(per_cpu(sd_llc, target));
	for_each_lower_domain(sd) {
		sg = sd->groups;
		do {
			if (!cpumask_intersects(sched_group_span(sg),
						p->cpus_ptr))
				goto next;

			for_each_cpu(i, sched_group_span(sg)) {
				if (idle_cpu_bt(i) &&
				    cpumask_test_cpu(i, p->cpus_ptr)) {
					target = i;
					goto done;
				}
			}
next:
			sg = sg->next;
		} while (sg != sd->groups);
	}

done:
	return target;
}

static int select_task_rq_bt(struct task_struct *p, int prev_cpu, int sd_flag,
			     int wake_flags)
{
	int new_cpu = smp_processor_id();

	if (p->nr_cpus_allowed == 1)
		return prev_cpu;

	rcu_read_lock();

	new_cpu = select_idle_cpu(p, prev_cpu);

	rcu_read_unlock();

	return new_cpu;
}
#endif

/*
 * Preempt the current task with a newly woken task if needed:
 */
static void check_preempt_wakeup_bt(struct rq *rq, struct task_struct *p,
				    int wake_flags)
{
	struct task_struct *curr = rq->curr;
	struct sched_bt_entity *se = &curr->bt, *pse = &p->bt;

	if (unlikely(se == pse))
		return;

	if (test_tsk_need_resched(curr))
		return;

	update_curr_bt(bt_rq_of(se));
	WARN_ON_ONCE(!pse);
	if (wakeup_preempt_bt_entity(se, pse) == 1)
		goto preempt;
	return;

preempt:
	resched_curr(rq);
}

static struct task_struct *
pick_next_task_bt(struct rq *rq, struct task_struct *prev, struct rq_flags *rf)
{
	struct task_struct *p;
	struct bt_rq *bt_rq;
	struct sched_bt_entity *se;
	int new_tasks;

	bt_rq = &rq->bt;

	if (!bt_rq->nr_running) {
		if (!rf)
			return NULL;

		new_tasks = idle_balance_bt(rq, rf);
		if (new_tasks < 0)
			return RETRY_TASK;
		if (new_tasks == 0)
			return NULL;

		return NULL;
	}
	if (prev)
		put_prev_task(rq, prev);

	se = pick_next_bt_entity(bt_rq);
	set_next_bt_entity(bt_rq, se);
	p = bt_task_of(se);

	return p;
}

/*
 * Account for a descheduled task:
 */
static void put_prev_task_bt(struct rq *rq, struct task_struct *prev)
{
	struct sched_bt_entity *se = &prev->bt;
	struct bt_rq *bt_rq;

	bt_rq = bt_rq_of(se);
	put_prev_bt_entity(bt_rq, se);
}

#ifdef CONFIG_SMP
static void rq_online_bt(struct rq *rq)
{
}

static void rq_offline_bt(struct rq *rq)
{
}
#endif /* CONFIG_SMP */

/*
 * scheduler tick hitting a task of our scheduling class:
 */
static void task_tick_bt(struct rq *rq, struct task_struct *curr, int queued)
{
	struct bt_rq *bt_rq;
	struct sched_bt_entity *se = &curr->bt;

	bt_rq = bt_rq_of(se);
	bt_entity_tick(bt_rq, se, queued);
}

/*
 * called on fork with the child task as argument from the parent's context
 *  - child not yet on the tasklist
 *  - preemption disabled
 */
static void task_fork_bt(struct task_struct *p)
{
	struct bt_rq *bt_rq;
	struct sched_bt_entity *se = &p->bt, *curr;
	struct rq *rq = this_rq();
	unsigned long flags;

	raw_spin_lock_irqsave(&rq->lock, flags);

	update_rq_clock(rq);

	bt_rq = task_bt_rq(current);
	curr = bt_rq->curr;

	update_curr_bt(bt_rq);

	if (curr)
		se->vruntime = curr->vruntime;
	place_bt_entity(bt_rq, se, 1);

	if (sysctl_sched_child_runs_first && curr &&
	    bt_entity_before(curr, se)) {
		swap(curr->vruntime, se->vruntime);
		resched_curr(rq);
	}

	se->vruntime -= bt_rq->min_vruntime;

	raw_spin_unlock_irqrestore(&rq->lock, flags);
}

/*
 * Priority of the task has changed. Check to see if we preempt
 * the current task.
 */
static void prio_changed_bt(struct rq *rq, struct task_struct *p, int oldprio)
{
	if (!p->bt.on_rq)
		return;

	if (rq->curr == p) {
		if (p->prio > oldprio)
			resched_curr(rq);
	} else
		check_preempt_curr(rq, p, 0);
}

static void switched_from_bt(struct rq *rq, struct task_struct *p)
{
	struct sched_bt_entity *se = &p->bt;
	struct bt_rq *bt_rq = bt_rq_of(se);

	if (!p->on_rq && p->state != TASK_RUNNING) {
		place_bt_entity(bt_rq, se, 0);
		se->vruntime -= bt_rq->min_vruntime;
	}
}

static void switched_to_bt(struct rq *rq, struct task_struct *p)
{
	WARN_ON_ONCE(!bt_prio(p->static_prio));

	if (!p->bt.on_rq)
		return;
	if (rq->curr == p)
		resched_curr(rq);
	else
		check_preempt_curr(rq, p, 0);
}

static int balance_bt(struct rq *rq, struct task_struct *prev,
		      struct rq_flags *rf)
{
	if (rq->bt_nr_running)
		return 1;

	return idle_balance_bt(rq, rf) != 0;
}

/* Account for a task changing its policy or group.
 *
 * This routine is mostly called to set cfs_rq->curr field when a task
 * migrates between groups/classes.
 */
static void set_next_task_bt(struct rq *rq, struct task_struct *p, bool first)
{
	struct sched_bt_entity *se = &p->bt;
	struct bt_rq *bt_rq = bt_rq_of(se);

	set_next_bt_entity(bt_rq, se);
}

void init_bt_rq(struct bt_rq *bt_rq)
{
	bt_rq->tasks_timeline = RB_ROOT;
	bt_rq->min_vruntime = (u64)(-(1LL << 20));
#ifndef CONFIG_64BIT
	bt_rq->min_vruntime_copy = bt_rq->min_vruntime;
#endif
}

static unsigned int get_rr_interval_bt(struct rq *rq, struct task_struct *task)
{
	struct sched_bt_entity *se = &task->bt;
	unsigned int rr_interval = 0;

	/*
	 * Time slice is 0 for SCHED_OTHER tasks that are on an otherwise
	 * idle runqueue:
	 */
	if (rq->bt.load.weight)
		rr_interval = NS_TO_JIFFIES(sched_bt_slice(bt_rq_of(se), se));

	return rr_interval;
}

static void yield_task_bt(struct rq *rq)
{
}

#define BT_WEIGHT 10
#define CFS_WEIGHT 1000
#define BT_INTERVAL_FACTOR 32
unsigned int sysctl_sched_bt_load_balance_interval_min_ms = 64;
unsigned int sysctl_sched_bt_load_balance_interval_max_ms = 1024;

static u64 get_balance_load(struct rq *rq)
{
	return rq->cfs.h_nr_running * CFS_WEIGHT +
		rq->bt.h_nr_running * BT_WEIGHT;
}

struct rq *find_busiest_rq(struct rq *this_rq, struct cpumask *mask)
{
	int cpu, this_cpu = cpu_of(this_rq), busiest_cpu = -1;
	u64 load, busiest_load = 0;
	struct rq *rq;

	for_each_cpu(cpu, mask) {
		rq = cpu_rq(cpu);
		if (cpu != this_cpu && rq->bt.h_nr_running > 0) {
			load = get_balance_load(rq);
			if (load > busiest_load) {
				busiest_load = load;
				busiest_cpu = cpu;
			}
		}
	}

	if (busiest_cpu != -1)
		return cpu_rq(busiest_cpu);
	else
		return NULL;
}

static int can_migrate_bt(struct rq *dst_rq, struct rq *src_rq,
			  struct task_struct *p)
{
	if (!cpumask_test_cpu(dst_rq->cpu, p->cpus_ptr) ||
			task_running(src_rq, p))
		return 0;
	return 1;
}

int load_balance_bt(struct rq *this_rq, struct cpumask *mask)
{
	unsigned long flags;
	int this_cpu = cpu_of(this_rq);
	struct list_head *tasks;
	unsigned int loop, loop_max;
	struct rq *src_rq;
	u64 this_load, busiest_load;
	struct task_struct *p;
	int ld_moved = 0;
	struct cpumask cpus;

	cpumask_and(&cpus, mask, cpu_active_mask);
	src_rq = find_busiest_rq(this_rq, &cpus);
	if (src_rq == NULL)
		goto out;

	this_load = get_balance_load(this_rq);
	busiest_load = get_balance_load(src_rq);
	if (this_load >= busiest_load)
		goto out;

	local_irq_save(flags);
	double_rq_lock(this_rq, src_rq);
	tasks = &src_rq->bt_tasks;

	loop_max = src_rq->bt.h_nr_running;
	loop = 0;
	while (!list_empty(tasks)) {
		loop++;
		if (loop > loop_max)
			goto unlock;

		p = list_last_entry(tasks, struct task_struct, bt.group_node);
		if (can_migrate_bt(this_rq, src_rq, p)) {
			deactivate_task(src_rq, p, 0);
			set_task_cpu(p, this_cpu);
			activate_task(this_rq, p, 0);
			ld_moved++;
			this_load = get_balance_load(this_rq);
			busiest_load = get_balance_load(src_rq);
			if (this_load >= busiest_load)
				goto unlock;
		} else {
			list_move(&p->bt.group_node, tasks);
		}
	}

unlock:
		double_rq_unlock(this_rq, src_rq);
		local_irq_restore(flags);
out:
	return ld_moved;
}

static unsigned long get_sd_balance_interval_bt(struct cpumask *mask)
{
	unsigned long interval = cpumask_weight(mask) * BT_INTERVAL_FACTOR;

	interval = clamp(interval,
		(unsigned long)sysctl_sched_bt_load_balance_interval_min_ms,
		(unsigned long)sysctl_sched_bt_load_balance_interval_max_ms);
	interval = msecs_to_jiffies(interval);

	return interval;
}

static void rebalance_domains_bt(struct rq *rq)
{
	struct sched_domain *sd;
	int cpu = cpu_of(rq);
	struct cpumask *mask;
	unsigned long interval;

	if (rq->nr_running > rq->bt_nr_running)
		return;

	rcu_read_lock();
	for_each_domain(cpu, sd) {
		mask = sched_domain_span(sd);
		interval = get_sd_balance_interval_bt(mask);
		if (time_after_eq(jiffies, sd->last_balance_bt + interval)) {
			load_balance_bt(rq, mask);
			sd->last_balance_bt = jiffies;
		}
	}
	rcu_read_unlock();
	rq->last_balance_bt = jiffies;
}

static __latent_entropy void run_rebalance_domains_bt(struct softirq_action *h)
{
	struct rq *this_rq = this_rq();

	rebalance_domains_bt(this_rq);
}

void trigger_load_balance_bt(struct rq *rq)
{
	unsigned long interval;
	struct bt_rq *bt_rq;

	bt_rq = &rq->bt;

	interval = msecs_to_jiffies(
			sysctl_sched_bt_load_balance_interval_min_ms);
	if (time_after_eq(jiffies, rq->last_balance_bt + interval))
		raise_softirq(SCHED_SOFTIRQ_BT);
}

static int
idle_balance_bt(struct rq *rq, struct rq_flags *rf)
{
	int this_cpu = cpu_of(rq);
	struct sched_domain *sd;
	int ret;

	if (!cpu_active(this_cpu))
		return 0;

	rq_unpin_lock(rq, rf);
	raw_spin_unlock(&rq->lock);
	rcu_read_lock();
	for_each_domain(this_cpu, sd) {
		if (load_balance_bt(rq, sched_domain_span(sd)))
			break;
	}
	rcu_read_unlock();
	raw_spin_lock(&rq->lock);
	if (RQ_CFS_NR_RUNNING(rq))
		ret = -1;
	else
		ret = rq->bt_nr_running;
	rq_repin_lock(rq, rf);

	return ret;
}


/*
 * All the scheduling class methods:
 */
const struct sched_class bt_sched_class = {
	.next			= &idle_sched_class,
	.enqueue_task		= enqueue_task_bt,
	.dequeue_task		= dequeue_task_bt,
	.yield_task		= yield_task_bt,

	.check_preempt_curr	= check_preempt_wakeup_bt,
	.pick_next_task		= pick_next_task_bt,
	.put_prev_task		= put_prev_task_bt,
	.set_next_task		= set_next_task_bt,

#ifdef CONFIG_SMP
	.balance		= balance_bt,
	.select_task_rq		= select_task_rq_bt,
	.rq_online		= rq_online_bt,
	.rq_offline		= rq_offline_bt,
	.set_cpus_allowed	= set_cpus_allowed_common,
#endif
	.task_tick		= task_tick_bt,
	.task_fork		= task_fork_bt,

	.prio_changed		= prio_changed_bt,
	.switched_from		= switched_from_bt,
	.switched_to		= switched_to_bt,

	.get_rr_interval	= get_rr_interval_bt,
	.update_curr		= update_curr_cb_bt,
};

__init void init_sched_bt_class(void)
{
#ifdef CONFIG_SMP
	open_softirq(SCHED_SOFTIRQ_BT, run_rebalance_domains_bt);
#endif
}


