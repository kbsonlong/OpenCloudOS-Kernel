// SPDX-License-Identifier: GPL-2.0

#include <linux/mm.h>
#include <linux/mm_inline.h>
#include <linux/sched/mm.h>
#include <linux/wait.h>
#include <linux/sched/signal.h>
#include <linux/spinlock.h>
#include <asm/pgalloc.h>
#include <linux/mmu_notifier.h>
#include <linux/hugetlb.h>

DEFINE_STATIC_KEY_FALSE(async_fork_enabled_key);

/* async fork in staging, 0 means the module is not loaded yet. */
atomic_t async_fork_staging;
EXPORT_SYMBOL_GPL(async_fork_staging);

struct async_fork_ops dummy_async_fork_ops = {
	.async_fork_prepare = 0,
	.async_fork_mm_bind = 0,
	.async_fork_fast = 0,
	.async_fork_fast_done = 0,
	.async_fork_fixup_pmd = 0,
	.async_fork_fixup_vma = 0,
	.async_fork_madvise_vma = 0,
	.async_fork_fixup_vmas = 0,
	.async_fork_rest = 0,
};
EXPORT_SYMBOL_GPL(dummy_async_fork_ops);

struct async_fork_ops *async_fork_ops = &dummy_async_fork_ops;
EXPORT_SYMBOL_GPL(async_fork_ops);

int async_fork_task(struct task_struct *p)
{
	struct mem_cgroup *task_memcg;
	int async_fork = 0;

	if (likely(!async_fork_enabled()) || mem_cgroup_disabled())
		return 0;

	rcu_read_lock();
	task_memcg = mem_cgroup_from_task(p);
	if (task_memcg)
		async_fork = task_memcg->async_fork;
	rcu_read_unlock();

	if (!async_fork)
		return 0;

	return atomic_inc_not_zero(&async_fork_staging);
}

EXPORT_SYMBOL_GPL(init_mm);

#ifdef CONFIG_TRANSPARENT_HUGEPAGE
EXPORT_SYMBOL_GPL(copy_hugetlb_page_range);
EXPORT_SYMBOL_GPL(copy_huge_pmd);
EXPORT_SYMBOL_GPL(copy_huge_pud);
#endif

#if USE_SPLIT_PTE_PTLOCKS && ALLOC_SPLIT_PTLOCKS
EXPORT_SYMBOL_GPL(ptlock_alloc);
EXPORT_SYMBOL_GPL(ptlock_free);
#endif

#ifdef __HAVE_PFNMAP_TRACKING
EXPORT_SYMBOL_GPL(track_pfn_copy);
#endif

#ifdef CONFIG_MMU_NOTIFIER
#ifdef CONFIG_LOCKDEP
EXPORT_SYMBOL_GPL(__mmu_notifier_invalidate_range_start_map);
#endif
EXPORT_SYMBOL_GPL(__mmu_notifier_invalidate_range_start);
EXPORT_SYMBOL_GPL(__mmu_notifier_invalidate_range_end);
#endif
