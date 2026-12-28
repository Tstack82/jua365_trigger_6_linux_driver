// SPDX-License-Identifier: GPL-2.0
/*
 * t6_core - MCT Trigger 6 (T6-688SL) protocol helpers.
 *
 * Shared by the USB driver (t6_usb.c) and the DRM layer (t6_drm.c).
 * Protocol facts come from the userspace PoC (t6poc/) and PROTOCOL-NOTES.md.
 */

#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
#include <asm/unaligned.h>
#else
#include <linux/unaligned.h>
#endif

#include "t6.h"
#include "t6_latch_jpeg.h"

/* 1920x1080@60 mode struct, exactly as the Windows driver sent it. */
const u8 t6_mode_1080p[32] = {
	0x14, 0x44, 0x02, 0x00, 0x3c, 0x00, 0x98, 0x08,
	0x80, 0x07, 0xd8, 0x07, 0x2c, 0x00, 0x65, 0x04,
	0x38, 0x04, 0x3c, 0x04, 0x05, 0x00, 0xbb, 0x02,
	0xe8, 0x03, 0x1d, 0x01, 0x01, 0x01, 0x00, 0x00,
};

u32 t6_align16(u32 n)
{
	return (n + 15) & ~15u;
}

/* Three slots in [start, end), each rounded up to 32 bytes. */
static void t6_vram_region(struct t6_vram_layout *l, unsigned int o,
			   u32 start, u32 end)
{
	u32 d, last;

	if (end <= start) {
		l->slot[o][0] = start;
		l->slot[o][1] = start;
		l->slot[o][2] = start;
		l->slot_size[o] = 0;
		return;
	}
	d = (end - start) / T6_BUFFERS;
	l->slot[o][0] = start;
	l->slot[o][1] = (l->slot[o][0] + d + 31) & ~31u;
	l->slot[o][2] = (l->slot[o][1] + d + 31) & ~31u;
	last = l->slot[o][2] < end ? end - l->slot[o][2] : 0;
	l->slot_size[o] = min(l->slot[o][1] - l->slot[o][0],
			      min(l->slot[o][2] - l->slot[o][1], last));
}

static void t6_vram_layout(u32 ram_mb, unsigned int outputs, bool wide,
			   struct t6_vram_layout *l)
{
	u32 ram = ram_mb << 20;
	u32 end = ram - T6_VRAM_RING - T6_VRAM_GAP;

	memset(l, 0, sizeof(*l));
	if (ram_mb < 20) {
		/* Unrealistic value: keep the known-good 58 MiB split. */
		l->kind = T6_VRAM_SPLIT;
		t6_vram_region(l, 0, 0, T6_VRAM_SPLIT_A_END);
		if (outputs > 1)
			t6_vram_region(l, 1, T6_VRAM_SPLIT_B_START,
				       (58u << 20) - T6_VRAM_SPLIT_B_TAIL);
		return;
	}
	if (outputs < 2) {
		l->kind = T6_VRAM_ONE;
		t6_vram_region(l, 0, 0, end);
		return;
	}
	if (wide && ram > T6_VRAM_SPLIT_B_TAIL &&
	    ram - T6_VRAM_SPLIT_B_TAIL > T6_VRAM_SPLIT_B_START &&
	    (ram - T6_VRAM_SPLIT_B_TAIL - T6_VRAM_SPLIT_B_START) /
	    T6_BUFFERS >= T6_VRAM_SPLIT_MIN_SLOT) {
		l->kind = T6_VRAM_SPLIT;
		t6_vram_region(l, 0, 0, T6_VRAM_SPLIT_A_END);
		t6_vram_region(l, 1, T6_VRAM_SPLIT_B_START,
			       ram - T6_VRAM_SPLIT_B_TAIL);
		return;
	}
	l->kind = T6_VRAM_HALF;
	t6_vram_region(l, 0, 0, end / 2 - T6_VRAM_GAP);
	t6_vram_region(l, 1, (end / 2 + 31) & ~31u, end);
}

