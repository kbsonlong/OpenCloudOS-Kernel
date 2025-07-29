/* YHGCH SoC drm driver
 *
 * Based on the smi drm driver.
 *
 * Copyright (c) 2020 SMI Limited.
 *
 * Author:
 *	
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 */

#ifndef YHGCH_DRM_DRV_H
#define YHGCH_DRM_DRV_H

#include <drm/drmP.h>
#include <drm/drm_atomic.h>
#include <drm/drm_fb_helper.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_vram_helper.h>
#include <drm/drm_vram_mm_helper.h>

struct drm_device;
struct drm_gem_object;

#define yhgch_framebuffer drm_framebuffer

struct yhgch_fbdev {
	struct drm_fb_helper helper;
	struct yhgch_framebuffer *fb;
	int size;
};

struct yhgch_cursor {
    struct drm_gem_vram_object *gbo[2];
    unsigned int next_index;
};

struct yhgch_drm_private {
	/* hw */
	void __iomem   *mmio;
	void __iomem   *fb_map;
	unsigned long  fb_base;
	unsigned long  fb_size;

	/* drm */
	struct drm_device  *dev;
	bool mode_config_initialized;
	struct drm_atomic_state * suspend_state;

	/* fbdev */
	struct yhgch_fbdev *fbdev;

	/* hw cursor */
	struct yhgch_cursor cursor;

	bool is_5c01_device;
};

#define to_yhgch_framebuffer(x) container_of(x, struct yhgch_framebuffer, fb)


void yhgch_set_power_mode(struct yhgch_drm_private *priv,
			  unsigned int power_mode);
void yhgch_set_current_gate(struct yhgch_drm_private *priv,
			    unsigned int gate);
int yhgch_load(struct drm_device *dev, unsigned long flags);
void yhgch_unload(struct drm_device *dev);

int yhgch_de_init(struct yhgch_drm_private *priv);
int yhgch_vdac_init(struct yhgch_drm_private *priv);
int yhgch_fbdev_init(struct yhgch_drm_private *priv);
void yhgch_fbdev_fini(struct yhgch_drm_private *priv);

int yhgch_gem_create(struct drm_device *dev, u32 size, bool iskernel, struct drm_gem_object **obj);
struct yhgch_framebuffer *
yhgch_framebuffer_init(struct drm_device *dev,
		       const struct drm_mode_fb_cmd2 *mode_cmd,
		       struct drm_gem_object *obj);

int yhgch_mm_init(struct yhgch_drm_private *yhgch);
void yhgch_mm_fini(struct yhgch_drm_private *yhgch);
int yhgch_dumb_create(struct drm_file *file, struct drm_device *dev,
		      struct drm_mode_create_dumb *args);

extern const struct drm_mode_config_funcs yhgch_mode_funcs;

/* yhgch_drm_cursor.c */
int yhgch_cursor_init(struct yhgch_drm_private *priv);
void yhgch_cursor_fini(struct yhgch_drm_private *priv);
int yhgch_crtc_cursor_set(struct drm_crtc *crtc,
						struct drm_file *file_priv,
						uint32_t handle, uint32_t width,
						uint32_t height);
int yhgch_crtc_cursor_move(struct drm_crtc *crtc, int x, int y);
unsigned char getKVMHWCursorSetting(struct yhgch_drm_private *priv);

#endif
