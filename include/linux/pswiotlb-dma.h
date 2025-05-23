/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DMA operations based on Phytium software IO tlb that
 * map physical memory.
 *
 * Copyright (c) 2024, Phytium Technology Co., Ltd.
 */
#ifndef _KERNEL_PSWIOTLB_DMA_DIRECT_H
#define _KERNEL_PSWIOTLB_DMA_DIRECT_H

#include <linux/iommu.h>
#include <linux/swiotlb.h>
#include <linux/pswiotlb.h>

extern bool pswiotlb_force_disable;
int pswiotlb_dma_direct_map_sg(struct device *dev, struct scatterlist *sgl,
		int nents, enum dma_data_direction dir,
		unsigned long attrs);
dma_addr_t pswiotlb_dma_map_page_distribute(struct device *dev,
		struct page *page, size_t offset, size_t size,
		enum dma_data_direction dir, unsigned long attrs);
void pswiotlb_dma_unmap_page_attrs_distribute(struct device *dev,
		dma_addr_t addr, size_t size,
		enum dma_data_direction dir, unsigned long attrs);
int pswiotlb_dma_map_sg_attrs_distribute(struct device *dev,
		struct scatterlist *sg, int nents,
		enum dma_data_direction dir, unsigned long attrs);
void pswiotlb_dma_unmap_sg_attrs_distribute(struct device *dev,
		struct scatterlist *sg, int nents,
		enum dma_data_direction dir, unsigned long attrs);
void pswiotlb_dma_sync_single_for_cpu_distribute(struct device *dev,
		dma_addr_t addr, size_t size, enum dma_data_direction dir);
void pswiotlb_dma_sync_single_for_device_distribute(struct device *dev,
		dma_addr_t addr, size_t size, enum dma_data_direction dir);
void pswiotlb_dma_sync_sg_for_cpu_distribute(struct device *dev,
		struct scatterlist *sg, int nelems,
		enum dma_data_direction dir);
void pswiotlb_dma_sync_sg_for_device_distribute(struct device *dev,
		struct scatterlist *sg, int nelems,
		enum dma_data_direction dir);

dma_addr_t pswiotlb_iommu_dma_map_page(struct device *dev, struct page *page,
		unsigned long offset, size_t size, enum dma_data_direction dir,
		unsigned long attrs);
void pswiotlb_iommu_dma_unmap_page(struct device *dev, dma_addr_t dma_handle,
		size_t size, enum dma_data_direction dir, unsigned long attrs);
int pswiotlb_iommu_dma_map_sg(struct device *dev, struct scatterlist *sg,
		int nents, enum dma_data_direction dir, unsigned long attrs);
void pswiotlb_iommu_dma_unmap_sg(struct device *dev, struct scatterlist *sg,
		int nents, enum dma_data_direction dir, unsigned long attrs);
void pswiotlb_iommu_dma_sync_single_for_cpu(struct device *dev,
		dma_addr_t dma_handle, size_t size,
		enum dma_data_direction dir);
void pswiotlb_iommu_dma_sync_single_for_device(struct device *dev,
		dma_addr_t dma_handle, size_t size,
		enum dma_data_direction dir);
void pswiotlb_iommu_dma_sync_sg_for_cpu(struct device *dev,
		struct scatterlist *sgl, int nelems,
		enum dma_data_direction dir);
void pswiotlb_iommu_dma_sync_sg_for_device(struct device *dev,
		struct scatterlist *sgl, int nelems,
		enum dma_data_direction dir);

static inline bool check_if_pswiotlb_is_applicable(struct device *dev)
{
	if (dev && dev->can_use_pswiotlb && is_phytium_ps_socs()
				&& !pswiotlb_force_disable) {
		if (dev->numa_node == NUMA_NO_NODE ||
			dev->numa_node != dev->local_node)
			dev->numa_node = dev->local_node;

		if (dev_is_pci(dev) && (dev->numa_node != NUMA_NO_NODE))
			return true;
	}

	return false;
}

#if defined(CONFIG_ARCH_HAS_SYNC_DMA_FOR_DEVICE) || \
	defined(CONFIG_PSWIOTLB)
void pswiotlb_dma_direct_sync_sg_for_device(struct device *dev,
		struct scatterlist *sgl, int nents,
		enum dma_data_direction dir);
#else
static inline void pswiotlb_dma_direct_sync_sg_for_device(struct device *dev,
		struct scatterlist *sgl, int nents,
		enum dma_data_direction dir)
{
}
#endif

#if defined(CONFIG_ARCH_HAS_SYNC_DMA_FOR_CPU) || \
	defined(CONFIG_ARCH_HAS_SYNC_DMA_FOR_CPU_ALL) || \
	defined(CONFIG_PSWIOTLB)
void pswiotlb_dma_direct_unmap_sg(struct device *dev, struct scatterlist *sgl,
		int nents, enum dma_data_direction dir, unsigned long attrs);
void pswiotlb_dma_direct_sync_sg_for_cpu(struct device *dev,
		struct scatterlist *sgl, int nents,
		enum dma_data_direction dir);
#else
static inline void pswiotlb_dma_direct_unmap_sg(struct device *dev,
		struct scatterlist *sgl, int nents,
		enum dma_data_direction dir, unsigned long attrs)
{
}
static inline void pswiotlb_dma_direct_sync_sg_for_cpu(struct device *dev,
		struct scatterlist *sgl, int nents,
		enum dma_data_direction dir)
{
}
#endif

void pswiotlb_dma_direct_sync_single_for_device(struct device *dev,
		dma_addr_t addr, size_t size, enum dma_data_direction dir);


void pswiotlb_dma_direct_sync_single_for_cpu(struct device *dev,
		dma_addr_t addr, size_t size, enum dma_data_direction dir);

dma_addr_t pswiotlb_dma_direct_map_page(struct device *dev,
		struct page *page, unsigned long offset, size_t size,
		enum dma_data_direction dir, unsigned long attrs);


void pswiotlb_dma_direct_unmap_page(struct device *dev, dma_addr_t addr,
		size_t size, enum dma_data_direction dir, unsigned long attrs);

#endif /* _KERNEL_PSWIOTLB_DMA_DIRECT_H */