void t6_layout_defaults(struct t6_device *t6)
{
	t6->adapter_outputs = T6_OUTPUTS;
	t6->table_entries[0] = 30;
	t6->table_entries[1] = 30;
	t6_vram_layout(58, T6_OUTPUTS, true, &t6->vram);
}

u32 t6_slot_base(struct t6_device *t6, int out, int buffer)
{
	return t6->vram.slot[out][buffer % T6_BUFFERS];
}

void t6_fb_pair(struct t6_device *t6, int out, u32 width, u32 height,
		int buffer, u32 *luma, u32 *chroma, u32 *pitch)
{
	u32 p = t6_align16(width);
	u32 base = t6_slot_base(t6, out, buffer) + 0x30;

	*luma = base;
	*chroma = base + p * height;
	if (pitch)
		*pitch = p;
}

/* ---------------------------------------------------------------- control */

int t6_ctrl_out(struct t6_device *t6, u8 req, u16 val, u16 idx,
		const void *data, size_t len)
{
	int ret;

	if (len > CTRL_BUF_SIZE)
		return -EINVAL;
	if (len)
		memcpy(t6->ctrl_buf, data, len);
	ret = usb_control_msg(t6->udev, usb_sndctrlpipe(t6->udev, 0), req,
			      USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      val, idx, t6->ctrl_buf, len, CTRL_TIMEOUT);
	return ret < 0 ? ret : 0;
}

int t6_ctrl_in(struct t6_device *t6, u8 req, u16 val, u16 idx,
	       void *data, size_t len)
{
	int ret, tries;

	if (len > CTRL_BUF_SIZE)
		return -EINVAL;
	for (tries = 0; tries < 3; tries++) {
		ret = usb_control_msg(t6->udev, usb_rcvctrlpipe(t6->udev, 0),
				      req,
				      USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
				      val, idx, t6->ctrl_buf, len, CTRL_TIMEOUT);
		if (ret >= 0) {
			if (ret != len)
				dev_info(&t6->udev->dev,
					 "short read 0x%02x: %d/%zu\n",
					 req, ret, len);
			memcpy(data, t6->ctrl_buf, min((size_t)ret, len));
			if ((size_t)ret < len)
				memset((u8 *)data + ret, 0, len - ret);
			return 0;
		}
		/* A stalled control request is cleared by the next SETUP. */
		if (ret != -EPIPE)
			break;
		dev_info(&t6->udev->dev, "read 0x%02x stalled, retrying\n", req);
		msleep(5);
	}
	return ret;
}

struct t6_init_read {
	u8 req;
	u16 val;
	u16 idx;
	u16 len;
};

static const struct t6_init_read t6_init_before_23[] = {
	{ 0xB0, 0x0000, 0x0001, 4 },	/* boot code version */
	{ 0xB0, 0x0000, 0x0002, 4 },	/* image code version */
	{ 0xB0, 0x0000, 0x0004, 4 },	/* vendor command version */
	{ 0xB0, 0x0000, 0x0000, 4 },	/* hardware platform */
	{ 0xB0, 0x0000, 0x0005, 8 },	/* serial number */
	{ 0xB4, 0x0000, 0x0000, 4 },
	{ 0xB0, 0x0000, 0x0003, 16 },	/* project code */
	{ 0xB1, 0x0000, 0x0000, 132 },	/* video session info */
	{ 0xCC, 0x0001, 0x0000, 104 },
	{ 0xB1, 0x0000, 0x0000, 132 },
	{ 0xB1, 0x0000, 0x0003, 132 },	/* audio session info */
	{ 0xA1, 0x0000, 0x0000, 16 },
	{ 0xA4, 0x0000, 0x0000, 16 },
	{ 0xA1, 0x0000, 0x0001, 16 },
	{ 0xA5, 0x0000, 0x0000, 32 },
	{ 0xA2, 0x0000, 0x0000, 16 },
	{ 0xA3, 0x0000, 0x0000, 40 },	/* 0x40,0x23 writes a modified copy */
};

