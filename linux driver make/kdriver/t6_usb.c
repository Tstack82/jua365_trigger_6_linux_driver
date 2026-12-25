// SPDX-License-Identifier: GPL-2.0
/*
 * t6_usb - USB glue for the MCT Trigger 6 (T6-688SL) display adapter,
 * j5create JUA365 (0711:5601).
 *
 * Binds the device, registers the DRM device, and keeps a sysfs paint
 * trigger for bringing up a raw colour without DRM:
 *
 *     echo "255 0 0" | sudo tee /sys/bus/usb/drivers/t6_usb/<intf>/paint
 */

#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/usb.h>

#include "t6.h"

#define DRIVER_NAME "t6_usb"

static int output = 0;			/* HDMI output index for paint */
module_param(output, int, 0444);
MODULE_PARM_DESC(output, "HDMI output index to drive (0 or 1, default 0)");

static int drm_enable;
module_param(drm_enable, int, 0444);
MODULE_PARM_DESC(drm_enable, "register the DRM/KMS device (default 0; insmod t6.ko drm_enable=1)");

static int chunk_kb = MAX_CHUNK / 1024;
module_param(chunk_kb, int, 0644);
MODULE_PARM_DESC(chunk_kb, "bulk chunk size in KiB (default 100 = 102400 bytes; protocol limit is per-transfer overhead, bigger is faster)");

static int t6_paint(struct t6_device *t6, u8 r, u8 g, u8 b)
{
	u32 width = 1920, height = 1080;
	size_t pitch = t6_align16(width);
	size_t luma_len = pitch * height;
	size_t chroma_len = pitch * height / 2;
	u8 y = (u8)((299 * r + 587 * g + 114 * b) / 1000);
	int yy = (int)y + 16 > 235 ? 235 : (int)y + 16;
	int u = -169 * (int)r - 331 * (int)g + 500 * (int)b + 128000;
	int v = 500 * (int)r - 419 * (int)g - 81 * (int)b + 128000;
	u8 uu = clamp_val(u / 1000, 16, 240);
	u8 vv = clamp_val(v / 1000, 16, 240);
	int buffer, ret;

	dev_info(&t6->udev->dev, "paint rgb(%u,%u,%u) -> YUV(%d,%u,%u)\n",
		 r, g, b, yy, uu, vv);

	ret = t6_init(t6);
	if (ret)
		return ret;

	/* Never set a mode on an enabled output - it makes both signals blink. */
	ret = t6_output_enable(t6, output, false);
	if (ret)
		return ret;
	ret = t6_set_mode_raw(t6, output, t6_mode_1080p);
	if (ret)
		return ret;
	ret = t6_output_enable(t6, output, true);
	if (ret)
		return ret;
	msleep(150);
	ret = t6_gamma_identity(t6, output);
	if (ret)
		return ret;
	msleep(50);

	for (buffer = 0; buffer < T6_BUFFERS; buffer++) {
		u32 luma, chroma;

		t6_fb_pair(t6, output, width, height, buffer, &luma, &chroma,
			   NULL);
		dev_info(&t6->udev->dev, "buffer %d: luma 0x%08x chroma 0x%08x\n",
			 buffer, luma, chroma);
		ret = t6_bulk_fill(t6, luma, luma_len, (u8)yy, (u8)yy);
		if (ret)
			return ret;
		ret = t6_bulk_fill(t6, chroma, chroma_len, uu, vv);
		if (ret)
			return ret;
	}
	return 0;
}

/* ------------------------------------------------------------------ sysfs */

static ssize_t paint_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct t6_device *t6 = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", t6->last_color);
}

static ssize_t paint_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct t6_device *t6 = dev_get_drvdata(dev);
	unsigned int r, g, b;
	int ret;

	if (sscanf(buf, "%u %u %u", &r, &g, &b) != 3 ||
	    r > 255 || g > 255 || b > 255)
		return -EINVAL;

	mutex_lock(&t6->lock);
	if (t6->disconnected)
		ret = -ENODEV;
	else
		ret = t6_paint(t6, r, g, b);
	mutex_unlock(&t6->lock);

	if (!ret)
		snprintf(t6->last_color, sizeof(t6->last_color), "%u %u %u",
			 r, g, b);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(paint);

static ssize_t gamma_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct t6_device *t6 = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", t6->gamma_ch);
}

static ssize_t gamma_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct t6_device *t6 = dev_get_drvdata(dev);
	int ch, ret;

	if (kstrtoint(buf, 0, &ch) || ch < -1 || ch > 2)
		return -EINVAL;

	mutex_lock(&t6->lock);
	if (t6->disconnected)
		ret = -ENODEV;
	else
		ret = t6_gamma_zero(t6, output, ch);
	if (!ret)
		t6->gamma_ch = ch;
	mutex_unlock(&t6->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(gamma);

static void *t6_alloc_chunk(size_t *size)
{
	void *buf;

	for (;;) {
		buf = kmalloc(*size, GFP_KERNEL);
		if (buf)
			return buf;
		if (*size <= 16 * 1024)
			return NULL;
		*size = round_down(*size / 2, 4096);
	}
}

void t6_get(struct t6_device *t6)
{
	refcount_inc(&t6->refs);
}

void t6_put(struct t6_device *t6)
{
	if (!refcount_dec_and_test(&t6->refs))
		return;
	kfree(t6->chunk_buf);
	kfree(t6->sel_buf);
	kfree(t6->ctrl_buf);
	mutex_destroy(&t6->lock);
	kfree(t6);
}

static ssize_t chunk_kb_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct t6_device *t6 = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%zu\n", t6->chunk_size / 1024);
}

