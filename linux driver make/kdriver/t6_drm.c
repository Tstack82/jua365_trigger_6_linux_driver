// SPDX-License-Identifier: GPL-2.0
/*
 * t6_drm - DRM/KMS layer for the MCT Trigger 6 (T6-688SL) USB display adapter.
 *
 * One simple display pipe per HDMI output: connector + CRTC + primary plane.
 * The primary plane takes XRGB8888 dumb buffers, converts them to NV12 and
 * bulk-writes the planes into the adapter's framebuffers.
 */

#include <linux/iosys-map.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>

#include "t6.h"

struct t6_pipe {
	struct drm_simple_display_pipe pipe;
	int output;
	u32 logged_damage;
	u8 *shadow_luma;
	u8 *shadow_chroma;
	u32 shadow_w, shadow_h;
	bool shadow_valid;
};

static int fixed_bars;
module_param(fixed_bars, int, 0444);
MODULE_PARM_DESC(fixed_bars, "ignore the framebuffer and paint gray bars (diagnostic)");

static int fb_mask = 7;
module_param(fb_mask, int, 0644);
MODULE_PARM_DESC(fb_mask, "bitmask of framebuffers to write per commit for output 0 (default 7 = all three)");

static int fb_mask_out1 = 7;
module_param(fb_mask_out1, int, 0644);
MODULE_PARM_DESC(fb_mask_out1, "same bitmask for output 1 (default 7)");

static int num_outputs = T6_OUTPUTS;
module_param(num_outputs, int, 0444);
MODULE_PARM_DESC(num_outputs, "number of HDMI outputs to register (default 2, try 1 to isolate)");

struct t6_connector {
	struct drm_connector conn;
	int output;
};

struct t6_drm {
	struct drm_device drm;
	struct t6_device *t6;
	struct t6_connector connectors[T6_OUTPUTS];
	struct t6_pipe pipes[T6_OUTPUTS];
	struct urb *int_urb;
	u8 int_buf[64];
	struct work_struct hotplug_work;
};

static inline struct t6_drm *to_t6_drm(struct drm_device *drm)
{
	return container_of(drm, struct t6_drm, drm);
}

static inline struct t6_pipe *pipe_to_t6(struct drm_simple_display_pipe *pipe)
{
	return container_of(pipe, struct t6_pipe, pipe);
}

/* ------------------------------------------------------------- connector */

static enum drm_connector_status
t6_conn_detect(struct drm_connector *connector, bool force)
{
	struct t6_connector *c = container_of(connector, struct t6_connector,
					      conn);
	struct t6_drm *d = to_t6_drm(connector->dev);
	u8 v = 0;
	int ret;

	ret = t6_ctrl_in(d->t6, 0x87, c->output, 0, &v, 1);
	if (ret)
		return connector_status_unknown;
	return v ? connector_status_connected : connector_status_disconnected;
}

static int t6_conn_get_modes(struct drm_connector *connector)
{
	struct t6_connector *c = container_of(connector, struct t6_connector,
					      conn);
	struct t6_drm *d = to_t6_drm(connector->dev);
	u8 edid[256];
	int len = 0, i, ret, count = 0;

	for (i = 0; i < 2; i++) {
		ret = t6_ctrl_in(d->t6, 0x80, i * 128, c->output, edid + len,
				 128);
		if (ret)
			break;
		len += 128;
	}
	if (len >= 128) {
		struct edid *e = (struct edid *)edid;

		drm_connector_update_edid_property(connector, e);
		count = drm_add_edid_modes(connector, e);
	}
	if (!count)
		count = drm_add_modes_noedid(connector, 1920, 1080);
	return count;
}

