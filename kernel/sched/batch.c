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
#include "ht_isolate.h"

#include <linux/rue.h>

static int idle_balance_bt(struct rq *rq, struct rq_flags *rf);

const struct sched_class bt_sched_class;
unsigned int sysctl_cpu_qos;
unsigned int sysctl_idle_balance_bt_cost = 300000UL;

#ifdef CONFIG_BT_BANDWIDTH
struct bt_bandwidth def_bt_bandwidth;
void *bt_cpu_control_set;

int max_offline_rate = 100;
int min_offline_rate = 5;
#endif

static int rollback_to_normal(void)
{
	struct task_struct *p, *g;
	int ret = 0;
	struct sched_attr attr = {
		.sched_policy = SCHED_NORMAL,
	};

#ifdef CONFIG_BT_GROUP_SCHED
	struct task_struct *tsk;
	struct task_group *tg;
	struct cgroup_subsys_state *css;
	struct css_task_iter it;
#endif

	read_lock(&tasklist_lock);
	for_each_process_thread(g, p) {
		if (p->flags & PF_KTHREAD)
			continue;
		if (task_has_bt_policy(p)) {
#ifdef CONFIG_BT_GROUP_SCHED
			tg = p->sched_task_group;
			css = &tg->css;
			if (tg != &root_task_group && tg->offline) {
				tg->offline = 0;
				css_task_iter_start(css, 0, &it);
				while ((tsk = css_task_iter_next(&it))) {
					if (!rt_task(tsk)) {
						ret = __sched_setscheduler(
							tsk, &attr, false,
							false);
						if (ret)
							pr_err("task:%d change to normal failed\n",
							       p->pid);
					}
				}
				css_task_iter_end(&it);
			} else if (tg == &root_task_group) {
				ret = __sched_setscheduler(p, &attr, false,
							   false);
				if (ret)
					pr_err("task:%d change to normal failed\n",
					       p->pid);
			}
#else /* !CONFIG_BT_GROUP_SCHED */
			ret = __sched_setscheduler(p, &attr, false, false);
			if (ret)
				pr_err("task:%d change to normal failed\n", p->pid);
#endif /* CONFIG_BT_GROUP_SCHED */
		}
	}

	read_unlock(&tasklist_lock);

	return ret;
}

int sched_bt_disable_handler(struct ctl_table *table, int write,
		void __user *buffer, size_t *lenp,
		loff_t *ppos)
{
	int ret;
	static DEFINE_MUTEX(mutex_disable);


	mutex_lock(&rue_mutex);
	if (!READ_ONCE(rue_installed) && write) {
		ret = -ENODEV;
                pr_info("RUE kernel module not enabled or installed, "
                        "use QoS features only after RUE module is"
                        "loaded and enabled");
		goto out;
        }
	mutex_lock(&mutex_disable);
	ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);
	if (!ret && write) {
		switch (sysctl_cpu_qos) {
		case 0:
			pr_info("Disable BT scheduler\n");
			ret = rollback_to_normal();
			break;
		case 1:
			pr_info("Enable BT scheduler\n");
			break;
		}
	}
	mutex_unlock(&mutex_disable);
out:
	mutex_unlock(&rue_mutex);

	return ret;
}

/**************************************************************
 * BT operations on generic schedulable entities:
 */

#ifdef CONFIG_BT_GROUP_SCHED

/* cpu runqueue to which this cfs_rq is attached */
static inline struct rq *rq_of_bt_rq(struct bt_rq *bt_rq)
{
	return bt_rq->rq;
}

/* An entity is a task if it doesn't "own" a runqueue */
#define bt_entity_is_task(se) (!se->bt_my_q)

static inline struct task_struct *bt_task_of(struct sched_bt_entity *bt)
{
#ifdef CONFIG_SCHED_DEBUG
	WARN_ON_ONCE(!bt_entity_is_task(bt));
#endif
	return container_of(bt, struct task_struct, bt);
}

/* Walk up scheduling entities hierarchy */
#define for_each_sched_bt_entity(se) \
	for (; se; se = se->parent)

#define for_each_leaf_bt_rq_safe(rq, bt_rq, pos)			\
	list_for_each_entry_safe(bt_rq, pos, &rq->leaf_bt_rq_list,	\
				 leaf_bt_rq_list)

static inline struct bt_rq *task_bt_rq(struct task_struct *p)
{
	return p->bt.bt_rq;
}

/* runqueue on which this entity is (to be) queued */
static inline struct bt_rq *bt_rq_of(struct sched_bt_entity *se)
{
	return se->bt_rq;
}

/* runqueue "owned" by this group */
static inline struct bt_rq *group_bt_rq(struct sched_bt_entity *grp)
{
	return grp->bt_my_q;
}

static inline void list_add_leaf_bt_rq(struct bt_rq *bt_rq)
{
	if (!bt_rq->on_list) {
		/*
		 * Ensure we either appear before our parent (if already
		 * enqueued) or force our parent to appear after us when it is
		 * enqueued.  The fact that we always enqueue bottom-up
		 * reduces this to two cases.
		 */
		if (bt_rq->tg->parent &&
		    bt_rq->tg->parent->bt_rq[cpu_of(rq_of_bt_rq(bt_rq))]
			    ->on_list) {
			list_add_rcu(&bt_rq->leaf_bt_rq_list,
				     &rq_of_bt_rq(bt_rq)->leaf_bt_rq_list);
		} else {
			list_add_tail_rcu(&bt_rq->leaf_bt_rq_list,
					  &rq_of_bt_rq(bt_rq)->leaf_bt_rq_list);
		}

		bt_rq->on_list = 1;
	}
}

static inline void list_del_leaf_bt_rq(struct bt_rq *bt_rq)
{
	if (bt_rq->on_list) {
		list_del_rcu(&bt_rq->leaf_bt_rq_list);
		bt_rq->on_list = 0;
	}
}

/* Do the two (enqueued) entities belong to the same group ? */
static inline struct bt_rq *
bt_is_same_group(struct sched_bt_entity *se,
				   struct sched_bt_entity *pse)
{
	if (se->bt_rq == pse->bt_rq)
		return se->bt_rq;

	return NULL;
}

static inline struct sched_bt_entity *
parent_bt_entity(struct sched_bt_entity *se)
{
	return se->parent;
}

/* return depth at which a sched entity is present in the hierarchy */
static inline int depth_bt(struct sched_bt_entity *se)
{
	int depth = 0;

	for_each_sched_bt_entity(se) depth++;

	return depth;
}

static void find_matching_bt(struct sched_bt_entity **se,
			     struct sched_bt_entity **pse)
{
	int se_depth, pse_depth;

	/*
	 * preemption test can be made between sibling entities who are in the
	 * same cfs_rq i.e who have a common parent. Walk up the hierarchy of
	 * both tasks until we find their ancestors who are siblings of common
	 * parent.
	 */

	/* First walk up until both entities are at same depth */
	se_depth = depth_bt(*se);
	pse_depth = depth_bt(*pse);

	while (se_depth > pse_depth) {
		se_depth--;
		*se = parent_bt_entity(*se);
	}

	while (pse_depth > se_depth) {
		pse_depth--;
		*pse = parent_bt_entity(*pse);
	}

	while (!bt_is_same_group(*se, *pse)) {
		*se = parent_bt_entity(*se);
		*pse = parent_bt_entity(*pse);
	}
}

#else /* !CONFIG_BT_GROUP_SCHED */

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

#define for_each_leaf_bt_rq_safe(rq, bt_rq, pos)	\
	for (bt_rq = &rq->bt, pos = NULL; bt_rq; bt_rq = pos)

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

/* runqueue "owned" by this group */
static inline struct bt_rq *group_bt_rq(struct sched_bt_entity *grp)
{
	return NULL;
}

static inline void list_add_leaf_bt_rq(struct bt_rq *bt_rq)
{
}

static inline void list_del_leaf_bt_rq(struct bt_rq *bt_rq)
{
}

static inline int bt_is_same_group(struct sched_bt_entity *se,
				   struct sched_bt_entity *pse)
{
	return 1;
}

static inline struct sched_bt_entity *
parent_bt_entity(struct sched_bt_entity *bt)
{
	return NULL;
}

static inline void find_matching_bt(struct sched_bt_entity **se,
				    struct sched_bt_entity **pse)
{
}
#endif /* CONFIG_BT_GROUP_SCHED */

#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH

#define lsub_positive(_ptr, _val) do {				\
	typeof(_ptr) ptr = (_ptr);				\
	*ptr -= min_t(typeof(*ptr), *ptr, _val);		\
} while (0)

static const u64 min_cfs_rq_runtime = 1 * NSEC_PER_MSEC;
static const u64 min_bandwidth_expiration = 2 * NSEC_PER_MSEC;
static const u64 cfs_bandwidth_slack_period = 5 * NSEC_PER_MSEC;

static void dequeue_bt_entity(struct bt_rq *bt_rq,
		struct sched_bt_entity *se, int flags);

static void enqueue_bt_entity(struct bt_rq *bt_rq,
		struct sched_bt_entity *se, int flags);

static inline u64 sched_cfs_bandwidth_slice_bt(void)
{
	return (u64)sysctl_sched_cfs_bandwidth_slice * NSEC_PER_USEC;
}

static inline int bt_rq_throttled_share(struct bt_rq *bt_rq)
{
	return bt_rq->throttled;
}

static inline struct cfs_bandwidth *tg_bt_bandwidth(struct task_group *tg)
{
	return &tg->cfs_bandwidth;
}

static void init_bt_rq_runtime(struct bt_rq *bt_rq)
{
	bt_rq->runtime_enabled = 0;
	INIT_LIST_HEAD(&bt_rq->throttled_list);
}

