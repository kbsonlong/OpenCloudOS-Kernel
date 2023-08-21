/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCHED_BATCH_H
#define _SCHED_BATCH_H
#include <linux/sched/prio.h>

/*
 * SCHED_BT tasks has 140~179 priorities, reflecting
 * the fact that any of them has slower prio than RT and
 * NORMAL/BATCH tasks.
 */

static inline int cfs_prio(int prio)
{
	if (prio >= MAX_RT_PRIO && prio < MAX_PRIO - NICE_WIDTH)
		return 1;
	return 0;
}

static inline int bt_prio(int prio)
{
	if (prio >= MAX_PRIO - NICE_WIDTH && prio < MAX_PRIO)
		return 1;
	return 0;
}

static inline int bt_task(struct task_struct *p)
{
	return bt_prio(p->prio);
}

#endif /* _SCHED_BATCH_H */