static const struct t6_init_read t6_init_after_23[] = {
	{ 0xB3, 0x0000, 0x0000, 112 },	/* DISP data */
	{ 0x88, 0x0000, 0x0000, 1 },	/* video RAM size */
};

static void t6_parse_device_info(struct t6_device *t6, const u8 *info)
{
	unsigned int i, present = 0;

	if (memcmp(info, "DISP", 4))
		return;
	for (i = 0; i < T6_OUTPUTS; i++) {
		u32 v = get_unaligned_le32(info + 88 + 4 * i);

		if (!(v & 0xf))
			break;
		t6->table_entries[i] = (v >> 8) & 0xff;
		present++;
	}
	if (present)
		t6->adapter_outputs = present;
}

/*
 * One output's mode table (request 0x89): wValue = output, wIndex = byte
 * offset, 32-byte entries.  Only needs the entry count and the widest mode
 * (for the VRAM layout choice); the full timing blobs are read by DRM.
 */
static bool t6_read_mode_table(struct t6_device *t6, int out)
{
	unsigned int entries = t6->table_entries[out] ? : 30;
	unsigned int max, got = 0, n = 0;
	u32 widest = 0;

	if (entries > 64)
		entries = 64;
	max = entries * 32;
	while (got < max) {
		u8 chunk[512];
		unsigned int len = min(max - got, (unsigned int)sizeof(chunk));
		unsigned int i;
		int ret;

		ret = t6_ctrl_in(t6, 0x89, (u16)out, (u16)got, chunk, len);
		if (ret)
			break;
		for (i = 0; i + 32 <= len; i += 32) {
			const u8 *e = chunk + i;
			u32 clk = get_unaligned_le32(e);
			u16 refresh = get_unaligned_le16(e + 4);
			u16 htotal = get_unaligned_le16(e + 6);
			u16 w = get_unaligned_le16(e + 8);
			u16 vtotal = get_unaligned_le16(e + 14);
			u16 h = get_unaligned_le16(e + 16);

			if (!clk || clk > 600000 || !refresh || refresh > 240 ||
			    w < 320 || h < 200 || htotal <= w || vtotal <= h)
				goto done;
			widest = max(widest, (u32)w);
			n++;
		}
		got += len;
	}
done:
	if (!n)
		return false;
	t6->table_widest[out] = widest;
	return true;
}

static void t6_choose_layout(struct t6_device *t6)
{
	unsigned int out, ok = 0;
	bool wide = true;

	for (out = 0; out < T6_OUTPUTS; out++) {
		if (t6_read_mode_table(t6, out))
			ok++;
	}
	t6->mode_tables_ok = ok >= min((unsigned int)t6->adapter_outputs,
				       (unsigned int)T6_OUTPUTS);
	if (t6->mode_tables_ok) {
		wide = false;
		for (out = 0; out < T6_OUTPUTS; out++)
			if (t6->table_widest[out] >= T6_VRAM_WIDE)
				wide = true;
	}
	if (t6->ram_mb < 20)
		t6->ram_mb = 58;
	t6_vram_layout(t6->ram_mb, t6->adapter_outputs, wide, &t6->vram);
	dev_info(&t6->udev->dev,
		 "VRAM %u MiB, %u output(s), %s layout, slots %u KiB/%u KiB (mode tables %s)\n",
		 t6->ram_mb, t6->adapter_outputs,
		 t6->vram.kind == T6_VRAM_ONE ? "one-output" :
		 t6->vram.kind == T6_VRAM_HALF ? "halves" : "fixed-split",
		 t6->vram.slot_size[0] >> 10,
		 t6->vram.slot_size[T6_OUTPUTS - 1] >> 10,
		 ok ? "read" : "unreadable, assuming wide");
}