static void throttle_bt_rq_share(struct bt_rq *bt_rq)
{
	struct rq *rq = rq_of_bt_rq(bt_rq);
	struct cfs_bandwidth *cfs_b = tg_bt_bandwidth(bt_rq->tg);
	struct sched_bt_entity *se;
	long task_delta, dequeue = 1;
	bool empty;

	se = bt_rq->tg->bt[cpu_of(rq_of_bt_rq(bt_rq))];


	task_delta = bt_rq->h_nr_running;
	for_each_sched_bt_entity(se) {
		struct bt_rq *qbt_rq = bt_rq_of(se);

		if (!se->on_rq)
			break;

		if (dequeue)
			dequeue_bt_entity(qbt_rq, se, DEQUEUE_SLEEP);

		qbt_rq->h_nr_running -= task_delta;

		if (qbt_rq->load.weight)
			dequeue = 0;
	}

	if (!se) {
		sub_nr_running(rq, task_delta);
		rq->bt_nr_running -= task_delta;
	}

	bt_rq->throttled = 1;
	bt_rq->throttled_clock_bt = rq_clock(rq);
	raw_spin_lock(&cfs_b->lock);
	empty = list_empty(&cfs_b->throttled_bt_rq);

	if (cfs_b->distribute_running_bt)
		list_add_rcu(&bt_rq->throttled_list, &cfs_b->throttled_bt_rq);
	else
		list_add_tail_rcu(&bt_rq->throttled_list,
				  &cfs_b->throttled_bt_rq);

	if (empty)
		start_cfs_bandwidth(cfs_b, 1);

	raw_spin_unlock(&cfs_b->lock);
}

void unthrottle_bt_rq_share(struct bt_rq *bt_rq)
{
	struct rq *rq = rq_of_bt_rq(bt_rq);
	struct cfs_bandwidth *cfs_b = tg_bt_bandwidth(bt_rq->tg);
	struct sched_bt_entity *se;
	int enqueue = 1;
	long task_delta;

	se = bt_rq->tg->bt[cpu_of(rq)];

	bt_rq->throttled = 0;

	update_rq_clock(rq);

	raw_spin_lock(&cfs_b->lock);
	cfs_b->throttled_time += rq_clock(rq) - bt_rq->throttled_clock_bt;
	list_del_rcu(&bt_rq->throttled_list);
	raw_spin_unlock(&cfs_b->lock);

	if (!bt_rq->load.weight)
		return;

	task_delta = bt_rq->h_nr_running;
	for_each_sched_bt_entity(se) {
		if (se->on_rq)
			enqueue = 0;

		bt_rq = bt_rq_of(se);
		if (enqueue)
			enqueue_bt_entity(bt_rq, se, ENQUEUE_WAKEUP);
		bt_rq->h_nr_running += task_delta;

		if (bt_rq_throttled_share(bt_rq))
			break;
	}

	if (!se) {
		add_nr_running(rq, task_delta);
		rq->bt_nr_running += task_delta;
	}

	/* determine whether we need to wake up potentially idle cpu */
	if (rq->curr == rq->idle && rq->bt.nr_running)
		resched_curr(rq);

}

static bool check_bt_rq_runtime(struct bt_rq *bt_rq)
{
	if (!cfs_bandwidth_used())
		return false;

	if (likely(!bt_rq->runtime_enabled || bt_rq->runtime_remaining > 0))
		return false;

	if (bt_rq_throttled_share(bt_rq))
		return true;

	throttle_bt_rq_share(bt_rq);
	return true;
}

static int assign_bt_rq_runtime(struct bt_rq *bt_rq)
{
	struct task_group *tg = bt_rq->tg;
	struct cfs_bandwidth *cfs_b = tg_bt_bandwidth(tg);
	u64 amount = 0, min_amount;

	min_amount = sched_cfs_bandwidth_slice_bt() - bt_rq->runtime_remaining;

	raw_spin_lock(&cfs_b->lock);
	if (cfs_b->quota == RUNTIME_INF)
		amount = min_amount;
	else {
		start_cfs_bandwidth(cfs_b, 0);

		if (cfs_b->runtime_bt > 0) {
			amount = min(cfs_b->runtime_bt, min_amount);
			cfs_b->runtime_bt -= amount;
			cfs_b->idle_bt = 0;
		}
	}
	raw_spin_unlock(&cfs_b->lock);

	bt_rq->runtime_remaining += amount;

	return bt_rq->runtime_remaining > 0;
}

static void __account_bt_rq_runtime(struct bt_rq *bt_rq, u64 delta_exec)
{
	bt_rq->runtime_remaining -= delta_exec;

	if (likely(bt_rq->runtime_remaining > 0))
		return;

	if (bt_rq->throttled)
		return;

	if (!assign_bt_rq_runtime(bt_rq) && likely(bt_rq->curr))
		resched_curr(rq_of_bt_rq(bt_rq));
}

static void account_bt_rq_runtime_share(struct bt_rq *bt_rq,
					unsigned long delta_exec)
{
	if (!cfs_bandwidth_used() || !bt_rq->runtime_enabled)
		return;

	__account_bt_rq_runtime(bt_rq, delta_exec);
}

static void check_enqueue_throttle_bt(struct bt_rq *bt_rq)
{
	if (!cfs_bandwidth_used())
		return;

	if (!bt_rq->runtime_enabled || bt_rq->curr)
		return;

	if (bt_rq_throttled_share(bt_rq))
		return;

	account_bt_rq_runtime_share(bt_rq, 0);
	if (bt_rq->runtime_remaining <= 0)
		throttle_bt_rq_share(bt_rq);
}

void __refill_cfs_bandwidth_runtime_bt(struct cfs_bandwidth *cfs_b)
{
	u64 bt_press_quota;
	s64 surplus;

	if (cfs_b->quota != RUNTIME_INF) {
		cfs_b->runtime_bt += cfs_b->runtime;
		/*
		 * BT uses the remaining bandwidth of cfs as its bandwidth to
		 * ensure that the total amount does not exceed the limit
		 * for a long time
		 */
		bt_press_quota =
			cfs_b->quota * cfs_b->bt_suppress_percent / 100;

		if (!sysctl_sched_cfs_bw_burst_enabled)
			surplus =
				bt_press_quota - cfs_b->quota + cfs_b->runtime;
		else
			surplus = bt_press_quota -
				  cfs_b->runtime_at_period_start +
				  cfs_b->runtime;

		if (surplus > 0)
			cfs_b->runtime_bt += surplus;

		if (cfs_b->runtime_bt < 0)
			cfs_b->runtime_bt = 0;
		if (cfs_b->runtime_bt > bt_press_quota)
			cfs_b->runtime_bt = bt_press_quota;
	}
}

static u64 distribute_bt_runtime(struct cfs_bandwidth *cfs_b, u64 remaining)
{
	struct bt_rq *bt_rq;
	u64 runtime;
	u64 starting_runtime = remaining;

	rcu_read_lock();
	list_for_each_entry_rcu(bt_rq, &cfs_b->throttled_bt_rq,
				throttled_list) {
		struct rq *rq = rq_of_bt_rq(bt_rq);
		struct rq_flags rf;

		rq_lock_irqsave(rq, &rf);
		if (!bt_rq_throttled_share(bt_rq))
			goto next;

		runtime = -bt_rq->runtime_remaining + 1;
		if (runtime > remaining)
			runtime = remaining;
		remaining -= runtime;

		bt_rq->runtime_remaining += runtime;

		/* we check whether we're throttled above */
		if (bt_rq->runtime_remaining > 0)
			unthrottle_bt_rq_share(bt_rq);

next:
		rq_unlock_irqrestore(rq, &rf);

		if (!remaining)
			break;
	}
	rcu_read_unlock();

	return starting_runtime - remaining;
}

int do_sched_bt_period_timer_share(struct cfs_bandwidth *cfs_b,
				   unsigned long flags)
{
	u64 runtime;
	int throttled;

	if (cfs_b->quota == RUNTIME_INF)
		goto out_deactivate;

	throttled = !list_empty(&cfs_b->throttled_bt_rq);

	if (cfs_b->idle_bt && !throttled)
		goto out_deactivate;

	__refill_cfs_bandwidth_runtime_bt(cfs_b);

	if (!throttled) {
		cfs_b->idle_bt = 1;
		return 0;
	}

	while (throttled && cfs_b->runtime_bt > 0 &&
	       !cfs_b->distribute_running_bt) {
		runtime = cfs_b->runtime_bt;
		cfs_b->distribute_running_bt = 1;
		raw_spin_unlock_irqrestore(&cfs_b->lock, flags);
		runtime = distribute_bt_runtime(cfs_b, runtime);
		raw_spin_lock_irqsave(&cfs_b->lock, flags);
		cfs_b->distribute_running_bt = 0;
		throttled = !list_empty(&cfs_b->throttled_bt_rq);

		cfs_b->runtime_bt -= min(runtime, cfs_b->runtime_bt);
	}

	cfs_b->idle_bt = 0;
	return 0;

out_deactivate:
	return 1;
}

static void __return_bt_rq_runtime(struct bt_rq *bt_rq)
{
	struct cfs_bandwidth *cfs_b = tg_bt_bandwidth(bt_rq->tg);
	s64 slack_runtime = bt_rq->runtime_remaining - min_cfs_rq_runtime;

	if (slack_runtime <= 0)
		return;

	raw_spin_lock(&cfs_b->lock);
	if (cfs_b->quota != RUNTIME_INF) {
		cfs_b->runtime_bt += slack_runtime;

		/* we are under rq->lock, defer unthrottling using a timer */
		if (cfs_b->runtime_bt > sched_cfs_bandwidth_slice_bt() &&
		    !list_empty(&cfs_b->throttled_bt_rq))
			start_cfs_slack_bandwidth(cfs_b);
	}
	raw_spin_unlock(&cfs_b->lock);

	/* even if it's not valid for return we don't want to try again */
	bt_rq->runtime_remaining -= slack_runtime;
}

static __always_inline void return_bt_rq_runtime(struct bt_rq *bt_rq)
{
	if (!cfs_bandwidth_used())
		return;

	if (!bt_rq->runtime_enabled || bt_rq->nr_running)
		return;

	__return_bt_rq_runtime(bt_rq);
}

