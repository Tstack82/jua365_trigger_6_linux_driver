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
#include <linux/unaligned.h>

#include "t6.h"
#include "t6_latch_jpeg.h"

/* 1920x1080@60 mode struct, exactly as the Windows driver sent it. */
const u8 t6_mode_1080p[32] = {
	0x14, 0x44, 0x02, 0x00, 0x3c, 0x00, 0x98, 0x08,
	0x80, 0x07, 0xd8, 0x07, 0x2c, 0x00, 0x65, 0x04,
	0x38, 0x04, 0x3c, 0x04, 0x05, 0x00, 0xbb, 0x02,
	0xe8, 0x03, 0x1d, 0x01, 0x01, 0x01, 0x00, 0x00,
};

/* Framebuffer bases inside video RAM, three per output, from the capture. */
static const u32 t6_fb_bases[2][3] = {
	{ 0x00000030, 0x00C55590, 0x018AAAF0 },
	{ 0x02500430, 0x029556F0, 0x02DAA9B0 },
};

u32 t6_align16(u32 n)
{
	return (n + 15) & ~15u;
}

void t6_fb_pair(int out, u32 width, u32 height, int buffer,
		u32 *luma, u32 *chroma)
{
	u32 base = t6_fb_bases[out][buffer % 3];

	*luma = base;
	*chroma = base + width * t6_align16(height);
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
		if (ret)
			dev_warn(&t6->udev->dev,
				 "init read 0x%02x failed: %d, continuing\n",
				 r->req, ret);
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
static u32 t6_staging_base(u32 width, u32 height)
{
	u32 end = 0x03000000;
	int o, b;

	for (o = 0; o < T6_OUTPUTS; o++) {
		for (b = 0; b < T6_BUFFERS; b++) {
			u32 luma, chroma, fb_end;

			t6_fb_pair(o, width, height, b, &luma, &chroma);
			fb_end = chroma + width * height / 2;
			if (fb_end > end)
				end = fb_end;
		}
	}
	return (end + 0xFFFF) & ~0xFFFFu;
}

int t6_latch(struct t6_device *t6, int out, u32 width, u32 height)
{
	u8 header[48] = { 0 };
	u32 luma, chroma;
	size_t total = sizeof(header) + t6_latch_jpeg_len;
	u8 *buf;
	int ret;

	t6_fb_pair(out, width, height, 0, &luma, &chroma);

	put_unaligned_le32(3 + out, header + 0);
	put_unaligned_le32(t6_latch_jpeg_len, header + 4);
	put_unaligned_le32(++t6->seq, header + 8);
	put_unaligned_le32(6, header + 12);
	put_unaligned_le16((u16)width, header + 16);
	put_unaligned_le16((u16)width, header + 18);
	put_unaligned_le32(luma, header + 20);
	put_unaligned_le32(chroma, header + 24);
	put_unaligned_le32(0x0D, header + 32);

	buf = kmalloc(total, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	memcpy(buf, header, sizeof(header));
	memcpy(buf + sizeof(header), t6_latch_jpeg, t6_latch_jpeg_len);
	ret = t6_bulk_write(t6, t6_staging_base(width, height), buf, total);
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