int t6_init(struct t6_device *t6)
{
	u8 a3[40];
	u8 buf[132];
	u32 payload[10];
	bool have_a3 = false;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(t6_init_before_23); i++) {
		const struct t6_init_read *r = &t6_init_before_23[i];

		ret = t6_ctrl_in(t6, r->req, r->val, r->idx, buf, r->len);
		if (ret) {
			dev_warn(&t6->udev->dev,
				 "init read 0x%02x failed: %d, continuing\n",
				 r->req, ret);
			usleep_range(200, 500);
			continue;
		}
		if (r->req == 0xA3) {
			memcpy(a3, buf, sizeof(a3));
			have_a3 = true;
		}
		usleep_range(200, 500);
	}

	if (have_a3) {
		/* 0xc0,0xa3 fields: 0 -> 3, 2 and 3 -> 0x1f, rest unchanged. */
		memcpy(payload, a3, sizeof(payload));
		payload[0] = 3;
		payload[2] = 0x1f;
		payload[3] = 0x1f;
	} else {
		/* Fallback: the payload seen in the capture. */
		static const u32 capture[10] = {
			3, 0, 0x1f, 0x1f, 0xf, 0xf, 0xf, 0xf, 0xf, 0xf
		};

		memcpy(payload, capture, sizeof(payload));
	}

	ret = t6_ctrl_out(t6, 0x23, 0, 0, payload, sizeof(payload));
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(t6_init_after_23); i++) {
		const struct t6_init_read *r = &t6_init_after_23[i];

		ret = t6_ctrl_in(t6, r->req, r->val, r->idx, buf, r->len);
		if (ret) {
			dev_warn(&t6->udev->dev,
				 "init read 0x%02x failed: %d, continuing\n",
				 r->req, ret);
			continue;
		}
		if (r->req == 0xB3)
			t6_parse_device_info(t6, buf);
		else if (r->req == 0x88 && buf[0] >= 20)
			t6->ram_mb = buf[0];
	}
	if (!t6->layout_ready) {
		if (!t6->adapter_outputs)
			t6->adapter_outputs = T6_OUTPUTS;
		t6_choose_layout(t6);
		t6->layout_ready = true;
	}

	/* Arm both outputs, like the vendor driver. */
	ret = t6_ctrl_out(t6, 0x1C, 0x0000, 0, NULL, 0);
	if (ret)
		return ret;
	ret = t6_ctrl_out(t6, 0x1C, 0x0100, 0, NULL, 0);
	if (ret)
		return ret;
	return t6_ctrl_out(t6, 0x31, 0, 0, NULL, 0);
}

int t6_gamma_identity(struct t6_device *t6, int out)
{
	static const u16 channels[3] = { 0x0100, 0x0200, 0x0400 };
	static const u8 activity_busy[16] = {
		0x01, 0, 0, 0, 0, 0, 0, 0, 0x80, 0x25, 0, 0, 0, 0, 0x02, 0
	};
	static const u8 activity_idle[16] = {
		0x00, 0, 0, 0, 0, 0, 0, 0, 0x80, 0x25, 0, 0, 0, 0, 0x02, 0
	};
	u8 ramp[256];
	int i, ret;

	for (i = 0; i < 256; i++)
		ramp[i] = i;

	ret = t6_ctrl_out(t6, 0x24, 0, 0, activity_busy, sizeof(activity_busy));
	if (ret)
		return ret;
	ret = t6_ctrl_out(t6, 0x1C, (u16)(out << 8), 0, NULL, 0);
	if (ret)
		return ret;
	for (i = 0; i < 3; i++) {
		ret = t6_ctrl_out(t6, 0x1D, (u16)(out << 8), channels[i],
				  ramp, sizeof(ramp));
		if (ret)
			return ret;
	}
	ret = t6_ctrl_out(t6, 0x1C, (u16)((out << 8) | 0x02), 0, NULL, 0);
	if (ret)
		return ret;
	return t6_ctrl_out(t6, 0x24, 0, 0, activity_idle, sizeof(activity_idle));
}

