// SPDX-License-Identifier: GPL-2.0-only
/*
 * Based on arch/arm/mm/copypage.c
 *
 * Copyright (C) 2002 Deep Blue Solutions Ltd, All Rights Reserved.
 * Copyright (C) 2012 ARM Ltd.
 */

#include <linux/mm.h>

#include <asm/page.h>
#include <asm/cacheflush.h>
#include <trace/events/kmem.h>

void __cpu_copy_user_page(void *kto, const void *kfrom, unsigned long vaddr)
{
	struct page *page = virt_to_page(kto);
	copy_page(kto, kfrom);
	flush_dcache_page(page);
}
EXPORT_SYMBOL_GPL(__cpu_copy_user_page);

void __cpu_clear_user_page(void *kaddr, unsigned long vaddr)
{
	clear_page(kaddr);
}
EXPORT_SYMBOL_GPL(__cpu_clear_user_page);

DEFINE_STATIC_KEY_FALSE(fast_copy_page_enabled);
EXPORT_SYMBOL_GPL(fast_copy_page_enabled);
void fast_copy_page_switched(const void *from, void *to)
{
	trace_mm_fast_copy_page_switched((unsigned long)from,
					(unsigned long)to);
}
EXPORT_SYMBOL_GPL(fast_copy_page_switched);

#ifdef CONFIG_ARCH_HAS_UACCESS_MCSAFE
void copy_highpage_mc(struct page *to, struct page *from)
{
	void *kto = page_address(to);
	void *kfrom = page_address(from);

	copy_page_mc(kto, kfrom);
}
EXPORT_SYMBOL(copy_highpage_mc);

void copy_user_highpage_mc(struct page *to, struct page *from,
			unsigned long vaddr, struct vm_area_struct *vma)
{
	copy_highpage_mc(to, from);
	flush_dcache_page(to);
}
EXPORT_SYMBOL_GPL(copy_user_highpage_mc);
#endif