static ssize_t chunk_kb_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct t6_device *t6 = dev_get_drvdata(dev);
	void *new, *old;
	size_t size;
	int kb;

	if (kstrtoint(buf, 10, &kb) || kb < 16 || kb > 2048)
		return -EINVAL;

	size = (size_t)kb * 1024;
	new = t6_alloc_chunk(&size);
	if (!new)
		return -ENOMEM;

	mutex_lock(&t6->lock);
	if (t6->disconnected) {
		mutex_unlock(&t6->lock);
		kfree(new);
		return -ENODEV;
	}
	old = t6->chunk_buf;
	t6->chunk_buf = new;
	t6->chunk_size = size;
	mutex_unlock(&t6->lock);
	kfree(old);

	dev_info(dev, "chunk size now %zu bytes\n", size);
	return count;
}
static DEVICE_ATTR_RW(chunk_kb);

static ssize_t layout_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct t6_device *t6 = dev_get_drvdata(dev);
	const char *kind = t6->vram.kind == T6_VRAM_ONE ? "one-output" :
			   t6->vram.kind == T6_VRAM_HALF ? "halves" :
			   "fixed-split";
	ssize_t len = 0;
	int o, b;

	len += sysfs_emit_at(buf, len,
			     "vram_mb %u\nadapter_outputs %u\nlayout %s\nmode_tables %s\nflip_fence %u\nflip_done_fence %u\n",
			     t6->ram_mb, t6->adapter_outputs, kind,
			     t6->mode_tables_ok ? "read" : "unreadable",
			     t6->flip_fence,
			     READ_ONCE(t6->flip_done_fence));
	for (o = 0; o < T6_OUTPUTS; o++) {
		len += sysfs_emit_at(buf, len,
				     "output%u table_widest %u slot_size_kib %u slots",
				     o, t6->table_widest[o],
				     t6->vram.slot_size[o] >> 10);
		for (b = 0; b < T6_BUFFERS; b++)
			len += sysfs_emit_at(buf, len, " 0x%x",
					     t6->vram.slot[o][b]);
		len += sysfs_emit_at(buf, len, "\n");
	}
	return len;
}
static DEVICE_ATTR_RO(layout);

static struct attribute *t6_attrs[] = {
	&dev_attr_paint.attr,
	&dev_attr_gamma.attr,
	&dev_attr_chunk_kb.attr,
	&dev_attr_layout.attr,
	NULL,
};
ATTRIBUTE_GROUPS(t6);

/* ------------------------------------------------------------------- USB */

static int t6_probe(struct usb_interface *intf,
		    const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct t6_device *t6;
	int ret;

	if (output < 0 || output > 1)
		return -EINVAL;

	/*
	 * Plain kzalloc, not devm: the DRM device can outlive the USB bind
	 * while clients still hold the card open.  The reference count keeps
	 * this struct (and its USB sibling state) alive until both are done.
	 */
	t6 = kzalloc(sizeof(*t6), GFP_KERNEL);
	if (!t6)
		return -ENOMEM;

	refcount_set(&t6->refs, 1);
	mutex_init(&t6->lock);
	t6->udev = udev;
	t6_layout_defaults(t6);
	t6->chunk_size = (size_t)clamp(chunk_kb, 16, 2048) * 1024;
	t6->chunk_buf = t6_alloc_chunk(&t6->chunk_size);
	t6->sel_buf = kmalloc(32, GFP_KERNEL);
	t6->ctrl_buf = kmalloc(CTRL_BUF_SIZE, GFP_KERNEL);
	if (!t6->chunk_buf || !t6->sel_buf || !t6->ctrl_buf) {
		dev_err(&intf->dev, "no memory for buffers\n");
		ret = -ENOMEM;
		goto err_free;
	}

	strscpy(t6->last_color, "none", sizeof(t6->last_color));
	t6->gamma_ch = -1;
	usb_set_intfdata(intf, t6);
	dev_set_drvdata(&intf->dev, t6);

	dev_info(&intf->dev, "Trigger 6 bound: %04x:%04x, chunk %zu\n",
		 id->idVendor, id->idProduct, t6->chunk_size);

	ret = 0;
	if (drm_enable)
		ret = t6_drm_init(t6, &intf->dev);
	if (ret)
		dev_warn(&intf->dev, "DRM init failed: %d (paint still works)\n",
			 ret);
	return 0;

err_free:
	t6_put(t6);
	return ret;
}

static void t6_disconnect(struct usb_interface *intf)
{
	struct t6_device *t6 = usb_get_intfdata(intf);

	usb_set_intfdata(intf, NULL);
	if (!t6)
		return;
	mutex_lock(&t6->lock);
	t6->disconnected = true;
	mutex_unlock(&t6->lock);
	t6_drm_fini(t6);
	t6_put(t6);
}

static const struct usb_device_id t6_id_table[] = {
	{ USB_DEVICE(T6_VID, T6_PID) },
	{ }
};
MODULE_DEVICE_TABLE(usb, t6_id_table);

static struct usb_driver t6_driver = {
	.name = DRIVER_NAME,
	.probe = t6_probe,
	.disconnect = t6_disconnect,
	.id_table = t6_id_table,
	.dev_groups = t6_groups,
};

module_usb_driver(t6_driver);

MODULE_AUTHOR("JUA365 Linux driver project");
MODULE_DESCRIPTION("MCT Trigger 6 (T6-688SL) USB display adapter");
MODULE_LICENSE("GPL");