/*
 * Zero one gamma channel (0, 1, 2) to find out which colour it controls, or
 * pass ch < 0 to restore the identity ramp on all three.
 */
int t6_gamma_zero(struct t6_device *t6, int out, int ch)
{
	static const u16 channels[3] = { 0x0100, 0x0200, 0x0400 };
	static const u8 activity_busy[16] = {
		0x01, 0, 0, 0, 0, 0, 0, 0, 0x80, 0x25, 0, 0, 0, 0, 0x02, 0
	};
	static const u8 activity_idle[16] = {
		0x00, 0, 0, 0, 0, 0, 0, 0, 0x80, 0x25, 0, 0, 0, 0, 0x02, 0
	};
	u8 identity[256], zero[256] = { 0 };
	int i, ret;

	for (i = 0; i < 256; i++)
		identity[i] = i;

	ret = t6_ctrl_out(t6, 0x24, 0, 0, activity_busy, sizeof(activity_busy));
	if (ret)
		return ret;
	ret = t6_ctrl_out(t6, 0x1C, (u16)(out << 8), 0, NULL, 0);
	if (ret)
		return ret;
	for (i = 0; i < 3; i++) {
		const u8 *ramp = (i == ch) ? zero : identity;

		ret = t6_ctrl_out(t6, 0x1D, (u16)(out << 8), channels[i],
				  ramp, 256);
		if (ret)
			return ret;
	}
	ret = t6_ctrl_out(t6, 0x1C, (u16)((out << 8) | 0x02), 0, NULL, 0);
	if (ret)
		return ret;
	return t6_ctrl_out(t6, 0x24, 0, 0, activity_idle, sizeof(activity_idle));
}

int t6_set_mode_raw(struct t6_device *t6, int out, const u8 raw[32])
{
	return t6_ctrl_out(t6, 0x12, (u16)out, 0, raw, 32);
}

int t6_output_enable(struct t6_device *t6, int out, bool enable)
{
	return t6_ctrl_out(t6, 0x03, (u16)out, enable ? 1 : 0, NULL, 0);
}

/*
 * The adapter latches its scanout address from the 48-byte video header.  Raw
 * plane writes alone do not latch it, so after a mode set we push one
 * known-good JPEG through the video path, then updates can stay raw.
 * Verified on hardware 22 Dec 2026.
 */
static u32 t6_staging_base(struct t6_device *t6, u32 width, u32 height)
{
	u32 end = 0x03000000;
	int o, b;

	for (o = 0; o < T6_OUTPUTS; o++) {
		for (b = 0; b < T6_BUFFERS; b++) {
			u32 luma, chroma, pitch, fb_end;

			t6_fb_pair(t6, o, width, height, b, &luma, &chroma,
				   &pitch);
			fb_end = chroma + pitch * height / 2;
			if (fb_end > end)
				end = fb_end;
		}
	}
	return (end + 0xFFFF) & ~0xFFFFu;
}

/*
 * Empty flip: the 48-byte video header with data length 0 tells the adapter
 * to scan out the NV12 planes that are already in the slot.  This is also
 * how the scanout is latched after a mode set (no JPEG frame needed), and
 * every flip carries a fence ID the adapter echoes on the interrupt
 * endpoint (event flag 0x04, fence at offset 12), so the driver knows which
 * slot is on screen without any readback register.
 */
int t6_flip(struct t6_device *t6, int out, int slot, u32 width, u32 height)
{
	u8 header[48] = { 0 };
	u32 pitch = t6_align16(width);
	u32 base = t6_slot_base(t6, out, slot);
	u32 luma = base + 0x30;
	u32 chroma = luma + pitch * height;

	put_unaligned_le32(3 + out, header + 0);	/* flip command */
	put_unaligned_le32(0, header + 4);		/* no image data */
	put_unaligned_le32(++t6->flip_fence, header + 8);
	put_unaligned_le32(6, header + 12);		/* target NV12 */
	put_unaligned_le16((u16)pitch, header + 16);
	put_unaligned_le16((u16)pitch, header + 18);
	put_unaligned_le32(luma, header + 20);
	put_unaligned_le32(chroma, header + 24);
	put_unaligned_le32(luma, header + 28);		/* plane 2 = plane 0 */
	put_unaligned_le32(6, header + 32);		/* source NV12 */

	return t6_bulk_write(t6, base, header, sizeof(header));
}