void do_sched_bt_slack_timer(struct cfs_bandwidth *cfs_b)
{
	u64 runtime = 0, slice = sched_cfs_bandwidth_slice_bt();
	unsigned long flags;

	/* confirm we're still not at a refresh boundary */
	raw_spin_lock_irqsave(&cfs_b->lock, flags);
	if (cfs_b->distribute_running_bt) {
		raw_spin_unlock_irqrestore(&cfs_b->lock, flags);
		return;
	}

	if (runtime_refresh_within(cfs_b, min_bandwidth_expiration)) {
		raw_spin_unlock_irqrestore(&cfs_b->lock, flags);
		return;
	}

	if (cfs_b->quota != RUNTIME_INF && cfs_b->runtime_bt > slice)
		runtime = cfs_b->runtime_bt;

	if (runtime)
		cfs_b->distribute_running_bt = 1;

	raw_spin_unlock_irqrestore(&cfs_b->lock, flags);

	if (!runtime)
		return;

	runtime = distribute_bt_runtime(cfs_b, runtime);

	raw_spin_lock_irqsave(&cfs_b->lock, flags);
	lsub_positive(&cfs_b->runtime_bt, runtime);
	cfs_b->distribute_running_bt = 0;
	raw_spin_unlock_irqrestore(&cfs_b->lock, flags);
}

static void __maybe_unused update_runtime_bt_enabled(struct rq *rq)
{
	struct task_group *tg;

	lockdep_assert_held(&rq->lock);

	rcu_read_lock();
	list_for_each_entry_rcu(tg, &task_groups, list) {
		struct cfs_bandwidth *cfs_b = &tg->cfs_bandwidth;
		struct bt_rq *bt_rq = tg->bt_rq[cpu_of(rq)];

		raw_spin_lock(&cfs_b->lock);
		bt_rq->runtime_enabled = cfs_b->quota != RUNTIME_INF;
		raw_spin_unlock(&cfs_b->lock);
	}
	rcu_read_unlock();
}

static void __maybe_unused unthrottle_offline_bt_rqs(struct rq *rq)
{
	struct task_group *tg;

	lockdep_assert_held(&rq->lock);

	rcu_read_lock();
	list_for_each_entry_rcu(tg, &task_groups, list) {
		struct bt_rq *bt_rq = tg->bt_rq[cpu_of(rq)];

		if (!bt_rq->runtime_enabled)
			continue;

		/*
		 * clock_task is not advancing so we just need to make sure
		 * there's some valid quota amount
		 */
		bt_rq->runtime_remaining = 1;
		/*
		 * Offline rq is schedulable till CPU is completely disabled
		 * in take_cpu_down(), so we prevent new cfs throttling here.
		 */
		bt_rq->runtime_enabled = 0;

		if (bt_rq_throttled_share(bt_rq))
			unthrottle_bt_rq_share(bt_rq);
	}
	rcu_read_unlock();
}
#endif

#ifdef CONFIG_BT_BANDWIDTH
static int do_sched_bt_period_timer(struct bt_bandwidth *bt_b, int overrun);
struct bt_bandwidth def_bt_bandwidth;

static enum hrtimer_restart sched_bt_period_timer(struct hrtimer *timer)
{
	struct bt_bandwidth *bt_b =
		container_of(timer, struct bt_bandwidth, bt_period_timer);
	int idle = 0;
	int overrun;

	raw_spin_lock(&bt_b->bt_runtime_lock);
	for (;;) {
		overrun = hrtimer_forward_now(timer, bt_b->bt_period);
		if (!overrun)
			break;

		raw_spin_unlock(&bt_b->bt_runtime_lock);
		idle = do_sched_bt_period_timer(bt_b, overrun);
		raw_spin_lock(&bt_b->bt_runtime_lock);
	}
	if (idle)
		bt_b->bt_period_active = 0;
	raw_spin_unlock(&bt_b->bt_runtime_lock);

	return idle ? HRTIMER_NORESTART : HRTIMER_RESTART;
}

void init_bt_bandwidth(struct bt_bandwidth *bt_b, u64 period, u64 runtime)
{
	bt_b->bt_period = ns_to_ktime(period);
	bt_b->bt_runtime = runtime;
	bt_b->timer_active = 0;

	raw_spin_lock_init(&bt_b->bt_runtime_lock);

	hrtimer_init(&bt_b->bt_period_timer, CLOCK_MONOTONIC,
		     HRTIMER_MODE_REL_HARD);
	bt_b->bt_period_timer.function = sched_bt_period_timer;
}

static void start_bt_bandwidth(struct bt_bandwidth *bt_b)
{
	raw_spin_lock(&bt_b->bt_runtime_lock);
	if (!bt_b->bt_period_active) {
		bt_b->bt_period_active = 1;
		bt_b->timer_active = 1;
		hrtimer_forward_now(&bt_b->bt_period_timer, ns_to_ktime(0));
		hrtimer_start_expires(&bt_b->bt_period_timer,
				      HRTIMER_MODE_ABS_PINNED_HARD);
	}
	raw_spin_unlock(&bt_b->bt_runtime_lock);
}

static inline u64 sched_bt_runtime(struct bt_rq *bt_rq)
{
	return bt_rq->bt_runtime;
}

static inline u64 sched_bt_period(struct bt_rq *bt_rq)
{
	return ktime_to_ns(def_bt_bandwidth.bt_period);
}

#define for_each_bt_rq(bt_rq, iter, rq)                                        \
	for ((void)iter, bt_rq = &rq->bt; bt_rq; bt_rq = NULL)

static inline int bt_rq_throttled(struct bt_rq *bt_rq)
{
	return bt_rq->bt_throttled;
}

static inline void sched_bt_rq_enqueue(struct bt_rq *bt_rq)
{
	struct rq *rq = rq_of_bt_rq(bt_rq);

	if (rq->curr == rq->idle && rq->bt_nr_running)
		resched_curr(rq);
}

static inline const struct cpumask *sched_bt_period_mask(void)
{
	return cpu_online_mask;
}

static inline struct bt_rq *sched_bt_period_bt_rq(struct bt_bandwidth *bt_b,
						  int cpu)
{
	return &cpu_rq(cpu)->bt;
}

static inline struct bt_bandwidth *sched_bt_bandwidth(struct bt_rq *bt_rq)
{
	return &def_bt_bandwidth;
}

static void throttle_bt_rq(struct bt_rq *bt_rq)
{
	struct rq *rq = rq_of_bt_rq(bt_rq);
	long task_delta;

	task_delta = bt_rq->h_nr_running;

	rq->nr_running -= task_delta;
	rq->bt_nr_running -= task_delta;

	bt_rq->bt_throttled = 1;
	bt_rq->throttled_clock = rq->clock;
	bt_rq->throttled_clock_task = rq->clock_task;
}

void unthrottle_bt_rq(struct bt_rq *bt_rq)
{
	struct rq *rq = rq_of_bt_rq(bt_rq);
	long task_delta;

	bt_rq->bt_throttled = 0;
	bt_rq->throttled_clock_task_time +=
		rq->clock_task - bt_rq->throttled_clock_task;
	task_delta = bt_rq->h_nr_running;
	rq->nr_running += task_delta;
	rq->bt_nr_running += task_delta;
}

static void __disable_bt_runtime(struct rq *rq)
{
	struct bt_rq *iter;
	struct bt_rq *bt_rq;

	if (unlikely(!scheduler_running))
		return;

	for_each_bt_rq(bt_rq, iter, rq) {
		raw_spin_lock(&bt_rq->bt_runtime_lock);
		if (bt_rq->bt_throttled)
			unthrottle_bt_rq(bt_rq);
		bt_rq->bt_runtime = RUNTIME_INF;
		bt_rq->bt_throttled = 0;
		raw_spin_unlock(&bt_rq->bt_runtime_lock);
	}
}

static void __enable_bt_runtime(struct rq *rq)
{
	int cpu = cpu_of(rq);
	struct br_rq *iter;
	struct bt_rq *bt_rq;

	if (unlikely(!scheduler_running))
		return;

	for_each_bt_rq(bt_rq, iter, rq) {
		struct bt_bandwidth *bt_b = sched_bt_bandwidth(bt_rq);
		unsigned long percent = 100;

		raw_spin_lock(&bt_b->bt_runtime_lock);
		raw_spin_lock(&bt_rq->bt_runtime_lock);
		bt_rq->bt_runtime = bt_b->bt_runtime;
		bt_rq->bt_time = 0;
		bt_rq->bt_throttled = 0;
		if (bt_cpu_control_set)
			percent = (*((unsigned long *)bt_cpu_control_set + cpu));
		bt_rq->bt_runtime = (u64)sysctl_sched_bt_period * NSEC_PER_USEC * percent / 100;
		raw_spin_unlock(&bt_rq->bt_runtime_lock);
		raw_spin_unlock(&bt_b->bt_runtime_lock);
	}
}

static int do_sched_bt_period_timer(struct bt_bandwidth *bt_b, int overrun)
{
	int i, idle = 1;
	const struct cpumask *span;

	span = sched_bt_period_mask();

	for_each_cpu(i, span) {
		int enqueue = 0;
		struct bt_rq *bt_rq = sched_bt_period_bt_rq(bt_b, i);
		struct rq *rq = rq_of_bt_rq(bt_rq);

		raw_spin_lock(&rq->lock);
		if (bt_rq->bt_time) {
			u64 runtime;
			raw_spin_lock(&bt_rq->bt_runtime_lock);
			runtime = bt_rq->bt_runtime;
			bt_rq->bt_time = 0;
			if (bt_rq->bt_throttled) {
				enqueue = 1;
				unthrottle_bt_rq(bt_rq);
				if (bt_rq->nr_running && rq->curr == rq->idle)
					rq_clock_cancel_skipupdate(rq);
			}
			if (bt_rq->bt_time || bt_rq->nr_running)
				idle = 0;
			raw_spin_unlock(&bt_rq->bt_runtime_lock);
		} else if (bt_rq->nr_running) {
			idle = 0;
			if (!bt_rq_throttled(bt_rq))
				enqueue = 1;
		}

		if (enqueue)
			sched_bt_rq_enqueue(bt_rq);
		raw_spin_unlock(&rq->lock);
	}

	if (idle)
		bt_b->timer_active = 0;

	return idle;
}