static const struct drm_connector_funcs t6_conn_funcs = {
	.detect = t6_conn_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_connector_helper_funcs t6_conn_helper = {
	.get_modes = t6_conn_get_modes,
};

/* -------------------------------------------------------------- mode table */

/* Find the chip's own 32-byte struct for a DRM mode, so we can echo it back. */
static bool t6_find_mode_raw(struct t6_device *t6, int out,
			    const struct drm_display_mode *mode, u8 raw[32])
{
	u8 chunk[512];
	int off, i;

	for (off = 0; off < 4096; off += 512) {
		bool blank = true;

		if (t6_ctrl_in(t6, 0x89, out, off, chunk, sizeof(chunk)))
			break;
		for (i = 0; i < 512; i++) {
			if (chunk[i]) {
				blank = false;
				break;
			}
		}
		if (blank)
			break;
		for (i = 0; i + 32 <= 512; i += 32) {
			u16 ha = chunk[i + 8] | (chunk[i + 9] << 8);
			u16 va = chunk[i + 16] | (chunk[i + 17] << 8);
			u16 rr = chunk[i + 4] | (chunk[i + 5] << 8);

			if (ha == 0)
				return false;
			if (ha == mode->hdisplay && va == mode->vdisplay &&
			    rr == drm_mode_vrefresh(mode)) {
				memcpy(raw, chunk + i, 32);
				return true;
			}
		}
	}
	return false;
}

/* ------------------------------------------------------------ pixel paths */

static void t6_convert_region(const u8 *src, u32 pitch, u32 w, u32 h,
			      int x0, int y0, int x1, int y1,
			      u8 *luma, u8 *chroma)
{
	int x, y;

	for (y = y0; y < y1; y++) {
		const u32 *row = (const u32 *)(src + (size_t)y * pitch);
		u8 *lrow = luma + (size_t)y * w;

		for (x = x0; x < x1; x++) {
			u32 px = row[x];
			int r = (px >> 16) & 0xff;
			int g = (px >> 8) & 0xff;
			int b = px & 0xff;

			lrow[x] = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
		}
	}

	for (y = y0 & ~1; y < y1; y += 2) {
		const u32 *row0 = (const u32 *)(src + (size_t)y * pitch);
		const u32 *row1 = (const u32 *)(src +
					(size_t)(y + 1 < h ? y + 1 : y) * pitch);
		u8 *crow = chroma + (size_t)(y / 2) * w;

		for (x = x0 & ~1; x < x1; x += 2) {
			int r = 0, g = 0, b = 0, dy, dx;

			for (dy = 0; dy < 2; dy++) {
				const u32 *row = dy ? row1 : row0;

				for (dx = 0; dx < 2; dx++) {
					u32 px = row[x + dx < w ? x + dx : x];

					r += (px >> 16) & 0xff;
					g += (px >> 8) & 0xff;
					b += px & 0xff;
				}
			}
			r /= 4;
			g /= 4;
			b /= 4;
			crow[x] = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
			crow[x + 1] = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
		}
	}
}

/* Write one rectangle of a plane to one framebuffer, coalescing full rows. */
static int t6_write_region(struct t6_device *t6, u32 base, u32 w,
			   int x0, int y0, int x1, int y1, const u8 *src)
{
	int y, ret;

	if (x0 == 0 && x1 == (int)w) {
		/* Rows are contiguous in memory: one session for the block. */
		return t6_bulk_write(t6, base + (size_t)y0 * w,
				     src + (size_t)y0 * w, (size_t)(y1 - y0) * w);
	}
	for (y = y0; y < y1; y++) {
		ret = t6_bulk_write(t6, base + (size_t)y * w + x0,
				    src + (size_t)y * w + x0, x1 - x0);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * Write only the rows inside the rectangle whose content differs from the
 * shadow copy.  The adapter is the bottleneck, so skipping unchanged rows is
 * worth a memcmp.  Full-width runs are coalesced into one session.
 */
static int t6_write_dirty(struct t6_device *t6, u32 base, u32 w,
			  int x0, int y0, int x1, int y1,
			  const u8 *src, const u8 *shadow, bool force)
{
	size_t n = x1 - x0;
	int y, ret;

	if (x0 == 0 && x1 == (int)w) {
		y = y0;
		while (y < y1) {
			int run;

			if (!force && !memcmp(src + (size_t)y * w,
					     shadow + (size_t)y * w, w)) {
				y++;
				continue;
			}
			run = y;
			while (y < y1 && (force ||
					  memcmp(src + (size_t)y * w,
						 shadow + (size_t)y * w, w)))
				y++;
			ret = t6_bulk_write(t6, base + (size_t)run * w,
					    src + (size_t)run * w,
					    (size_t)(y - run) * w);
			if (ret)
				return ret;
		}
		return 0;
	}

	for (y = y0; y < y1; y++) {
		const u8 *s = src + (size_t)y * w + x0;
		const u8 *sh = shadow + (size_t)y * w + x0;

		if (!force && !memcmp(s, sh, n))
			continue;
		ret = t6_bulk_write(t6, base + (size_t)y * w + x0, s, n);
		if (ret)
			return ret;
	}
	return 0;
}

static void t6_pipe_update(struct drm_simple_display_pipe *pipe,
			   struct drm_plane_state *old_state)
{
	struct t6_pipe *p = pipe_to_t6(pipe);
	struct t6_drm *d = to_t6_drm(pipe->crtc.dev);
	struct t6_device *t6 = d->t6;
	struct drm_plane_state *state = pipe->plane.state;
	struct drm_framebuffer *fb = state->fb;
	struct drm_atomic_helper_damage_iter iter;
	struct drm_rect rect;
	struct iosys_map map;
	bool mapped = false;
	bool force = false;
	int x0, y0, x1, y1, b, ret = 0;
	int cx0, cx1, cy0, cy1;
	u32 w, h;
	u8 *luma = NULL, *chroma = NULL;

	if (!fb || !state->crtc)
		return;
	w = fb->width;
	h = fb->height;

	/* Union of the damage rectangles, in framebuffer pixels. */
	x0 = w;
	y0 = h;
	x1 = 0;
	y1 = 0;
	if (old_state) {
		drm_atomic_helper_damage_iter_init(&iter, old_state, state);
		while (drm_atomic_helper_damage_iter_next(&iter, &rect)) {
			x0 = min(x0, (int)rect.x1);
			y0 = min(y0, (int)rect.y1);
			x1 = max(x1, (int)rect.x2);
			y1 = max(y1, (int)rect.y2);
		}
	} else {
		x0 = y0 = 0;
		x1 = w;
		y1 = h;
	}
	x0 = clamp_val(x0, 0, (int)w);
	x1 = clamp_val(x1, 0, (int)w);
	y0 = clamp_val(y0, 0, (int)h);
	y1 = clamp_val(y1, 0, (int)h);
	if (x0 >= x1 || y0 >= y1)
		return;
	if (p->logged_damage < 5) {
		dev_info(pipe->crtc.dev->dev,
			 "update output %d damage %d,%d..%d,%d\n",
			 p->output, x0, y0, x1, y1);
		p->logged_damage++;
	}

	ret = drm_gem_vmap(fb->obj[0], &map);
	if (ret)
		goto out;
	mapped = true;

	luma = vzalloc((size_t)w * t6_align16(h));
	chroma = vzalloc((size_t)w * h / 2);
	if (!luma || !chroma) {
		ret = -ENOMEM;
		goto out;
	}
	t6_convert_region(map.vaddr, fb->pitches[0], w, h,
			  x0, y0, x1, y1, luma, chroma);

	cx0 = x0 & ~1;
	cx1 = min((x1 + 1) & ~1, (int)w);
	cy0 = y0 / 2;
	cy1 = (y1 + 1) / 2;

	if (p->shadow_w != w || p->shadow_h != h) {
		vfree(p->shadow_luma);
		vfree(p->shadow_chroma);
		p->shadow_luma = vzalloc((size_t)w * t6_align16(h));
		p->shadow_chroma = vzalloc((size_t)w * h / 2);
		p->shadow_w = w;
		p->shadow_h = h;
		p->shadow_valid = p->shadow_luma && p->shadow_chroma;
		force = true;
	}

	mutex_lock(&t6->lock);
	for (b = 0; b < T6_BUFFERS; b++) {
		u32 la, ca;

		if (!((p->output ? fb_mask_out1 : fb_mask) & (1 << b)))
			continue;
		t6_fb_pair(p->output, w, h, b, &la, &ca);

		if (p->shadow_valid) {
			ret = t6_write_dirty(t6, la, w, x0, y0, x1, y1,
					     luma, p->shadow_luma, force);
			if (ret)
				break;
			ret = t6_write_dirty(t6, ca, w, cx0, cy0, cx1, cy1,
					     chroma, p->shadow_chroma, force);
			if (ret)
				break;
		} else {
			ret = t6_write_region(t6, la, w, x0, y0, x1, y1, luma);
			if (ret)
				break;
			ret = t6_write_region(t6, ca, w, cx0, cy0, cx1, cy1,
					      chroma);
			if (ret)
				break;
		}
	}
	if (p->shadow_valid && !ret) {
		int y, cy;

		for (y = y0; y < y1; y++)
			memcpy(p->shadow_luma + (size_t)y * w + x0,
			       luma + (size_t)y * w + x0, x1 - x0);
		for (cy = cy0; cy < cy1; cy++)
			memcpy(p->shadow_chroma + (size_t)cy * w + cx0,
			       chroma + (size_t)cy * w + cx0, cx1 - cx0);
	}
	mutex_unlock(&t6->lock);
out:
	if (mapped)
		drm_gem_vunmap(fb->obj[0], &map);
	vfree(luma);
	vfree(chroma);
	if (ret)
		dev_warn_ratelimited(pipe->crtc.dev->dev,
				     "update output %d failed: %d\n",
				     p->output, ret);
}


static void t6_pipe_enable(struct drm_simple_display_pipe *pipe,
			  struct drm_crtc_state *crtc_state,
			  struct drm_plane_state *plane_state)
{
	struct t6_pipe *p = pipe_to_t6(pipe);
	struct t6_drm *d = to_t6_drm(pipe->crtc.dev);
	struct t6_device *t6 = d->t6;
	u8 raw[32];
	int ret;

	mutex_lock(&t6->lock);
	dev_info(pipe->crtc.dev->dev, "enable output %d mode %ux%u@%u\n",
		 p->output, crtc_state->mode.hdisplay,
		 crtc_state->mode.vdisplay, drm_mode_vrefresh(&crtc_state->mode));
	ret = t6_init(t6);
	if (ret)
		goto out;
	ret = t6_output_enable(t6, p->output, false);
	if (ret)
		goto out;
	if (!t6_find_mode_raw(t6, p->output, &crtc_state->mode, raw)) {
		dev_info(pipe->crtc.dev->dev,
			 "no table match for mode, using 1080p struct\n");
		memcpy(raw, t6_mode_1080p, sizeof(raw));
	}
	ret = t6_set_mode_raw(t6, p->output, raw);
	if (ret)
		goto out;
	ret = t6_output_enable(t6, p->output, true);
	if (ret)
		goto out;
	msleep(150);
	ret = t6_gamma_identity(t6, p->output);
	if (ret)
		goto out;
	/* Latch the scanout address with one known-good JPEG frame. */
	if (crtc_state->mode.hdisplay == 1920 && crtc_state->mode.vdisplay == 1080)
		ret = t6_latch(t6, p->output, 1920, 1080);
	else
		dev_warn_once(pipe->crtc.dev->dev,
			      "latch frame is 1080p only for now\n");
out:
	mutex_unlock(&t6->lock);
	if (ret)
		dev_warn(pipe->crtc.dev->dev, "enable output %d failed: %d\n",
			 p->output, ret);
	else
		dev_info(pipe->crtc.dev->dev, "enable output %d done\n",
			 p->output);
}

static void t6_pipe_disable(struct drm_simple_display_pipe *pipe)
{
	struct t6_pipe *p = pipe_to_t6(pipe);
	struct t6_drm *d = to_t6_drm(pipe->crtc.dev);
	struct t6_device *t6 = d->t6;

	mutex_lock(&t6->lock);
	t6_output_enable(t6, p->output, false);
	mutex_unlock(&t6->lock);
}

static const struct drm_simple_display_pipe_funcs t6_pipe_funcs = {
	.enable = t6_pipe_enable,
	.disable = t6_pipe_disable,
	.update = t6_pipe_update,
};

/* --------------------------------------------------------------- hotplug */

static void t6_hotplug_work(struct work_struct *work)
{
	struct t6_drm *d = container_of(work, struct t6_drm, hotplug_work);

	drm_kms_helper_hotplug_event(&d->drm);
}

static void t6_int_complete(struct urb *urb)
{
	struct t6_drm *d = urb->context;
	u32 type = 0;

	if (urb->status == 0 && urb->actual_length >= 4) {
		type = (u32)d->int_buf[0] | ((u32)d->int_buf[1] << 8) |
		       ((u32)d->int_buf[2] << 16) | ((u32)d->int_buf[3] << 24);
		/* 0x04 = status change, 0x20 = current state */
		if (type == 0x04 || type == 0x20)
			schedule_work(&d->hotplug_work);
	}
	if (urb->status != -ENOENT && urb->status != -ESHUTDOWN)
		usb_submit_urb(urb, GFP_ATOMIC);
}

/* --------------------------------------------------------------- driver */

DEFINE_DRM_GEM_FOPS(t6_drm_fops);

static const struct drm_driver t6_drm_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.name = "t6",
	.desc = "MCT Trigger 6 USB display adapter",
	.major = 1,
	.minor = 0,
	.fops = &t6_drm_fops,
	DRM_GEM_SHMEM_DRIVER_OPS,
};

static const struct drm_mode_config_funcs t6_mode_config_funcs = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

int t6_drm_init(struct t6_device *t6, struct device *parent)
{
	static const u32 formats[] = { DRM_FORMAT_XRGB8888 };
	struct t6_drm *d;
	int ret, i;

	d = devm_drm_dev_alloc(parent, &t6_drm_driver, struct t6_drm, drm);
	if (IS_ERR(d))
		return PTR_ERR(d);
	d->t6 = t6;

	ret = drmm_mode_config_init(&d->drm);
	if (ret)
		return ret;
	d->drm.mode_config.funcs = &t6_mode_config_funcs;
	d->drm.mode_config.max_width = 4096;
	d->drm.mode_config.max_height = 4096;

	for (i = 0; i < min(num_outputs, T6_OUTPUTS); i++) {
		struct t6_connector *c = &d->connectors[i];
		struct t6_pipe *p = &d->pipes[i];

		c->output = i;
		p->output = i;
		ret = drmm_connector_init(&d->drm, &c->conn, &t6_conn_funcs,
					 DRM_MODE_CONNECTOR_HDMIA, NULL);
		if (ret)
			return ret;
		drm_connector_helper_add(&c->conn, &t6_conn_helper);
		ret = drm_simple_display_pipe_init(&d->drm, &p->pipe,
						  &t6_pipe_funcs, formats,
						  ARRAY_SIZE(formats), NULL,
						  &c->conn);
		if (ret)
			return ret;
		drm_plane_enable_fb_damage_clips(&p->pipe.plane);
	}

	drm_mode_config_reset(&d->drm);
	ret = drm_dev_register(&d->drm, 0);
	if (ret)
		return ret;
	drm_kms_helper_poll_init(&d->drm);

	INIT_WORK(&d->hotplug_work, t6_hotplug_work);
	d->int_urb = usb_alloc_urb(0, GFP_KERNEL);
	if (d->int_urb) {
		usb_fill_int_urb(d->int_urb, t6->udev,
				 usb_rcvintpipe(t6->udev, 3),
				 d->int_buf, sizeof(d->int_buf),
				 t6_int_complete, d, 1);
		if (usb_submit_urb(d->int_urb, GFP_KERNEL)) {
			usb_free_urb(d->int_urb);
			d->int_urb = NULL;
		}
	}
	t6->drm = &d->drm;
	return 0;
}

void t6_drm_fini(struct t6_device *t6)
{
	struct t6_drm *d;

	if (!t6->drm)
		return;
	d = to_t6_drm(t6->drm);
	if (d->int_urb) {
		usb_kill_urb(d->int_urb);
		usb_free_urb(d->int_urb);
		d->int_urb = NULL;
	}
	cancel_work_sync(&d->hotplug_work);
	drm_kms_helper_poll_fini(t6->drm);
	drm_dev_unplug(t6->drm);
	t6->drm = NULL;
}
