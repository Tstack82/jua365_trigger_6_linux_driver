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
#define CTRL_BUF_SIZE 1024		/* mode table reads are 512-byte chunks */
#define CTRL_TIMEOUT 2000
#define BULK_TIMEOUT 5000

#define SESSION_VIDEO 0

#define T6_OUTPUTS 2
#define T6_BUFFERS 3

/*
 * Device video memory layout, as the vendor driver chooses it: a JPEG ring
 * at the top (VRAM - 0xA00000), a 0x400 gap below it, then the frame area
 * split into three frame slots per output.  One output takes the whole
 * area; two outputs share it in halves, unless either output's mode table
 * lists a mode at least 2560 wide, in which case the vendor's fixed split
 * applies (output 0 gets 0x0..0x2500000, output 1 0x2500400..VRAM-0x800400).
 * Facts from XXCoreRangerX/mct-linux docs/reference/t6-limits.md and
 * nvaert1986/trigger6-kernel-module kernel/trigger6_model.c (GPL-2.0).
 */
#define T6_VRAM_RING		0xA00000
#define T6_VRAM_GAP		0x400
#define T6_VRAM_SPLIT_A_END	0x2500000
#define T6_VRAM_SPLIT_B_START	0x2500400
#define T6_VRAM_SPLIT_B_TAIL	0x800400
#define T6_VRAM_WIDE		2560
#define T6_VRAM_SPLIT_MIN_SLOT	(0x30u + 1920u * 1080u * 3u / 2u)

enum t6_vram_kind {
	T6_VRAM_ONE,
	T6_VRAM_HALF,
	T6_VRAM_SPLIT,
};

struct t6_vram_layout {
	enum t6_vram_kind kind;
	u32 slot[T6_OUTPUTS][T6_BUFFERS];
	u32 slot_size[T6_OUTPUTS];
};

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

	/* Device memory layout (request 0x88) and reported capabilities */
	u32 ram_mb;
	u8 adapter_outputs;
	u8 table_entries[T6_OUTPUTS];
	u32 table_widest[T6_OUTPUTS];
	bool mode_tables_ok;
	bool layout_ready;
	struct t6_vram_layout vram;

	/* Flip command fence counter and last fence echoed by the adapter */
	u32 flip_fence;
	u32 flip_done_fence;
};

extern const u8 t6_mode_1080p[32];

void t6_get(struct t6_device *t6);
void t6_put(struct t6_device *t6);

u32 t6_align16(u32 n);
void t6_fb_pair(struct t6_device *t6, int out, u32 width, u32 height,
		int buffer, u32 *luma, u32 *chroma, u32 *pitch);
void t6_layout_defaults(struct t6_device *t6);
u32 t6_slot_base(struct t6_device *t6, int out, int buffer);
int t6_flip(struct t6_device *t6, int out, int slot, u32 width, u32 height);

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