static int sched_bt_runtime_exceeded(struct bt_rq *bt_rq)
{
	u64 runtime = sched_bt_runtime(bt_rq);

	if (bt_rq->bt_throttled)
		return bt_rq_throttled(bt_rq);

	if (runtime >= sched_bt_period(bt_rq))
		return 0;

	if (runtime == RUNTIME_INF)
		return 0;

	if (bt_rq->bt_time > runtime) {
		struct bt_bandwidth *bt_b = sched_bt_bandwidth(bt_rq);

		throttle_bt_rq(bt_rq);

		if (bt_rq_throttled(bt_rq)) {
			if (!bt_b->timer_active)
				start_bt_bandwidth(bt_b);
			return 1;
		}
	}

	return 0;
}

static void sched_bt_rq_runtime_constraints(void)
{
	int i;
	unsigned long percent, flags;

	if (!bt_cpu_control_set)
		return;

	raw_spin_lock_irqsave(&def_bt_bandwidth.bt_runtime_lock, flags);
	for_each_online_cpu(i) {
		struct bt_rq *bt_rq = &cpu_rq(i)->bt;
		raw_spin_lock(&bt_rq->bt_runtime_lock);
		percent = *((unsigned long *)bt_cpu_control_set + i);
		bt_rq->bt_runtime = (u64)sysctl_sched_bt_period * NSEC_PER_USEC * percent / 100;
		raw_spin_unlock(&bt_rq->bt_runtime_lock);
	}
	raw_spin_unlock_irqrestore(&def_bt_bandwidth.bt_runtime_lock, flags);

}

int sched_bt_handler(struct ctl_table *table, int write, void __user *buffer,
		     size_t *lenp, loff_t *ppos)
{
	int ret;
	static DEFINE_MUTEX(mutex);

	mutex_lock(&mutex);

	ret = proc_dointvec(table, write, buffer, lenp, ppos);
	if (!ret && write) {
		def_bt_bandwidth.bt_period =
			ns_to_ktime(global_bt_period());
		sched_bt_rq_runtime_constraints();
	}
	mutex_unlock(&mutex);
	return ret;
}

static void account_bt_rq_runtime(struct bt_rq *bt_rq,
		unsigned long delta_exec)
{

	raw_spin_lock(&bt_rq->bt_runtime_lock);
	bt_rq->bt_time += delta_exec;
	if (sched_bt_runtime_exceeded(bt_rq) && likely(bt_rq->curr))
		resched_curr(rq_of_bt_rq(bt_rq));
	raw_spin_unlock(&bt_rq->bt_runtime_lock);
}
#endif

/* rq->task_clock normalized against any time this bt_rq has spent throttled */
static inline u64 bt_rq_clock_task(struct bt_rq *bt_rq)
{
	struct rq *rq = rq_of_bt_rq(bt_rq);

#ifdef CONFIG_BT_BANDWIDTH
	if (unlikely(bt_rq_throttled(bt_rq)))
		return bt_rq->throttled_clock_task;

	return rq->clock_task - bt_rq->throttled_clock_task_time;
#else
	return rq->clock_task;
#endif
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

#ifdef CONFIG_SMP
/*
 * We choose a half-life close to 1 scheduling period.
 * Note: The tables below are dependent on this value.
 */
#define BT_LOAD_AVG_PERIOD	32
#define BT_LOAD_AVG_MAX		47742   /* maximum possible load avg */
/* number of full periods to produce LOAD_MAX_AVG */
#define BT_LOAD_AVG_MAX_N	345

/*
 * Give new sched_bt_entity start runnable values to heavy its
 * load in infant time
 */
void init_bt_entity_runnable_average(struct sched_bt_entity *se)
{
	struct sched_avg_bt *sa = &se->bt_avg;

	sa->last_update_time = 0;
	/*
	 * sched_avg's period_contrib should be strictly less then 1024, so
	 * we give it 1023 to make sure it is almost a period (1024us), and
	 * will definitely be update (after enqueue).
	 */
	sa->period_contrib = 1023;
	sa->load_avg = scale_load_down(se->load.weight);
	sa->load_sum = sa->load_avg * BT_LOAD_AVG_MAX;

	/*
	 * At this point, util_avg won't be used in select_task_rq_fair anyway
	 */
	sa->util_avg = 0;
	sa->util_sum = 0;
	/*
	 * when this task enqueue'ed, it will contribute to its cfs_rq's
	 * load_avg
	 */
}

/*
 * With new tasks being created, their initial util_avgs are extrapolated
 * based on the bt_rq's current util_avg:
 *
 *   util_avg = bt_rq->util_avg / (bt_rq->load_avg + 1) * se.load.weight
 *
 * However, in many cases, the above util_avg does not give a desired
 * value. Moreover, the sum of the util_avgs may be divergent, such
 * as when the series is a harmonic series.
 *
 * To solve this problem, we also cap the util_avg of successive tasks to
 * only 1/2 of the left utilization budget:
 *
 *   util_avg_cap = (1024 - bt_rq->avg.util_avg) / 2^n
 *
 * where n denotes the nth task.
 *
 * For example, a simplest series from the beginning would be like:
 *
 *  task  util_avg: 512, 256, 128,  64,  32,   16,    8, ...
 * cfs_rq util_avg: 512, 768, 896, 960, 992, 1008, 1016, ...
 *
 * Finally, that extrapolated util_avg is clamped to the cap (util_avg_cap)
 * if util_avg > util_avg_cap.
 */
void post_init_bt_entity_util_avg(struct sched_bt_entity *se)
{
	struct bt_rq *bt_rq = bt_rq_of(se);
	struct sched_avg_bt *sa = &se->bt_avg;
	long cap = (long)(scale_load_down(SCHED_CAPACITY_SCALE) -
			  bt_rq->avg.util_avg) /
		   2;

	if (cap > 0) {
		if (bt_rq->avg.util_avg != 0) {
			sa->util_avg = bt_rq->avg.util_avg * se->load.weight;
			sa->util_avg /= (bt_rq->avg.load_avg + 1);

			if (sa->util_avg > cap)
				sa->util_avg = cap;
		} else {
			sa->util_avg = cap;
		}
		sa->util_sum = sa->util_avg * BT_LOAD_AVG_MAX;
	}
}

#else /* !CONFIG_SMP */
void init_bt_entity_runnable_average(struct sched_bt_entity *se)
{
}

void post_init_bt_entity_util_avg(struct sched_bt_entity *se)
{
}
#endif /* CONFIG_SMP */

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
#ifdef CONFIG_BT_BANDWIDTH
	account_bt_rq_runtime(bt_rq, delta_exec);
#endif

#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
	account_bt_rq_runtime_share(bt_rq, delta_exec);
#endif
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

	if (!parent_bt_entity(se))
		update_load_add(&rq_of_bt_rq(bt_rq)->bt_load, se->load.weight);

#ifdef CONFIG_SMP
	if (bt_entity_is_task(se))
		list_add_tail(&se->group_node, &rq_of_bt_rq(bt_rq)->bt_tasks);
#endif

	bt_rq->nr_running++;
}

static void account_bt_entity_dequeue(struct bt_rq *bt_rq,
				      struct sched_bt_entity *se)
{
	update_load_sub(&bt_rq->load, se->load.weight);

	if (!parent_bt_entity(se))
		update_load_sub(&rq_of_bt_rq(bt_rq)->bt_load, se->load.weight);

#ifdef CONFIG_SMP
	if (bt_entity_is_task(se))
		list_del_init(&se->group_node);
#endif

	bt_rq->nr_running--;
}

#ifdef CONFIG_BT_GROUP_SCHED
#ifdef CONFIG_SMP
static inline long calc_tg_weight_bt(struct task_group *tg, struct bt_rq *bt_rq)
{
	long tg_weight;

	/*
	 * Use this CPU's real-time load instead of the last load contribution
	 * as the updating of the contribution is delayed, and we will use the
	 * the real-time load to calc the share. See update_tg_load_avg().
	 */
	tg_weight = atomic64_read(&tg->bt_load_avg);
	tg_weight -= bt_rq->tg_load_avg_contrib;
	tg_weight += bt_rq->load.weight;

	return tg_weight;
}

static long calc_bt_shares(struct bt_rq *bt_rq, struct task_group *tg)
{
	long tg_weight, load, shares;

	tg_weight = calc_tg_weight_bt(tg, bt_rq);
	load = bt_rq->load.weight;

	shares = (tg->bt_shares * load);
	if (tg_weight)
		shares /= tg_weight;

	if (shares < MIN_BT_SHARES)
		shares = MIN_BT_SHARES;
	if (shares > tg->bt_shares)
		shares = tg->bt_shares;

	return shares;
}
#else /* CONFIG_SMP */
static inline long calc_bt_shares(struct bt_rq *bt_rq, struct task_group *tg)
{
	return tg->bt_shares;
}
#endif /* CONFIG_SMP */

static void reweight_bt_entity(struct bt_rq *bt_rq, struct sched_bt_entity *se,
			       unsigned long weight)
{
	if (se->on_rq) {
		/* commit outstanding execution time */
		if (bt_rq->curr == se)
			update_curr_bt(bt_rq);
		account_bt_entity_dequeue(bt_rq, se);
	}

	update_load_set(&se->load, weight);

	if (se->on_rq)
		account_bt_entity_enqueue(bt_rq, se);
}

static void update_bt_shares(struct bt_rq *bt_rq)
{
	struct task_group *tg;
	struct sched_bt_entity *se;
	long shares;

	tg = bt_rq->tg;
	se = tg->bt[cpu_of(rq_of_bt_rq(bt_rq))];
	if (!se)
		return;
#ifndef CONFIG_SMP
	if (likely(se->load.weight == tg->bt_shares))
		return;
#endif
	shares = calc_bt_shares(bt_rq, tg);

	reweight_bt_entity(bt_rq_of(se), se, shares);
}
#else /* CONFIG_BT_GROUP_SCHED */
static inline void update_bt_shares(struct bt_rq *bt_rq)
{
}
#endif /* CONFIG_BT_GROUP_SCHED */

