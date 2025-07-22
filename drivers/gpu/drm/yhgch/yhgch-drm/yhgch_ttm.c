// SPDX-License-Identifier: GPL-2.0

#include <drm/drm_atomic_helper.h>

#include "yhgch_drm_drv.h"

static int yhgch_ttm_io_mem_reserve(struct ttm_bo_device *bdev,
				    struct ttm_mem_reg *mem)
{
	struct ttm_mem_type_manager *man = bdev->man + mem->mem_type;
	struct drm_vram_mm *vmm = drm_vram_mm_of_bdev(bdev);

	if (!(man->flags & TTM_MEMTYPE_FLAG_MAPPABLE))
		return -EINVAL;

	mem->bus.addr = NULL;
	mem->bus.size = mem->num_pages << PAGE_SHIFT;

	switch (mem->mem_type) {
	case TTM_PL_SYSTEM:	/* nothing to do */
		mem->bus.offset = 0;
		mem->bus.base = 0;
		mem->bus.is_iomem = false;
		break;
	case TTM_PL_VRAM:
		mem->bus.offset = mem->start << PAGE_SHIFT;
		mem->bus.base = vmm->vram_base;
		mem->bus.is_iomem = true;

		mem->placement = TTM_PL_FLAG_UNCACHED;

		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static bool yhgch_check_pci_host(struct pci_bus *bus)
{
	struct pci_bus *child = bus;
	struct pci_dev *root = NULL;

	while (child) {
		if (child->parent->parent)
			child = child->parent;
		else
			break;
	}

	root = child->self;

	if ((root->vendor == 0x1db7) && (root->device == 0x5c01))
		return true;
	return false;
}


int yhgch_mm_init(struct yhgch_drm_private *yhgch)
{
	struct drm_vram_mm *vmm;
	int ret;
	struct drm_device *dev = yhgch->dev;
	struct pci_dev *pdev = to_pci_dev(dev->dev);


	vmm = drm_vram_helper_alloc_mm(dev,
				       pci_resource_start(dev->pdev, 0),
				       yhgch->fb_size, &drm_gem_vram_mm_funcs);
	if (IS_ERR(vmm)) {
		ret = PTR_ERR(vmm);
		DRM_ERROR("Error initializing VRAM MM; %d\n", ret);
		return ret;
	}
	if (yhgch_check_pci_host(pdev->bus) && dev->vram_mm->bdev.driver) {
                yhgch->is_5c01_device = true;
                dev->vram_mm->bdev.driver->io_mem_reserve = yhgch_ttm_io_mem_reserve;
        } else {
                yhgch->is_5c01_device = false;
        }

	return 0;
}



void yhgch_mm_fini(struct yhgch_drm_private *yhgch)
{
	if (!yhgch->dev->vram_mm)
		return;

	drm_vram_helper_release_mm(yhgch->dev);
}

int yhgch_gem_create(struct drm_device *dev, u32 size, bool iskernel,
		     struct drm_gem_object **obj)
{
	struct drm_gem_vram_object *gbo;
	int ret;

	*obj = NULL;

	size = roundup(size, PAGE_SIZE);
	if (size == 0)
		return -EINVAL;

	gbo = drm_gem_vram_create(dev, &dev->vram_mm->bdev, size, 0, false);
	if (IS_ERR(gbo)) {
		ret = PTR_ERR(gbo);
		if (ret != -ERESTARTSYS)
			DRM_ERROR("failed to allocate GEM object: %d\n", ret);
		return ret;
	}
	*obj = &gbo->bo.base;
	return 0;
}

int yhgch_dumb_create(struct drm_file *file, struct drm_device *dev,
		      struct drm_mode_create_dumb *args)
{
	struct drm_gem_object *gobj;
	u32 handle;
	int ret;

	args->pitch = ALIGN(args->width * DIV_ROUND_UP(args->bpp, 8), 16);
	args->size = args->pitch * args->height;

	ret = yhgch_gem_create(dev, args->size, false, &gobj);
	if (ret) {
		DRM_ERROR("failed to create GEM object: %d\n", ret);
		return ret;
	}

	ret = drm_gem_handle_create(file, gobj, &handle);
	drm_gem_object_put_unlocked(gobj);
	if (ret) {
		DRM_ERROR("failed to unreference GEM object: %d\n", ret);
		return ret;
	}

	args->handle = handle;
	return 0;
}


static void yhgch_user_framebuffer_destroy(struct drm_framebuffer *fb)
{
	drm_gem_object_put_unlocked(fb->obj[0]);
	drm_framebuffer_cleanup(fb);
	kfree(fb);
}

static const struct drm_framebuffer_funcs yhgch_fb_funcs = {
	.destroy = yhgch_user_framebuffer_destroy,
};

struct yhgch_framebuffer *
yhgch_framebuffer_init(struct drm_device *dev,
		       const struct drm_mode_fb_cmd2 *mode_cmd,
		       struct drm_gem_object *obj)
{
	struct yhgch_framebuffer *yhgch_fb;
	int ret;

	yhgch_fb = kzalloc(sizeof(*yhgch_fb), GFP_KERNEL);
	if (!yhgch_fb) {
		DRM_ERROR("failed to allocate yhgch_fb\n");
		return ERR_PTR(-ENOMEM);
	}

	drm_helper_mode_fill_fb_struct(dev, yhgch_fb, mode_cmd);
	yhgch_fb->obj[0] = obj;
	ret = drm_framebuffer_init(dev, yhgch_fb, &yhgch_fb_funcs);
	if (ret) {
		DRM_ERROR("drm_framebuffer_init failed: %d\n", ret);
		kfree(yhgch_fb);
		return ERR_PTR(ret);
	}

	return yhgch_fb;
}

static struct drm_framebuffer *
yhgch_user_framebuffer_create(struct drm_device *dev,
			      struct drm_file *filp,
			      const struct drm_mode_fb_cmd2 *mode_cmd)
{
	struct drm_gem_object *obj;
	struct yhgch_framebuffer *yhgch_fb;

	DRM_DEBUG_DRIVER("%dx%d, format %c%c%c%c\n",
			 mode_cmd->width, mode_cmd->height,
			 (mode_cmd->pixel_format) & 0xff,
			 (mode_cmd->pixel_format >> 8)  & 0xff,
			 (mode_cmd->pixel_format >> 16) & 0xff,
			 (mode_cmd->pixel_format >> 24) & 0xff);

	obj = drm_gem_object_lookup(filp, mode_cmd->handles[0]);
	if (!obj)
		return ERR_PTR(-ENOENT);

	yhgch_fb = yhgch_framebuffer_init(dev, mode_cmd, obj);
	if (IS_ERR(yhgch_fb)) {
		drm_gem_object_put_unlocked(obj);
		return ERR_PTR((long)yhgch_fb);
	}
	return yhgch_fb;
}

const struct drm_mode_config_funcs yhgch_mode_funcs = {
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
	.fb_create = yhgch_user_framebuffer_create,
};
