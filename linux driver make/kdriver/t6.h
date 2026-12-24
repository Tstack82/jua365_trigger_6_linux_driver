/* SPDX-License-Identifier: GPL-2.0 */
#ifndef T6_H
#define T6_H

#include <linux/mutex.h>
#include <linux/refcount.h>
#include <linux/types.h>
#include <linux/usb.h>

#define T6_VID 0x0711
#define T6_PID 0x5601

#define EP_BULK_OUT 0x02

#define MAX_CHUNK 102400
#define CTRL_BUF_SIZE 256
#define CTRL_TIMEOUT 2000
#define BULK_TIMEOUT 5000

#define SESSION_VIDEO 0

#define T6_OUTPUTS 2
#define T6_BUFFERS 3

struct drm_device;

struct t6_device {
	struct usb_device *udev;
	struct mutex lock;
	bool disconnected;
	char last_color[16];
	int gamma_ch;
	u8 *ctrl_buf;			/* DMA-able buffer for control transfers */
	u8 *chunk_buf;
	size_t chunk_size;
	u8 *sel_buf;
	struct drm_device *drm;
	u32 seq;
	refcount_t refs;		/* USB bind + DRM device lifetime */
};

extern const u8 t6_mode_1080p[32];

void t6_get(struct t6_device *t6);
void t6_put(struct t6_device *t6);

u32 t6_align16(u32 n);
void t6_fb_pair(int out, u32 width, u32 height, int buffer,
		u32 *luma, u32 *chroma);

int t6_ctrl_out(struct t6_device *t6, u8 req, u16 val, u16 idx,
		const void *data, size_t len);
int t6_ctrl_in(struct t6_device *t6, u8 req, u16 val, u16 idx,
	       void *data, size_t len);
int t6_init(struct t6_device *t6);
int t6_gamma_identity(struct t6_device *t6, int out);
int t6_gamma_zero(struct t6_device *t6, int out, int ch);
int t6_set_mode_raw(struct t6_device *t6, int out, const u8 raw[32]);
int t6_output_enable(struct t6_device *t6, int out, bool enable);
int t6_latch(struct t6_device *t6, int out, u32 width, u32 height);

int t6_bulk_msg(struct t6_device *t6, void *data, size_t len);
int t6_bulk_fill(struct t6_device *t6, u32 addr, size_t total,
		 u8 byte0, u8 byte1);
int t6_bulk_write(struct t6_device *t6, u32 addr, const u8 *data, size_t total);

/* t6_drm.c */
int t6_drm_init(struct t6_device *t6, struct device *parent);
void t6_drm_fini(struct t6_device *t6);

#endif /* T6_H */