#if defined(CONFIG_SMP) && defined(CONFIG_BT_GROUP_SCHED)
/* Precomputed fixed inverse multiplies for multiplication by y^n */
static const u32 bt_runnable_avg_yN_inv[] = {
	0xffffffff, 0xfa83b2da, 0xf5257d14, 0xefe4b99a, 0xeac0c6e6, 0xe5b906e6,
	0xe0ccdeeb, 0xdbfbb796, 0xd744fcc9, 0xd2a81d91, 0xce248c14, 0xc9b9bd85,
	0xc5672a10, 0xc12c4cc9, 0xbd08a39e, 0xb8fbaf46, 0xb504f333, 0xb123f581,
	0xad583ee9, 0xa9a15ab4, 0xa5fed6a9, 0xa2704302, 0x9ef5325f, 0x9b8d39b9,
	0x9837f050, 0x94f4efa8, 0x91c3d373, 0x8ea4398a, 0x8b95c1e3, 0x88980e80,
	0x85aac367, 0x82cd8698,
};

/*
 * Precomputed \Sum y^k { 1<=k<=n }.  These are floor(true_value) to prevent
 * over-estimates when re-combining.
 */
static const u32 bt_runnable_avg_yN_sum[] = {
	0, 1002, 1982, 2941, 3880, 4798, 5697, 6576, 7437, 8279, 9103,
	9909, 10698, 11470, 12226, 12966, 13690, 14398, 15091, 15769,
	16433, 17082, 17718, 18340, 18949, 19545, 20128, 20698, 21256,
	21802, 22336, 22859, 23371,
};

/*
 * Approximate:
 *   val * y^n,    where y^32 ~= 0.5 (~1 scheduling period)
 */
static __always_inline u64 decay_bt_load(u64 val, u64 n)
{
	unsigned int local_n;

	if (!n)
		return val;
	else if (unlikely(n > BT_LOAD_AVG_PERIOD * 63))
		return 0;

	/* after bounds checking we can collapse to 32-bit */
	local_n = n;

	/*
	 * As y^PERIOD = 1/2, we can combine
	 *    y^n = 1/2^(n/PERIOD) * k^(n%PERIOD)
	 * With a look-up table which covers k^n (n<PERIOD)
	 *
	 * To achieve constant time decay_load.
	 */
	if (unlikely(local_n >= BT_LOAD_AVG_PERIOD)) {
		val >>= local_n / BT_LOAD_AVG_PERIOD;
		local_n %= BT_LOAD_AVG_PERIOD;
	}

	val *= bt_runnable_avg_yN_inv[local_n];
	/* We don't use SRR here since we always want to round down. */
	return val >> 32;
}

/*
 * For updates fully spanning n periods, the contribution to runnable
 * average will be: \Sum 1024*y^n
 *
 * We can compute this reasonably efficiently by combining:
 *   y^PERIOD = 1/2 with precomputed \Sum 1024*y^n {for  n <PERIOD}
 */
static u32 __compute_runnable_contrib_bt(u64 n)
{
	u32 contrib = 0;

	if (likely(n <= BT_LOAD_AVG_PERIOD))
		return bt_runnable_avg_yN_sum[n];
	else if (unlikely(n >= BT_LOAD_AVG_MAX_N))
		return BT_LOAD_AVG_MAX;

	/* Compute \Sum k^n combining precomputed values for k^i, \Sum k^j */
	do {
		contrib /= 2; /* y^LOAD_AVG_PERIOD = 1/2 */
		contrib += bt_runnable_avg_yN_sum[BT_LOAD_AVG_PERIOD];

		n -= BT_LOAD_AVG_PERIOD;
	} while (n > BT_LOAD_AVG_PERIOD);

	contrib = decay_bt_load(contrib, n);
	return contrib + bt_runnable_avg_yN_sum[n];
}

static __always_inline int
__update_bt_load_avg(u64 now, struct sched_avg_bt *sa, unsigned long weight,
		     int running, struct bt_rq *bt_rq)
{
	u64 delta, periods;
	u32 contrib;
	int delta_w, decayed = 0;

	delta = now - sa->last_update_time;
	/*
	 * This should only happen when time goes backwards, which it
	 * unfortunately does during sched clock init when we swap over to TSC.
	 */
	if ((s64)delta < 0) {
		sa->last_update_time = now;
		return 0;
	}

	/*
	 * Use 1024ns as the unit of measurement since it's a reasonable
	 * approximation of 1us and fast to compute.
	 */
	delta >>= 10;
	if (!delta)
		return 0;
	sa->last_update_time = now;

	/* delta_w is the amount already accumulated against our next period */
	delta_w = sa->period_contrib;
	if (delta + delta_w >= 1024) {
		decayed = 1;

		/*
		 * how much left for next period will start over,
		 * we don't know yet
		 */
		sa->period_contrib = 0;

		/*
		 * Now that we know we're crossing a period boundary, figure
		 * out how much from delta we need to complete the current
		 * period and accrue it.
		 */
		delta_w = 1024 - delta_w;
		if (weight) {
			sa->load_sum += weight * delta_w;
			if (bt_rq)
				bt_rq->runnable_load_sum += weight * delta_w;
		}
		if (running)
			sa->util_sum += delta_w;

		delta -= delta_w;

		/* Figure out how many additional periods this update spans */
		periods = delta / 1024;
		delta %= 1024;

		sa->load_sum = decay_bt_load(sa->load_sum, periods + 1);
		if (bt_rq) {
			bt_rq->runnable_load_sum = decay_bt_load(
				bt_rq->runnable_load_sum, periods + 1);
		}
		sa->util_sum = decay_bt_load((u64)(sa->util_sum), periods + 1);

		/* Efficiently calculate \sum (1..n_period) 1024*y^i */
		contrib = __compute_runnable_contrib_bt(periods);
		if (weight) {
			sa->load_sum += weight * contrib;
			if (bt_rq)
				bt_rq->runnable_load_sum += weight * contrib;
		}
		if (running)
			sa->util_sum += contrib;
	}

	/* Remainder of delta accrued against u_0` */
	if (weight) {
		sa->load_sum += weight * delta;
		if (bt_rq)
			bt_rq->runnable_load_sum += weight * delta;
	}
	if (running)
		sa->util_sum += delta;

	sa->period_contrib += delta;
	if (decayed) {
		sa->load_avg = div_u64(sa->load_sum, BT_LOAD_AVG_MAX);
		if (bt_rq) {
			bt_rq->runnable_load_avg = div_u64(
				bt_rq->runnable_load_sum, BT_LOAD_AVG_MAX);
		}
		sa->util_avg = (sa->util_sum << SCHED_CAPACITY_SHIFT) /
			       BT_LOAD_AVG_MAX;
	}
	return decayed;
}

#ifdef CONFIG_BT_GROUP_SCHED
static inline void update_tg_bt_load_avg(struct bt_rq *bt_rq, int force)
{
	long delta = bt_rq->avg.load_avg - bt_rq->tg_load_avg_contrib;

	if (force || abs(delta) > bt_rq->tg_load_avg_contrib / 64) {
		atomic_long_add(delta, &bt_rq->tg->bt_load_avg);
		bt_rq->tg_load_avg_contrib = bt_rq->avg.load_avg;
	}
}
#else /* !CONFIG_BT_GROUP_SCHED */
static inline void update_tg_bt_load_avg(struct bt_rq *bt_rq, int force)
{
}
#endif /* CONFIG_BT_GROUP_SCHED */

#define sub_positive(_ptr, _val)                                               \
	do {                                                                   \
		typeof(_ptr) ptr = (_ptr);                                     \
		typeof(*ptr) val = (_val);                                     \
		typeof(*ptr) res, var = READ_ONCE(*ptr);                       \
		res = var - val;                                               \
		if (res > var)                                                 \
			res = 0;                                               \
		WRITE_ONCE(*ptr, res);                                         \
	} while (0)

/* Group cfs_rq's load_avg is used for task_h_load and update_bt_share */
static inline int update_bt_rq_load_avg(u64 now, struct bt_rq *bt_rq)
{
	struct sched_avg_bt *sa = &bt_rq->avg;
	int decayed, removed = 0;

	if (atomic_long_read(&bt_rq->removed_load_avg)) {
		long r = atomic_long_xchg(&bt_rq->removed_load_avg, 0);

		sub_positive(&sa->load_avg, r);
		sub_positive(&sa->load_sum, r * BT_LOAD_AVG_MAX);
		removed = 1;
	}
	if (atomic_long_read(&bt_rq->removed_util_avg)) {
		long r = atomic_long_xchg(&bt_rq->removed_util_avg, 0);

		sub_positive(&sa->util_avg, r);
		sub_positive(&sa->util_sum,
			     ((r * BT_LOAD_AVG_MAX) >> SCHED_LOAD_SHIFT));
	}

	decayed = __update_bt_load_avg(now, sa,
				       scale_load_down(bt_rq->load.weight),
				       bt_rq->curr != NULL, bt_rq);

#ifndef CONFIG_64BIT
	smp_wmb();
	bt_rq->load_last_update_time_copy = sa->last_update_time;
#endif
	return decayed || removed;
}

/* Update task and its bt_rq load average */
static inline void update_bt_load_avg(struct sched_bt_entity *se, int update_tg)
{
	struct bt_rq *bt_rq = bt_rq_of(se);
	u64 now = bt_rq_clock_task(bt_rq);

	__update_bt_load_avg(now, &se->bt_avg,
			     se->on_rq * scale_load_down(se->load.weight),
			     bt_rq->curr == se, NULL);
	if (update_bt_rq_load_avg(now, bt_rq) && update_tg)
		update_tg_bt_load_avg(bt_rq, 0);
}