/* Legacy latch (JPEG frame) used only if the flip command fails. */
int t6_latch(struct t6_device *t6, int out, u32 width, u32 height)
{
	u8 header[48] = { 0 };
	u32 luma, chroma, pitch;
	size_t total = sizeof(header) + t6_latch_jpeg_len;
	u8 *buf;
	int ret;

	t6_fb_pair(t6, out, width, height, 0, &luma, &chroma, &pitch);

	put_unaligned_le32(3 + out, header + 0);
	put_unaligned_le32(t6_latch_jpeg_len, header + 4);
	put_unaligned_le32(++t6->seq, header + 8);
	put_unaligned_le32(6, header + 12);
	put_unaligned_le16((u16)pitch, header + 16);
	put_unaligned_le16((u16)pitch, header + 18);
	put_unaligned_le32(luma, header + 20);
	put_unaligned_le32(chroma, header + 24);
	put_unaligned_le32(0x0D, header + 32);

	buf = kmalloc(total, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	memcpy(buf, header, sizeof(header));
	memcpy(buf + sizeof(header), t6_latch_jpeg, t6_latch_jpeg_len);
	ret = t6_bulk_write(t6, t6_staging_base(t6, width, height), buf, total);
	kfree(buf);
	return ret;
}

/* ------------------------------------------------------------------- bulk */

int t6_bulk_msg(struct t6_device *t6, void *data, size_t len)
{
	int actual, ret;

	ret = usb_bulk_msg(t6->udev, usb_sndbulkpipe(t6->udev, EP_BULK_OUT),
			   data, len, &actual, BULK_TIMEOUT);
	if (ret)
		return ret;
	return actual == len ? 0 : -EIO;
}

static void t6_select(struct t6_device *t6, u32 addr, size_t total,
		      size_t chunk, size_t written)
{
	u32 *sel = (u32 *)t6->sel_buf;

	sel[0] = SESSION_VIDEO;
	sel[1] = total;
	sel[2] = addr;
	sel[3] = chunk;
	sel[4] = written;
	sel[5] = (written + chunk < total) ? 1 : 0;
	sel[6] = 0;
	sel[7] = 0;
}

int t6_bulk_fill(struct t6_device *t6, u32 addr, size_t total,
		 u8 byte0, u8 byte1)
{
	size_t written = 0;
	int ret;

	while (written < total) {
		size_t chunk = min(total - written, (size_t)t6->chunk_size);
		size_t i;

		for (i = 0; i < chunk; i += 2) {
			t6->chunk_buf[i] = byte0;
			if (i + 1 < chunk)
				t6->chunk_buf[i + 1] = byte1;
		}

		t6_select(t6, addr, total, chunk, written);
		ret = t6_bulk_msg(t6, t6->sel_buf, 32);
		if (ret)
			return ret;
		ret = t6_bulk_msg(t6, t6->chunk_buf, chunk);
		if (ret)
			return ret;
		written += chunk;
	}
	return 0;
}

int t6_bulk_write(struct t6_device *t6, u32 addr, const u8 *data, size_t total)
{
	size_t written = 0;
	int ret;

	while (written < total) {
		size_t chunk = min(total - written, (size_t)t6->chunk_size);

		memcpy(t6->chunk_buf, data + written, chunk);
		t6_select(t6, addr, total, chunk, written);
		ret = t6_bulk_msg(t6, t6->sel_buf, 32);
		if (ret)
			return ret;
		ret = t6_bulk_msg(t6, t6->chunk_buf, chunk);
		if (ret)
			return ret;
		written += chunk;
	}
	return 0;
}
