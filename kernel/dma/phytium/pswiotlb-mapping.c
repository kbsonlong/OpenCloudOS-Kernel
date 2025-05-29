// SPDX-License-Identifier: GPL-2.0
/*
 * Auxiliary DMA operations used by arch-independent dma-mapping
 * routines when Phytium software IO tlb is required.
 *
 * Copyright (c) 2024, Phytium Technology Co., Ltd.
 */
#include <linux/memblock.h> /* for max_pfn */
#include <linux/acpi.h>
#include <linux/export.h>
#include <linux/gfp.h>
#include <linux/of_device.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/dma-mapping.h>
dma_addr_t pswiotlb_dma_map_page_distribute(struct device *dev,
			struct page *page, size_t offset,
			size_t size, enum dma_data_direction dir,
			unsigned long attrs)
{
	const struct dma_map_ops *ops = get_dma_ops(dev);
	dma_addr_t addr;

	if (dma_is_direct(ops))
		addr = pswiotlb_dma_direct_map_page(dev, page, offset,
							size, dir, attrs);
	else
		addr = pswiotlb_iommu_dma_map_page(dev, page, offset, size,
							dir, attrs);
	debug_dma_map_page(dev, page, offset, size, dir, addr);

	return addr;
}
EXPORT_SYMBOL(pswiotlb_dma_map_page_distribute);

void pswiotlb_dma_unmap_page_attrs_distribute(struct device *dev,
		dma_addr_t addr, size_t size,
		enum dma_data_direction dir, unsigned long attrs)
{
	const struct dma_map_ops *ops = get_dma_ops(dev);

	if (dma_is_direct(ops))
		pswiotlb_dma_direct_unmap_page(dev, addr, size, dir, attrs);
	else if (ops->unmap_page)
		pswiotlb_iommu_dma_unmap_page(dev, addr, size, dir, attrs);
	debug_dma_unmap_page(dev, addr, size, dir);
}
EXPORT_SYMBOL(pswiotlb_dma_unmap_page_attrs_distribute);

int pswiotlb_dma_map_sg_attrs_distribute(struct device *dev,
		struct scatterlist *sg, int nents,
		enum dma_data_direction dir, unsigned long attrs)
{
	const struct dma_map_ops *ops = get_dma_ops(dev);
	int ents;

	if (dma_is_direct(ops))
		ents = pswiotlb_dma_direct_map_sg(dev, sg, nents, dir, attrs);
	else
		ents = pswiotlb_iommu_dma_map_sg(dev, sg, nents, dir, attrs);

	if (ents > 0)
		debug_dma_map_sg(dev, sg, nents, ents, dir);
	else if (WARN_ON_ONCE(ents != -EINVAL && ents != -ENOMEM &&
			      ents != -EIO))
		return -EIO;

	return ents;
}
EXPORT_SYMBOL(pswiotlb_dma_map_sg_attrs_distribute);

void pswiotlb_dma_unmap_sg_attrs_distribute(struct device *dev,
		struct scatterlist *sg, int nents,
		enum dma_data_direction dir, unsigned long attrs)
{
	const struct dma_map_ops *ops = get_dma_ops(dev);

	if (dma_is_direct(ops))
		pswiotlb_dma_direct_unmap_sg(dev, sg, nents, dir, attrs);
	else if (ops->unmap_sg)
		pswiotlb_iommu_dma_unmap_sg(dev, sg, nents, dir, attrs);
}
EXPORT_SYMBOL(pswiotlb_dma_unmap_sg_attrs_distribute);

void pswiotlb_dma_sync_single_for_cpu_distribute(struct device *dev,
		dma_addr_t addr, size_t size, enum dma_data_direction dir)
{
	const struct dma_map_ops *ops = get_dma_ops(dev);

	if (dma_is_direct(ops))
		pswiotlb_dma_direct_sync_single_for_cpu(dev, addr, size, dir);
	else if (ops->sync_single_for_cpu)
		pswiotlb_iommu_dma_sync_single_for_cpu(dev, addr, size, dir);
	debug_dma_sync_single_for_cpu(dev, addr, size, dir);
}
EXPORT_SYMBOL(pswiotlb_dma_sync_single_for_cpu_distribute);

void pswiotlb_dma_sync_single_for_device_distribute(struct device *dev,
		dma_addr_t addr, size_t size, enum dma_data_direction dir)
{
	const struct dma_map_ops *ops = get_dma_ops(dev);

	if (dma_is_direct(ops))
		pswiotlb_dma_direct_sync_single_for_device(dev, addr,
							   size, dir);
	else if (ops->sync_single_for_device)
		pswiotlb_iommu_dma_sync_single_for_device(dev, addr,
							  size, dir);
	debug_dma_sync_single_for_device(dev, addr, size, dir);
}
EXPORT_SYMBOL(pswiotlb_dma_sync_single_for_device_distribute);

void pswiotlb_dma_sync_sg_for_cpu_distribute(struct device *dev,
		struct scatterlist *sg, int nelems,
		enum dma_data_direction dir)
{
	const struct dma_map_ops *ops = get_dma_ops(dev);

	if (dma_is_direct(ops))
		pswiotlb_dma_direct_sync_sg_for_cpu(dev, sg, nelems, dir);
	else if (ops->sync_sg_for_cpu)
		pswiotlb_iommu_dma_sync_sg_for_cpu(dev, sg, nelems, dir);
	debug_dma_sync_sg_for_cpu(dev, sg, nelems, dir);
}
EXPORT_SYMBOL(pswiotlb_dma_sync_sg_for_cpu_distribute);

void pswiotlb_dma_sync_sg_for_device_distribute(struct device *dev,
		struct scatterlist *sg, int nelems,
		enum dma_data_direction dir)
{
	const struct dma_map_ops *ops = get_dma_ops(dev);

	if (dma_is_direct(ops))
		pswiotlb_dma_direct_sync_sg_for_device(dev, sg, nelems, dir);
	else if (ops->sync_sg_for_device)
		pswiotlb_iommu_dma_sync_sg_for_device(dev, sg, nelems, dir);
	debug_dma_sync_sg_for_device(dev, sg, nelems, dir);
}
EXPORT_SYMBOL(pswiotlb_dma_sync_sg_for_device_distribute);