/* Add the load generated by se into bt_rq's load average */
static inline void enqueue_bt_entity_load_avg(struct bt_rq *bt_rq,
					      struct sched_bt_entity *se)
{
	struct sched_avg_bt *sa = &se->bt_avg;
	u64 now = bt_rq_clock_task(bt_rq);
	int migrated = 0, decayed;

	if (sa->last_update_time == 0) {
		sa->last_update_time = now;
		migrated = 1;
	} else {
		__update_bt_load_avg(
			now, sa, se->on_rq * scale_load_down(se->load.weight),
			bt_rq->curr == se, NULL);
	}

	decayed = update_bt_rq_load_avg(now, bt_rq);
	bt_rq->runnable_load_avg += sa->load_avg;
	bt_rq->runnable_load_sum += sa->load_sum;

	if (migrated) {
		bt_rq->avg.load_avg += sa->load_avg;
		bt_rq->avg.load_sum += sa->load_sum;
		bt_rq->avg.util_avg += sa->util_avg;
		bt_rq->avg.util_sum += sa->util_sum;
	}

	if (decayed || migrated)
		update_tg_bt_load_avg(bt_rq, 0);
}

/*
 * Remove the runnable load generated by se from bt_rq's runnable
 * load average
 */
static inline void dequeue_bt_entity_load_avg(struct bt_rq *bt_rq,
					      struct sched_bt_entity *se)
{
	update_bt_load_avg(se, 1);

	bt_rq->runnable_load_avg =
		max_t(long, bt_rq->runnable_load_avg - se->bt_avg.load_avg, 0);
	bt_rq->runnable_load_sum =
		max_t(s64, bt_rq->runnable_load_sum - se->bt_avg.load_sum, 0);
}

#ifndef CONFIG_64BIT
static inline u64 bt_rq_last_update_time(struct bt_rq *bt_rq)
{
	u64 last_update_time_copy;
	u64 last_update_time;

	do {
		last_update_time_copy = bt_rq->load_last_update_time_copy;
		smp_rmb();
		last_update_time = bt_rq->avg.last_update_time;
	} while (last_update_time != last_update_time_copy);

	return last_update_time;
}
#else /* !CONFIG_64BIT */
static inline u64 bt_rq_last_update_time(struct bt_rq *bt_rq)
{
	return bt_rq->avg.last_update_time;
}
#endif /* CONFIG_64BIT */

/*
 * Task first catches up with bt_rq, and then subtract
 * itself from the bt_rq (task must be off the queue now).
 */
void remove_bt_entity_load_avg(struct sched_bt_entity *se)
{
	struct bt_rq *bt_rq = bt_rq_of(se);
	u64 last_update_time;

	/*
	 * Newly created task or never used group entity should not be removed
	 * from its (source) bt_rq
	 */
	if (se->bt_avg.last_update_time == 0)
		return;

	last_update_time = bt_rq_last_update_time(bt_rq);

	__update_bt_load_avg(last_update_time, &se->bt_avg, 0, 0, NULL);
	atomic_long_add(se->bt_avg.load_avg, &bt_rq->removed_load_avg);
	atomic_long_add(se->bt_avg.util_avg, &bt_rq->removed_util_avg);
}

/*
 * Update the rq's load with the elapsed running time before entering
 * idle. if the last scheduled task is not a BT task, idle_enter will
 * be the only way to update the runnable statistic.
 */
void idle_enter_bt(struct rq *this_rq)
{
}

/*
 * Update the rq's load with the elapsed idle time before a task is
 * scheduled. if the newly scheduled task is not a BT task, idle_exit will
 * be the only way to update the runnable statistic.
 */
void idle_exit_bt(struct rq *this_rq)
{
}

#else
static inline void update_bt_load_avg(struct sched_bt_entity *se, int update_tg)
{
}
static inline void enqueue_bt_entity_load_avg(struct bt_rq *bt_rq,
					      struct sched_bt_entity *se)
{
}
static inline void remove_bt_entity_load_avg(struct sched_bt_entity *se)
{
}
static inline void dequeue_bt_entity_load_avg(struct bt_rq *bt_rq,
					      struct sched_bt_entity *se)
{
}
#endif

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
	bool renorm = !(flags & ENQUEUE_WAKEUP) || (flags & ENQUEUE_MIGRATED);
	bool curr = bt_rq->curr == se;

	/*
	 * Update the normalized vruntime before updating min_vruntime
	 * through callig update_curr().
	 */
	if (renorm && curr)
		se->vruntime += bt_rq->min_vruntime;

	/*
	 * Update run-time statistics of the 'current'.
	 */
	update_curr_bt(bt_rq);
	enqueue_bt_entity_load_avg(bt_rq, se);

	if (renorm && !curr)
		se->vruntime += bt_rq->min_vruntime;

	account_bt_entity_enqueue(bt_rq, se);
	update_bt_shares(bt_rq);

	if (flags & ENQUEUE_WAKEUP)
		place_bt_entity(bt_rq, se, 0);

	if (!curr)
		__enqueue_bt_entity(bt_rq, se);

	se->on_rq = 1;

	if (bt_rq->nr_running == 1) {
		list_add_leaf_bt_rq(bt_rq);
#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
		check_enqueue_throttle_bt(bt_rq);
#endif
	}

#ifdef CONFIG_BT_BANDWIDTH
	start_bt_bandwidth(&def_bt_bandwidth);
#endif
}

static void dequeue_bt_entity(struct bt_rq *bt_rq, struct sched_bt_entity *se,
			      int flags)
{
	/*
	 * Update run-time statistics of the 'current'.
	 */
	update_curr_bt(bt_rq);
	update_bt_load_avg(se, 1);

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

	if ((flags & (DEQUEUE_SAVE | DEQUEUE_MOVE)) != DEQUEUE_SAVE)
		update_bt_min_vruntime(bt_rq);
#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
	return_bt_rq_runtime(bt_rq);
#endif
	update_bt_shares(bt_rq);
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
		update_bt_load_avg(se, 1);
	}

	update_stats_curr_start_bt(bt_rq, se);
	bt_rq->curr = se;
	se->prev_sum_exec_runtime = se->sum_exec_runtime;
}

static struct sched_bt_entity *pick_next_bt_entity(struct bt_rq *bt_rq,
						   struct sched_bt_entity *curr)
{
	struct sched_bt_entity *left = __pick_first_bt_entity(bt_rq);
	struct sched_bt_entity *se;

	if (!left || (curr && bt_entity_before(curr, left)))
		left = curr;
	se = left;
	return se;
}

static void put_prev_bt_entity(struct bt_rq *bt_rq,
			       struct sched_bt_entity *prev)
{
	if (prev->on_rq)
		update_curr_bt(bt_rq);

#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
	check_bt_rq_runtime(bt_rq);
#endif

	if (prev->on_rq) {
		__enqueue_bt_entity(bt_rq, prev);
		update_bt_load_avg(prev, 0);
	}

	bt_rq->curr = NULL;
}

static void bt_entity_tick(struct bt_rq *bt_rq, struct sched_bt_entity *curr,
			   int queued)
{
	/*
	 * Update run-time statistics of the 'current'.
	 */
	update_curr_bt(bt_rq);

	/* Ensure that runnable average is periodically updated */
	update_bt_load_avg(curr, 1);
	update_bt_shares(bt_rq);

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

	for_each_sched_bt_entity(se) {
		if (se->on_rq)
			break;
		bt_rq = bt_rq_of(se);
		enqueue_bt_entity(bt_rq, se, flags);
#ifdef CONFIG_BT_BANDWIDTH
		if (bt_rq_throttled(bt_rq))
			break;
#endif

#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
		if (bt_rq_throttled_share(bt_rq))
			break;
#endif

		bt_rq->h_nr_running++;

		flags = ENQUEUE_WAKEUP;
	}

	for_each_sched_bt_entity(se) {
		bt_rq = bt_rq_of(se);
		bt_rq->h_nr_running++;
#ifdef CONFIG_BT_BANDWIDTH
		if (bt_rq_throttled(bt_rq))
			break;
#endif

#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
		if (bt_rq_throttled_share(bt_rq))
			break;
#endif

		update_bt_load_avg(se, 1);
		update_bt_shares(bt_rq);
	}

	if (!se) {
		if (!rq->bt_nr_running)
			rq->bt_blocked_clock = rq_clock(rq);

		rq->bt_nr_running++;
		add_nr_running(rq, 1);
	}
}

static void dequeue_task_bt(struct rq *rq, struct task_struct *p, int flags)
{
	struct bt_rq *bt_rq;
	struct sched_bt_entity *se = &p->bt;

	for_each_sched_bt_entity(se) {
		bt_rq = bt_rq_of(se);
		dequeue_bt_entity(bt_rq, se, flags);
#ifdef CONFIG_BT_BANDWIDTH
		if (bt_rq_throttled(bt_rq))
			break;
#endif
#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
		if (bt_rq_throttled_share(bt_rq))
			break;
#endif
		bt_rq->h_nr_running--;

		/* Don't dequeue parent if it has other entities besides us */
		if (bt_rq->load.weight) {
			/* avoid re-evaluating load for this entity */
			se = parent_bt_entity(se);
			break;
		}
		flags |= DEQUEUE_SLEEP;
	}

	for_each_sched_bt_entity(se) {
		bt_rq = bt_rq_of(se);
		bt_rq->h_nr_running--;
#ifdef CONFIG_BT_BANDWIDTH
		if (bt_rq_throttled(bt_rq))
			break;
#endif
#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
		if (bt_rq_throttled_share(bt_rq))
			break;
#endif
		update_bt_load_avg(se, 1);
		update_bt_shares(bt_rq);
	}

	if (!se) {
		sub_nr_running(rq, 1);
		rq->bt_nr_running--;

		if (!rq->bt_nr_running)
			rq->bt_blocked_clock = 0;
	}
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
				    cpumask_test_cpu(i, p->cpus_ptr) &&
				    !sensitive_running_on_sibling(i)) {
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

#ifdef CONFIG_BT_GROUP_SCHED
/*
 * Called immediately before a task is migrated to a new cpu; task_cpu(p) and
 * cfs_rq_of(p) references at time of call are still valid and identify the
 * previous cpu.  However, the caller only guarantees p->pi_lock is held; no
 * other assumptions, including the state of rq->lock, should be made.
 */
static void migrate_task_rq_bt(struct task_struct *p, int new_cpu)
{
	/*
	 * We are supposed to update the task to "current" time,
	 * then its up to date and ready to go to new CPU/cfs_rq.
	 * But we have difficulty in getting what current time is,
	 * so simply throw away the out-of-date time. This will
	 * result in the wakee task is less decayed, but giving
	 * the wakee more load sounds not bad.
	 */
	remove_bt_entity_load_avg(&p->bt);

	/* Tell new CPU we are migrated */
	p->bt.bt_avg.last_update_time = 0;

	/* We have migrated, no longer consider this task hot */
	p->bt.exec_start = 0;
}
#endif /* CONFIG_BT_GROUP_SCHED */

static void task_dead_bt(struct task_struct *p)
{
	remove_bt_entity_load_avg(&p->bt);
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

	find_matching_bt(&se, &pse);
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

#ifdef CONFIG_HT_ISOLATE
	if (sensitive_running_on_sibling(smp_processor_id()))
		return NULL;
#endif
	bt_rq = &rq->bt;

	if (!bt_rq->nr_running) {
		if (!sysctl_cpu_qos || !rf)
			return NULL;
		new_tasks = idle_balance_bt(rq, rf);
		if (new_tasks < 0)
			return RETRY_TASK;
		if (new_tasks == 0)
			return NULL;
	}

#ifdef CONFIG_BT_BANDWIDTH
	if (bt_rq_throttled(bt_rq))
		return NULL;
#endif

#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
	if (!prev || prev->sched_class != &bt_sched_class)
		goto simple;

	do {
		struct sched_bt_entity *curr = bt_rq->curr;

		if (curr) {
			if (curr->on_rq)
				update_curr_bt(bt_rq);
			else
				curr = NULL;

			if (unlikely(check_bt_rq_runtime(bt_rq))) {
				bt_rq = &rq->bt;

				if (!bt_rq->nr_running)
					return NULL;

				goto simple;
			}
		}
		se = pick_next_bt_entity(bt_rq, curr);
		bt_rq = group_bt_rq(se);
	} while (bt_rq);

	p = bt_task_of(se);

	if (prev != p) {
		struct sched_bt_entity *pse = &prev->bt;

		while (!(bt_rq = bt_is_same_group(se, pse))) {
			int se_depth = depth_bt(se);
			int pse_depth = depth_bt(pse);

			if (se_depth <= pse_depth) {
				put_prev_bt_entity(bt_rq_of(pse), pse);
				pse = parent_bt_entity(pse);
			}
			if (se_depth >= pse_depth) {
				set_next_bt_entity(bt_rq_of(se), se);
				se = parent_bt_entity(se);
			}
		}

		put_prev_bt_entity(bt_rq, pse);
		set_next_bt_entity(bt_rq, se);
	}
	return p;
simple:
#endif
	if (prev)
		put_prev_task(rq, prev);

	do {
		se = pick_next_bt_entity(bt_rq, NULL);
		set_next_bt_entity(bt_rq, se);
		bt_rq = group_bt_rq(se);
	} while (bt_rq);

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

	for_each_sched_bt_entity(se) {
		bt_rq = bt_rq_of(se);
		put_prev_bt_entity(bt_rq, se);
	}
}

#ifdef CONFIG_SMP
static void rq_online_bt(struct rq *rq)
{
#ifdef CONFIG_BT_BANDWIDTH
	__enable_bt_runtime(rq);
#endif
#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
	update_runtime_bt_enabled(rq);
#endif
}

static void rq_offline_bt(struct rq *rq)
{
#ifdef CONFIG_BT_BANDWIDTH
	__disable_bt_runtime(rq);
#endif
#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
	unthrottle_offline_bt_rqs(rq);
#endif
}
#endif /* CONFIG_SMP */

/*
 * scheduler tick hitting a task of our scheduling class:
 */
static void task_tick_bt(struct rq *rq, struct task_struct *curr, int queued)
{
	struct bt_rq *bt_rq;
	struct sched_bt_entity *se = &curr->bt;

	for_each_sched_bt_entity(se) {
		bt_rq = bt_rq_of(se);
		bt_entity_tick(bt_rq, se, queued);
	}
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

#if defined(CONFIG_BT_GROUP_SCHED) && defined(CONFIG_SMP)
	/* Catch up with the cfs_rq and remove our load when we leave */
	__update_bt_load_avg(bt_rq->avg.last_update_time, &se->bt_avg,
			     se->on_rq * scale_load_down(se->load.weight),
			     bt_rq->curr == se, NULL);

	sub_positive(&bt_rq->avg.load_avg, se->bt_avg.load_avg);
	sub_positive(&bt_rq->avg.load_sum, se->bt_avg.load_sum);
	sub_positive(&bt_rq->avg.util_avg, se->bt_avg.util_avg);
	sub_positive(&bt_rq->avg.util_sum, se->bt_avg.util_sum);
#endif
}

static void switched_to_bt(struct rq *rq, struct task_struct *p)
{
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
 * This routine is mostly called to set bt_rq->curr field when a task
 * migrates between groups/classes.
 */
static void set_next_task_bt(struct rq *rq, struct task_struct *p, bool first)
{
	struct sched_bt_entity *se = &p->bt;

#ifdef CONFIG_SMP
	if (task_on_rq_queued(p)) {
		/*
		 * Move the next running task to the front of the list, so our
		 * bt_tasks list becomes MRU one.
		 */
		list_move(&se->group_node, &rq->bt_tasks);
	}
#endif

	for_each_sched_bt_entity(se) {
		struct bt_rq *bt_rq = bt_rq_of(se);

		set_next_bt_entity(bt_rq, se);
#ifdef CONFIG_BT_BANDWIDTH
		account_bt_rq_runtime(bt_rq, 0);
#endif
#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
		account_bt_rq_runtime_share(bt_rq, 0);
#endif
	}
}

void init_bt_rq(struct bt_rq *bt_rq)
{
	bt_rq->tasks_timeline = RB_ROOT;
	bt_rq->min_vruntime = (u64)(-(1LL << 20));
#ifndef CONFIG_64BIT
	bt_rq->min_vruntime_copy = bt_rq->min_vruntime;
#endif

#ifdef CONFIG_BT_BANDWIDTH
	bt_rq->bt_time = 0;
	bt_rq->bt_throttled = 0;
	bt_rq->bt_runtime = RUNTIME_INF;
	raw_spin_lock_init(&bt_rq->bt_runtime_lock);
#endif

#ifdef CONFIG_SMP
	atomic_long_set(&bt_rq->removed_load_avg, 0);
	atomic_long_set(&bt_rq->removed_util_avg, 0);
#endif
}

#ifdef CONFIG_BT_GROUP_SCHED
static void task_change_group_bt(struct task_struct *p, int on_rq)
{
	struct bt_rq *bt_rq;

	if (!on_rq && (!p->bt.sum_exec_runtime || p->state == TASK_WAKING))
		on_rq = 1;

	if (!on_rq)
		p->bt.vruntime -= bt_rq_of(&p->bt)->min_vruntime;
	set_task_rq(p, task_cpu(p));
	if (!on_rq) {
		bt_rq = bt_rq_of(&p->bt);
		p->bt.vruntime += bt_rq->min_vruntime;

#ifdef CONFIG_SMP
		/* Virtually synchronize task with its new cfs_rq */
		p->bt.bt_avg.last_update_time = bt_rq->avg.last_update_time;
		bt_rq->avg.load_avg += p->bt.bt_avg.load_avg;
		bt_rq->avg.load_sum += p->bt.bt_avg.load_sum;
		bt_rq->avg.util_avg += p->bt.bt_avg.util_avg;
		bt_rq->avg.util_sum += p->bt.bt_avg.util_sum;
#endif
	}
}

void free_bt_sched_group(struct task_group *tg)
{
	int i;

	for_each_possible_cpu(i) {
		if (tg->bt_rq)
			kfree(tg->bt_rq[i]);
		if (tg->bt) {
			if (likely(tg->bt[i]))
				remove_bt_entity_load_avg(tg->bt[i]);
			kfree(tg->bt[i]);
		}
	}

	kfree(tg->bt_rq);
	kfree(tg->bt);
}

int alloc_bt_sched_group(struct task_group *tg, struct task_group *parent)
{
	struct bt_rq *bt_rq;
	struct sched_bt_entity *se;
	int i;

	tg->bt_rq = kcalloc(nr_cpu_ids, sizeof(bt_rq), GFP_KERNEL);
	if (!tg->bt_rq)
		goto err;
	tg->bt = kcalloc(nr_cpu_ids, sizeof(se), GFP_KERNEL);
	if (!tg->bt)
		goto err;

	tg->bt_shares = NICE_0_LOAD;

	for_each_possible_cpu(i) {
		bt_rq = kzalloc_node(sizeof(struct bt_rq),
				GFP_KERNEL, cpu_to_node(i));
		if (!bt_rq)
			goto err;

		se = kzalloc_node(sizeof(struct sched_bt_entity),
				GFP_KERNEL, cpu_to_node(i));
		if (!se)
			goto err_free_rq;

		init_bt_rq(bt_rq);
		init_tg_bt_entry(tg, bt_rq, se, i, parent->bt[i]);
		init_bt_entity_runnable_average(se);
		post_init_bt_entity_util_avg(se);
	}

	return 1;

err_free_rq:
	kfree(bt_rq);
err:
	return 0;
}

#ifdef CONFIG_BT_BANDWIDTH
static void sync_throttle_bt(struct task_group *tg, int cpu)
{
	struct bt_rq *pbt_rq;

	if (!tg->parent)
		return;

	pbt_rq = tg->parent->bt_rq[cpu];

	pbt_rq->throttled_clock_task = cpu_rq(cpu)->clock_task;
}


void online_bt_sched_group(struct task_group *tg)
{
	struct sched_bt_entity *se;
	struct rq *rq;
	int i;

	for_each_possible_cpu(i) {
		rq = cpu_rq(i);
		se = tg->bt[i];

		raw_spin_lock_irq(&rq->lock);
		sync_throttle_bt(tg, i);
		raw_spin_unlock_irq(&rq->lock);
	}
}
#endif

void unregister_bt_sched_group(struct task_group *tg)
{
	unsigned long flags;
	struct rq *rq;
	int cpu;

	for_each_possible_cpu(cpu) {
		if (tg->bt[cpu])
			remove_bt_entity_load_avg(tg->bt[cpu]);

		/*
		 * Only empty task groups can be destroyed; so we can
		 * speculatively check on_list without danger of it
		 * being re-added.
		 */
		if (!tg->bt_rq[cpu]->on_list)
			continue;

		rq = cpu_rq(cpu);

		raw_spin_lock_irqsave(&rq->lock, flags);
		list_del_leaf_bt_rq(tg->bt_rq[cpu]);
		raw_spin_unlock_irqrestore(&rq->lock, flags);
	}
}

void init_tg_bt_entry(struct task_group *tg, struct bt_rq *bt_rq,
		      struct sched_bt_entity *se, int cpu,
		      struct sched_bt_entity *parent)
{
	struct rq *rq = cpu_rq(cpu);

	bt_rq->tg = tg;
	bt_rq->rq = rq;
#ifdef CONFIG_BT_SHARE_CFS_BANDWIDTH
	init_bt_rq_runtime(bt_rq);
#endif
	tg->bt_rq[cpu] = bt_rq;
	tg->bt[cpu] = se;

	/* se could be NULL for root_task_group */
	if (!se)
		return;

	if (!parent) {
		se->bt_rq = &rq->bt;
		se->depth = 0;
	} else {
		se->bt_rq = parent->bt_my_q;
		se->depth = parent->depth + 1;
	}

	se->bt_my_q = bt_rq;
	/* guarantee group entities always have weight */
	update_load_set(&se->load, NICE_0_LOAD);
	se->parent = parent;
}

static DEFINE_MUTEX(bt_shares_mutex);

int sched_group_set_bt_shares(struct task_group *tg, unsigned long shares)
{
	int i;
	unsigned long flags;

	/*
	 * We can't change the weight of the root cgroup.
	 */
	if (!tg->bt[0])
		return -EINVAL;

	shares = clamp(shares, scale_load(MIN_BT_SHARES),
		       scale_load(MAX_BT_SHARES));

	mutex_lock(&bt_shares_mutex);
	if (tg->bt_shares == shares)
		goto done;

	tg->bt_shares = shares;
	for_each_possible_cpu(i) {
		struct rq *rq = cpu_rq(i);
		struct sched_bt_entity *se;

		se = tg->bt[i];
		/* Propagate contribution to hierarchy */
		raw_spin_lock_irqsave(&rq->lock, flags);
		for_each_sched_bt_entity(se) update_bt_shares(group_bt_rq(se));
		raw_spin_unlock_irqrestore(&rq->lock, flags);
	}

done:
	mutex_unlock(&bt_shares_mutex);
	return 0;
}
#else /* !CONFIG_BT_GROUP_SCHED */

void free_bt_sched_group(struct task_group *tg)
{
}

int alloc_bt_sched_group(struct task_group *tg, struct task_group *parent)
{
	return 1;
}

void unregister_bt_sched_group(struct task_group *tg)
{
}

#endif /* CONFIG_BT_GROUP_SCHED */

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

struct rq *find_busiest_rq(struct rq *this_rq, struct sched_domain *sd,
			   struct cpumask *mask)
{
	int cpu, this_cpu = cpu_of(this_rq), busiest_cpu = -1, overload = 0;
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

		if (rq->bt_nr_running > 1)
			overload = 1;
	}

	if (!sd->parent) {
		struct root_domain *rd = this_rq->rd;

		WRITE_ONCE(rd->overload_bt, overload);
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

int load_balance_bt(struct rq *this_rq, struct sched_domain *sd,
			   struct cpumask *mask)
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
	src_rq = find_busiest_rq(this_rq, sd, &cpus);
	if (src_rq == NULL)
		goto out;

	this_load = get_balance_load(this_rq);
	busiest_load = get_balance_load(src_rq);
	if (this_load >= busiest_load)
		goto out;

	local_irq_save(flags);
	double_rq_lock(this_rq, src_rq);
	tasks = &src_rq->bt_tasks;

	loop_max = min(sysctl_sched_nr_migrate, src_rq->bt.h_nr_running);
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
#ifdef CONFIG_BT_BANDWIDTH
	if (rq->bt.bt_throttled)
		return;
#endif
	rcu_read_lock();
	for_each_domain(cpu, sd) {
		mask = sched_domain_span(sd);
		interval = get_sd_balance_interval_bt(mask);
		if (time_after_eq(jiffies, sd->last_balance_bt + interval)) {
			load_balance_bt(rq, sd, mask);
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

#ifdef CONFIG_BT_BANDWIDTH
	if (bt_rq_throttled(bt_rq))
		return;
#endif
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
	int ret, pulled_task = 0;

	rq->idle_stamp = rq_clock(rq);

	if (rq->avg_idle < sysctl_idle_balance_bt_cost ||
	    !READ_ONCE(rq->rd->overload_bt))
		return 0;

	if (!cpu_active(this_cpu))
		return 0;
#ifdef CONFIG_HT_ISOLATE
	if (sensitive_running_on_sibling(smp_processor_id()))
		return 0;
#endif
	rq_unpin_lock(rq, rf);
	raw_spin_unlock(&rq->lock);
	rcu_read_lock();
	for_each_domain(this_cpu, sd) {
		pulled_task = load_balance_bt(rq, sd, sched_domain_span(sd));
		if (pulled_task) {
			rq->idle_stamp = 0;
			break;
		}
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
#ifdef CONFIG_BT_GROUP_SCHED
	.migrate_task_rq	= migrate_task_rq_bt,
#endif
	.rq_online		= rq_online_bt,
	.rq_offline		= rq_offline_bt,
	.task_dead              = task_dead_bt,
	.set_cpus_allowed	= set_cpus_allowed_common,
#endif
	.task_tick		= task_tick_bt,
	.task_fork		= task_fork_bt,

	.prio_changed		= prio_changed_bt,
	.switched_from		= switched_from_bt,
	.switched_to		= switched_to_bt,

	.get_rr_interval	= get_rr_interval_bt,
	.update_curr		= update_curr_cb_bt,
#ifdef CONFIG_BT_GROUP_SCHED
	.task_change_group      = task_change_group_bt,
#endif
};

__init void init_sched_bt_class(void)
{
#ifdef CONFIG_SMP
	open_softirq(SCHED_SOFTIRQ_BT, run_rebalance_domains_bt);
#endif
}

#ifdef CONFIG_SCHED_DEBUG
void print_bt_stats(struct seq_file *m, int cpu)
{
	struct bt_rq *bt_rq, *pos;

	rcu_read_lock();
	for_each_leaf_bt_rq_safe(cpu_rq(cpu), bt_rq, pos)
		print_bt_rq(m, cpu, bt_rq);
	rcu_read_unlock();
}
#endif

#ifdef CONFIG_BT_BANDWIDTH
static int offline_proc_show(struct seq_file *m, void *v)
{
	unsigned long *n = (unsigned long *)m->private;

	seq_printf(m, "%lu\n", *n);
	return 0;
}

static int offline_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, offline_proc_show, PDE_DATA(inode));
}

#define OFFLINE_NUMBUF 8
static ssize_t offline_proc_write(struct file *file, const char __user *ubuf,
				  size_t cnt, loff_t *ppos)
{
	unsigned long *start = (unsigned long *)bt_cpu_control_set;
	unsigned long *to = (unsigned long *)PDE_DATA(file_inode(file));
	char buffer[OFFLINE_NUMBUF];
	int cpn, cpu = to - start;
	struct bt_rq *bt_rq;
	unsigned long tmp, flags;

	if (!cpu_online(cpu))
		return -EINVAL;

	cpn = min_t(int, OFFLINE_NUMBUF, cnt);
	if (copy_from_user(buffer, ubuf, cpn))
		return -EFAULT;

	buffer[cpn - 1] = '\0';
	if (kstrtoul(buffer, 0, &tmp) || tmp > max_offline_rate
			|| tmp < min_offline_rate)
		return -EINVAL;

	*to = tmp;
	bt_rq = &cpu_rq(cpu)->bt;

	raw_spin_lock_irqsave(&bt_rq->bt_runtime_lock, flags);
	bt_rq->bt_runtime = (u64)sysctl_sched_bt_period * NSEC_PER_USEC *
		tmp / 100;
	raw_spin_unlock_irqrestore(&bt_rq->bt_runtime_lock, flags);

	return cnt;
}

static const struct proc_ops info_fops = {
	.proc_open           = offline_proc_open,
	.proc_read           = seq_read,
	.proc_write          = offline_proc_write,
	.proc_lseek          = seq_lseek,
	.proc_release        = single_release,
};

void init_offline_cpu_control(void)
{
	int i, nr = num_online_cpus();
	char buffer[20] = "offline";
	struct proc_dir_entry *dir;

	dir = proc_mkdir(buffer, NULL);

	if (!dir)
		return;

	bt_cpu_control_set = kmalloc_array(nr, sizeof(unsigned long),
			GFP_KERNEL);

	if (!bt_cpu_control_set)
		return;

	for (i = 0; i < nr; i++) {
		sprintf(buffer, "%s%d", "cpu", i);
		proc_create_data(
			buffer, 0400, dir, &info_fops,
			(void *)((unsigned long *)bt_cpu_control_set + i));
		(*((unsigned long *)bt_cpu_control_set + i)) = 100;
	}
}
#endif
