// SPDX-License-Identifier: GPL-2.0
/*
 * t6_drm - DRM/KMS layer for the MCT Trigger 6 (T6-688SL) USB display adapter.
 *
 * One simple display pipe per HDMI output: connector + CRTC + primary plane.
 * The primary plane takes XRGB8888 dumb buffers, converts them to NV12 and
 * bulk-writes the planes into the adapter's framebuffers.
 */

#include <linux/bitmap.h>
#include <linux/iosys-map.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
#include <asm/unaligned.h>
#else
#include <linux/unaligned.h>
#endif
#include <linux/vmalloc.h>

#ifdef CONFIG_X86_64
#include <asm/fpu/api.h>
#include <asm/simd.h>
#endif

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

struct t6_rect {
	int x0, y0, x1, y1;
};

struct t6_pipe {
	struct drm_simple_display_pipe pipe;
	int output;
	u32 logged_damage;

	/*
	 * The commit path converts damaged rectangles into frame (the complete
	 * latest NV12 frame).  send_work snapshots it, compares the snapshot
	 * against the mirror of the hidden VRAM slot, sends only the rows that
	 * differ and flips to that slot.  The scanned slot is never written, and
	 * the slot on screen is known from the flips we sent.
	 */
	u32 buf_w, buf_h, pitch;
	u8 *frame_luma;
	u8 *frame_chroma;
	u8 *snap_luma;
	u8 *snap_chroma;

	/* Per-slot row dirty maps: rows that differ from the latest frame. */
	unsigned long *dirty_luma[T6_BUFFERS];
	unsigned long *dirty_chroma[T6_BUFFERS];
	unsigned long *send_luma;
	unsigned long *send_chroma;
	int luma_rows, chroma_rows;
	bool slot_valid[T6_BUFFERS];
	bool frame_valid;
	bool pending;
	struct mutex lock;
	struct work_struct send_work;

	int scan_slot;		/* slot currently scanned out */
	bool use_flips;		/* hidden-slot writes + flips (slot_flips=1) */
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

static int slot_flips;
module_param(slot_flips, int, 0644);
MODULE_PARM_DESC(slot_flips, "write into a hidden VRAM slot and flip per frame (default 0: write the scanned slot in place)");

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

static int t6_gem_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
#ifdef T6_GEM_VMAP_UNLOCKED
	return drm_gem_vmap_unlocked(obj, map);
#else
	return drm_gem_vmap(obj, map);
#endif
}

static void t6_gem_vunmap(struct drm_gem_object *obj, struct iosys_map *map)
{
#ifdef T6_GEM_VMAP_UNLOCKED
	drm_gem_vunmap_unlocked(obj, map);
#else
	drm_gem_vunmap(obj, map);
#endif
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

	if (d->t6->disconnected)
		return connector_status_disconnected;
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

	if (!d->t6->disconnected) {
		for (i = 0; i < 2; i++) {
			ret = t6_ctrl_in(d->t6, 0x80, i * 128, c->output,
					 edid + len, 128);
			if (ret)
				break;
			len += 128;
		}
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

static void t6_convert_scalar(const u8 *src, u32 pitch, u32 w, u32 h,
			      int x0, int y0, int x1, int y1,
			      u8 *luma, u8 *chroma, u32 dst_pitch)
{
	int x, y;

	for (y = y0; y < y1; y++) {
		const u32 *row = (const u32 *)(src + (size_t)y * pitch);
		u8 *lrow = luma + (size_t)y * dst_pitch;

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
		u8 *crow = chroma + (size_t)(y / 2) * dst_pitch;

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

#ifdef CONFIG_X86_64
/*
 * Minimal SSE2 intrinsic wrappers.  The kernel builds with -nostdinc, so the
 * compiler's <emmintrin.h> is not available; these are the same definitions,
 * written against GCC vector extensions and __builtin_ia32_*.
 */
typedef long long __v2di __attribute__((vector_size(16)));
typedef int __v4si __attribute__((vector_size(16)));
typedef short __v8hi __attribute__((vector_size(16)));
typedef unsigned short __v8hu __attribute__((vector_size(16)));
typedef char __v16qi __attribute__((vector_size(16)));
typedef long long __m128i __attribute__((vector_size(16), may_alias));
typedef long long __m128i_u __attribute__((vector_size(16), may_alias,
					   aligned(1)));
typedef long long __ldi __attribute__((may_alias, aligned(1)));

#define T6_SSE2 __attribute__((always_inline, target("sse2"))) static inline

T6_SSE2 __m128i _mm_set1_epi16(short a)
{
	return (__m128i)(__v8hi){a, a, a, a, a, a, a, a};
}
T6_SSE2 __m128i _mm_set1_epi32(int a)
{
	return (__m128i)(__v4si){a, a, a, a};
}
T6_SSE2 __m128i _mm_setzero_si128(void)
{
	return (__m128i)(__v4si){0, 0, 0, 0};
}
T6_SSE2 __m128i _mm_loadu_si128(const void *p)
{
	return *(const __m128i_u *)p;
}
T6_SSE2 void _mm_storeu_si128(void *p, __m128i v)
{
	*(__m128i_u *)p = v;
}
T6_SSE2 void _mm_storel_epi64(void *p, __m128i v)
{
	*(__ldi *)p = ((__v2di)v)[0];
}
T6_SSE2 __m128i _mm_add_epi16(__m128i a, __m128i b)
{
	return (__m128i)((__v8hi)a + (__v8hi)b);
}
T6_SSE2 __m128i _mm_add_epi32(__m128i a, __m128i b)
{
	return (__m128i)((__v4si)a + (__v4si)b);
}
T6_SSE2 __m128i _mm_and_si128(__m128i a, __m128i b)
{
	return (__m128i)((__v4si)a & (__v4si)b);
}
T6_SSE2 __m128i _mm_mullo_epi16(__m128i a, __m128i b)
{
	return (__m128i)((__v8hu)a * (__v8hu)b);
}
T6_SSE2 __m128i _mm_srli_epi32(__m128i a, int n)
{
	return (__m128i)__builtin_ia32_psrldi128((__v4si)a, n);
}
T6_SSE2 __m128i _mm_srli_epi16(__m128i a, int n)
{
	return (__m128i)__builtin_ia32_psrlwi128((__v8hi)a, n);
}
T6_SSE2 __m128i _mm_srai_epi16(__m128i a, int n)
{
	return (__m128i)__builtin_ia32_psrawi128((__v8hi)a, n);
}
T6_SSE2 __m128i _mm_packs_epi32(__m128i a, __m128i b)
{
	return (__m128i)__builtin_ia32_packssdw128((__v4si)a, (__v4si)b);
}
T6_SSE2 __m128i _mm_packus_epi16(__m128i a, __m128i b)
{
	return (__m128i)__builtin_ia32_packuswb128((__v8hi)a, (__v8hi)b);
}
T6_SSE2 __m128i _mm_madd_epi16(__m128i a, __m128i b)
{
	return (__m128i)__builtin_ia32_pmaddwd128((__v8hi)a, (__v8hi)b);
}
T6_SSE2 __m128i _mm_unpacklo_epi8(__m128i a, __m128i b)
{
	return (__m128i)__builtin_ia32_punpcklbw128((__v16qi)a, (__v16qi)b);
}

/*
 * SSE2 version of the conversion, 8 luma pixels / 16 chroma pixels per pass.
 * Only called inside kernel_fpu_begin()/end() from process context.
 */
__attribute__((target("sse2")))
static void t6_convert_sse2(const u8 *src, u32 pitch, u32 w, u32 h,
			    int x0, int y0, int x1, int y1,
			    u8 *luma, u8 *chroma, u32 dst_pitch)
{
	const __m128i mask = _mm_set1_epi32(0xff);
	const __m128i zero = _mm_setzero_si128();
	const __m128i c16 = _mm_set1_epi16(16);
	const __m128i c128 = _mm_set1_epi16(128);
	const __m128i k66 = _mm_set1_epi16(66);
	const __m128i k129 = _mm_set1_epi16(129);
	const __m128i k25 = _mm_set1_epi16(25);
	const __m128i ku1 = _mm_set1_epi16(-38);
	const __m128i ku2 = _mm_set1_epi16(-74);
	const __m128i ku3 = _mm_set1_epi16(112);
	const __m128i kv1 = _mm_set1_epi16(112);
	const __m128i kv2 = _mm_set1_epi16(-94);
	const __m128i kv3 = _mm_set1_epi16(-18);
	const __m128i ones = _mm_set1_epi16(1);
	int x, y, cx0;

	for (y = y0; y < y1; y++) {
		const u32 *row = (const u32 *)(src + (size_t)y * pitch);
		u8 *out = luma + (size_t)y * dst_pitch;

		for (x = x0; x + 8 <= x1; x += 8) {
			__m128i p0 = _mm_loadu_si128((const __m128i *)(row + x));
			__m128i p1 = _mm_loadu_si128((const __m128i *)(row + x + 4));
			__m128i r0 = _mm_and_si128(_mm_srli_epi32(p0, 16), mask);
			__m128i g0 = _mm_and_si128(_mm_srli_epi32(p0, 8), mask);
			__m128i b0 = _mm_and_si128(p0, mask);
			__m128i r1 = _mm_and_si128(_mm_srli_epi32(p1, 16), mask);
			__m128i g1 = _mm_and_si128(_mm_srli_epi32(p1, 8), mask);
			__m128i b1 = _mm_and_si128(p1, mask);
			__m128i r = _mm_packs_epi32(r0, r1);
			__m128i g = _mm_packs_epi32(g0, g1);
			__m128i b = _mm_packs_epi32(b0, b1);
			__m128i yy = _mm_add_epi16(
				_mm_add_epi16(_mm_mullo_epi16(r, k66),
					      _mm_mullo_epi16(g, k129)),
				_mm_add_epi16(_mm_mullo_epi16(b, k25), c128));

			yy = _mm_add_epi16(_mm_srli_epi16(yy, 8), c16);
			yy = _mm_packus_epi16(yy, yy);
			_mm_storel_epi64((__m128i *)(out + x), yy);
		}
		for (; x < x1; x++) {
			u32 px = row[x];
			int r = (px >> 16) & 0xff, g = (px >> 8) & 0xff;
			int b = px & 0xff;

			out[x] = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
		}
	}

	cx0 = x0 & ~1;
	for (y = y0 & ~1; y < y1; y += 2) {
		const u32 *row0 = (const u32 *)(src + (size_t)y * pitch);
		const u32 *row1 = (const u32 *)(src +
				(size_t)(y + 1 < h ? y + 1 : y) * pitch);
		u8 *crow = chroma + (size_t)(y / 2) * dst_pitch;

		for (x = cx0; x + 16 <= x1; x += 16) {
			__m128i rs[2], gs[2], bs[2];
			int k;

			for (k = 0; k < 2; k++) {
				int xa = x + k * 8;
				__m128i a0 = _mm_loadu_si128((const __m128i *)(row0 + xa));
				__m128i a1 = _mm_loadu_si128((const __m128i *)(row0 + xa + 4));
				__m128i b0 = _mm_loadu_si128((const __m128i *)(row1 + xa));
				__m128i b1 = _mm_loadu_si128((const __m128i *)(row1 + xa + 4));
				__m128i ra = _mm_add_epi32(
					_mm_and_si128(_mm_srli_epi32(a0, 16), mask),
					_mm_and_si128(_mm_srli_epi32(b0, 16), mask));
				__m128i rb = _mm_add_epi32(
					_mm_and_si128(_mm_srli_epi32(a1, 16), mask),
					_mm_and_si128(_mm_srli_epi32(b1, 16), mask));
				__m128i ga = _mm_add_epi32(
					_mm_and_si128(_mm_srli_epi32(a0, 8), mask),
					_mm_and_si128(_mm_srli_epi32(b0, 8), mask));
				__m128i gb = _mm_add_epi32(
					_mm_and_si128(_mm_srli_epi32(a1, 8), mask),
					_mm_and_si128(_mm_srli_epi32(b1, 8), mask));
				__m128i ba = _mm_add_epi32(_mm_and_si128(a0, mask),
							   _mm_and_si128(b0, mask));
				__m128i bb = _mm_add_epi32(_mm_and_si128(a1, mask),
							   _mm_and_si128(b1, mask));
				__m128i r16 = _mm_packs_epi32(ra, rb);
				__m128i g16 = _mm_packs_epi32(ga, gb);
				__m128i b16 = _mm_packs_epi32(ba, bb);

				rs[k] = _mm_srli_epi32(_mm_madd_epi16(r16, ones), 2);
				gs[k] = _mm_srli_epi32(_mm_madd_epi16(g16, ones), 2);
				bs[k] = _mm_srli_epi32(_mm_madd_epi16(b16, ones), 2);
			}
			{
				__m128i r = _mm_packs_epi32(rs[0], rs[1]);
				__m128i g = _mm_packs_epi32(gs[0], gs[1]);
				__m128i b = _mm_packs_epi32(bs[0], bs[1]);
				__m128i u = _mm_add_epi16(
					_mm_add_epi16(_mm_mullo_epi16(r, ku1),
						      _mm_mullo_epi16(g, ku2)),
					_mm_add_epi16(_mm_mullo_epi16(b, ku3), c128));
				__m128i v = _mm_add_epi16(
					_mm_add_epi16(_mm_mullo_epi16(r, kv1),
						      _mm_mullo_epi16(g, kv2)),
					_mm_add_epi16(_mm_mullo_epi16(b, kv3), c128));

				u = _mm_packus_epi16(
					_mm_add_epi16(_mm_srai_epi16(u, 8), c128), zero);
				v = _mm_packus_epi16(
					_mm_add_epi16(_mm_srai_epi16(v, 8), c128), zero);
				_mm_storeu_si128((__m128i *)(crow + x),
						 _mm_unpacklo_epi8(u, v));
			}
		}
		for (; x < x1; x += 2) {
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
#endif

static void t6_convert_region(const u8 *src, u32 pitch, u32 w, u32 h,
			      int x0, int y0, int x1, int y1,
			      u8 *luma, u8 *chroma, u32 dst_pitch)
{
#ifdef CONFIG_X86_64
	if (may_use_simd()) {
		kernel_fpu_begin();
		t6_convert_sse2(src, pitch, w, h, x0, y0, x1, y1, luma, chroma,
				dst_pitch);
		kernel_fpu_end();
		return;
	}
#endif
	t6_convert_scalar(src, pitch, w, h, x0, y0, x1, y1, luma, chroma,
			  dst_pitch);
}

static void t6_mark_dirty(struct t6_pipe *p, int y0, int y1)
{
	int y, cy, i;
	int ly0 = clamp(y0, 0, p->luma_rows);
	int ly1 = clamp(y1, 0, p->luma_rows);
	int cy0 = clamp(y0 / 2, 0, p->chroma_rows);
	int cy1 = clamp((y1 + 1) / 2, 0, p->chroma_rows);

	for (y = ly0; y < ly1; y++)
		for (i = 0; i < T6_BUFFERS; i++)
			if (p->dirty_luma[i])
				set_bit(y, p->dirty_luma[i]);
	for (cy = cy0; cy < cy1; cy++)
		for (i = 0; i < T6_BUFFERS; i++)
			if (p->dirty_chroma[i])
				set_bit(cy, p->dirty_chroma[i]);
}

/* Send the rows marked in @bits from @src to @base, coalescing runs. */
static int t6_send_bitmap(struct t6_device *t6, u32 base, u32 pitch,
			  int rows, const u8 *src, const unsigned long *bits)
{
	int y = 0, ret;

	while (y < rows) {
		int run;

		if (!test_bit(y, bits)) {
			y++;
			continue;
		}
		run = y;
		while (y < rows && test_bit(y, bits))
			y++;
		ret = t6_bulk_write(t6, base + (size_t)run * pitch,
				    src + (size_t)run * pitch,
				    (size_t)(y - run) * pitch);
		if (ret)
			return ret;
	}
	return 0;
}

static void t6_pipe_free_buffers(struct t6_pipe *p)
{
	int i;

	vfree(p->frame_luma);
	vfree(p->frame_chroma);
	vfree(p->snap_luma);
	vfree(p->snap_chroma);
	p->frame_luma = NULL;
	p->frame_chroma = NULL;
	p->snap_luma = NULL;
	p->snap_chroma = NULL;
	vfree(p->send_luma);
	vfree(p->send_chroma);
	p->send_luma = NULL;
	p->send_chroma = NULL;
	for (i = 0; i < T6_BUFFERS; i++) {
		vfree(p->dirty_luma[i]);
		vfree(p->dirty_chroma[i]);
		p->dirty_luma[i] = NULL;
		p->dirty_chroma[i] = NULL;
		p->slot_valid[i] = false;
	}
	p->buf_w = 0;
	p->buf_h = 0;
	p->pitch = 0;
	p->luma_rows = 0;
	p->chroma_rows = 0;
	p->frame_valid = false;
	p->pending = false;
}

/* (Re)allocate persistent frame buffers and dirty maps for a size. */
static int t6_pipe_alloc_buffers(struct t6_pipe *p, u32 w, u32 h)
{
	u32 pitch = t6_align16(w);
	int crows = (h + 1) / 2;
	size_t luma_len = (size_t)pitch * h;
	size_t chroma_len = (size_t)pitch * crows;
	int i;

	if (p->buf_w == w && p->buf_h == h && p->frame_luma && p->snap_luma)
		return 0;

	cancel_work_sync(&p->send_work);
	mutex_lock(&p->lock);
	t6_pipe_free_buffers(p);
	p->frame_luma = vzalloc(luma_len);
	p->frame_chroma = vzalloc(chroma_len);
	p->snap_luma = vzalloc(luma_len);
	p->snap_chroma = vzalloc(chroma_len);
	p->send_luma = bitmap_zalloc(h, GFP_KERNEL);
	p->send_chroma = bitmap_zalloc(crows, GFP_KERNEL);
	for (i = 0; i < T6_BUFFERS; i++) {
		p->dirty_luma[i] = bitmap_zalloc(h, GFP_KERNEL);
		p->dirty_chroma[i] = bitmap_zalloc(crows, GFP_KERNEL);
	}
	if (p->frame_luma && p->frame_chroma && p->snap_luma &&
	    p->snap_chroma && p->send_luma && p->send_chroma) {
		for (i = 0; i < T6_BUFFERS; i++)
			if (!p->dirty_luma[i] || !p->dirty_chroma[i])
				goto fail;
		p->buf_w = w;
		p->buf_h = h;
		p->pitch = pitch;
		p->luma_rows = h;
		p->chroma_rows = crows;
		mutex_unlock(&p->lock);
		return 0;
	}
fail:
	t6_pipe_free_buffers(p);
	mutex_unlock(&p->lock);
	return -ENOMEM;
}

/*
 * Send the rows that changed since the target slot was last written, then
 * (when slot_flips is on) flip to it.  Commits only convert their damage into
 * the complete frame and mark the touched rows; the worker copies just those
 * rows into the snapshot, so small updates stay cheap.
 */
static void t6_send_work(struct work_struct *work)
{
	struct t6_pipe *p = container_of(work, struct t6_pipe, send_work);
	struct t6_drm *d = to_t6_drm(p->pipe.crtc.dev);
	struct t6_device *t6 = d->t6;

	for (;;) {
		u32 w, h, pitch, luma, chroma, cpitch;
		int target, ret = 0, y;
		bool force;

		mutex_lock(&p->lock);
		if (!p->pending || !p->frame_valid) {
			mutex_unlock(&p->lock);
			break;
		}
		p->pending = false;
		w = p->buf_w;
		h = p->buf_h;
		pitch = p->pitch;
		target = p->use_flips ?
			 (p->scan_slot + 1) % T6_BUFFERS : p->scan_slot;
		force = !p->slot_valid[target];
		bitmap_zero(p->send_luma, p->luma_rows);
		bitmap_zero(p->send_chroma, p->chroma_rows);
		if (force) {
			bitmap_fill(p->send_luma, p->luma_rows);
			bitmap_fill(p->send_chroma, p->chroma_rows);
			memcpy(p->snap_luma, p->frame_luma, (size_t)pitch * h);
			memcpy(p->snap_chroma, p->frame_chroma,
			       (size_t)pitch * p->chroma_rows);
		} else {
			bitmap_copy(p->send_luma, p->dirty_luma[target],
				    p->luma_rows);
			bitmap_copy(p->send_chroma, p->dirty_chroma[target],
				    p->chroma_rows);
			for_each_set_bit(y, p->send_luma, p->luma_rows)
				memcpy(p->snap_luma + (size_t)y * pitch,
				       p->frame_luma + (size_t)y * pitch,
				       pitch);
			for_each_set_bit(y, p->send_chroma, p->chroma_rows)
				memcpy(p->snap_chroma + (size_t)y * pitch,
				       p->frame_chroma + (size_t)y * pitch,
				       pitch);
		}
		bitmap_zero(p->dirty_luma[target], p->luma_rows);
		bitmap_zero(p->dirty_chroma[target], p->chroma_rows);
		mutex_unlock(&p->lock);

		mutex_lock(&t6->lock);
		if (t6->disconnected) {
			mutex_unlock(&t6->lock);
			break;
		}
		t6_fb_pair(t6, p->output, w, h, target, &luma, &chroma,
			   &cpitch);
		ret = t6_send_bitmap(t6, luma, pitch, h, p->snap_luma,
				     p->send_luma);
		if (!ret)
			ret = t6_send_bitmap(t6, chroma, pitch, p->chroma_rows,
					     p->snap_chroma, p->send_chroma);
		if (!ret) {
			p->slot_valid[target] = true;
			if (p->use_flips) {
				ret = t6_flip(t6, p->output, target, w, h);
				if (!ret)
					p->scan_slot = target;
				else
					p->slot_valid[target] = false;
			}
		}
		mutex_unlock(&t6->lock);

		if (ret) {
			mutex_lock(&p->lock);
			bitmap_or(p->dirty_luma[target], p->dirty_luma[target],
				  p->send_luma, p->luma_rows);
			bitmap_or(p->dirty_chroma[target],
				  p->dirty_chroma[target], p->send_chroma,
				  p->chroma_rows);
			mutex_unlock(&p->lock);
			dev_warn_ratelimited(p->pipe.crtc.dev->dev,
					     "update output %d failed: %d\n",
					     p->output, ret);
			if (t6->disconnected)
				break;
		}
	}
}

static void t6_pipe_update(struct drm_simple_display_pipe *pipe,
			   struct drm_plane_state *old_state)
{
	struct t6_pipe *p = pipe_to_t6(pipe);
	struct t6_drm *d = to_t6_drm(pipe->crtc.dev);
	struct drm_plane_state *state = pipe->plane.state;
	struct drm_framebuffer *fb = state->fb;
	struct drm_atomic_helper_damage_iter iter;
	struct drm_rect rect;
	struct iosys_map map;
	int x0, y0, x1, y1, ret = 0;
	u32 w, h;

	if (!fb || !state->crtc)
		return;
	if (d->t6->disconnected)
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

	ret = t6_pipe_alloc_buffers(p, w, h);
	if (ret) {
		dev_warn_ratelimited(pipe->crtc.dev->dev,
				     "no buffers for output %d\n", p->output);
		return;
	}

	ret = t6_gem_vmap(fb->obj[0], &map);
	if (ret) {
		dev_warn_ratelimited(pipe->crtc.dev->dev,
				     "update output %d vmap failed: %d\n",
				     p->output, ret);
		return;
	}

	/*
	 * Apply this commit's damage to the complete frame buffer and mark
	 * the touched rows in every slot's dirty map; the worker sends them.
	 * When the frame is not valid yet, convert the whole frame once.
	 */
	mutex_lock(&p->lock);
	if (!p->frame_valid) {
		x0 = y0 = 0;
		x1 = w;
		y1 = h;
	}
	t6_convert_region(map.vaddr, fb->pitches[0], w, h,
			  x0, y0, x1, y1, p->frame_luma, p->frame_chroma,
			  p->pitch);
	t6_mark_dirty(p, y0, y1);
	p->frame_valid = true;
	p->pending = true;
	mutex_unlock(&p->lock);

	schedule_work(&p->send_work);

	t6_gem_vunmap(fb->obj[0], &map);
}

static void t6_pipe_enable(struct drm_simple_display_pipe *pipe,
			  struct drm_crtc_state *crtc_state,
			  struct drm_plane_state *plane_state)
{
	struct t6_pipe *p = pipe_to_t6(pipe);
	struct t6_drm *d = to_t6_drm(pipe->crtc.dev);
	struct t6_device *t6 = d->t6;
	u32 w = crtc_state->mode.hdisplay;
	u32 h = crtc_state->mode.vdisplay;
	u32 pitch = t6_align16(w);
	u32 luma, chroma;
	u8 raw[32];
	int ret, i;

	cancel_work_sync(&p->send_work);
	mutex_lock(&p->lock);
	p->frame_valid = false;
	p->pending = false;
	for (i = 0; i < T6_BUFFERS; i++) {
		p->slot_valid[i] = false;
		if (p->dirty_luma[i])
			bitmap_zero(p->dirty_luma[i], p->luma_rows);
		if (p->dirty_chroma[i])
			bitmap_zero(p->dirty_chroma[i], p->chroma_rows);
	}
	mutex_unlock(&p->lock);

	mutex_lock(&t6->lock);
	if (t6->disconnected) {
		ret = -ENODEV;
		goto out;
	}
	dev_info(pipe->crtc.dev->dev, "enable output %d mode %ux%u@%u\n",
		 p->output, w, h, drm_mode_vrefresh(&crtc_state->mode));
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
	/*
	 * Blank slot 0 and latch scanout with a data-less flip command.  Unlike
	 * the old JPEG latch this works at any mode size.  If the flip fails,
	 * fall back to the JPEG latch (1080p) and in-place writes.
	 */
	t6_fb_pair(t6, p->output, w, h, 0, &luma, &chroma, NULL);
	ret = t6_bulk_fill(t6, luma, (size_t)pitch * h, 0x10, 0x10);
	if (ret)
		goto out;
	ret = t6_bulk_fill(t6, chroma, (size_t)pitch * ((h + 1) / 2),
			   0x80, 0x80);
	if (ret)
		goto out;
	ret = t6_flip(t6, p->output, 0, w, h);
	if (ret) {
		int flip_ret = ret;

		dev_warn(pipe->crtc.dev->dev,
			 "flip latch failed on output %d: %d, using JPEG latch\n",
			 p->output, flip_ret);
		if (w == 1920 && h == 1080) {
			ret = t6_latch(t6, p->output, w, h);
		} else {
			dev_warn_once(pipe->crtc.dev->dev,
				      "latch frame is 1080p only for now\n");
			ret = 0;
		}
		p->use_flips = false;
	} else {
		p->use_flips = slot_flips != 0;
	}
	p->scan_slot = 0;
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

	cancel_work_sync(&p->send_work);
	mutex_lock(&p->lock);
	p->pending = false;
	p->frame_valid = false;
	mutex_unlock(&p->lock);
	if (t6->disconnected)
		return;
	mutex_lock(&t6->lock);
	if (!t6->disconnected)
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
		/*
		 * Byte 0 bit 0x04 marks a video event; byte 19 flags say what:
		 * 0x04 = frame displayed (fence ID at offset 12), 0x01/0x02 =
		 * monitor connection changed.  Type 0x20 is the state event
		 * seen around startup/hotplug.  The flip-done fence lets the
		 * driver account for the scanout without a readback register.
		 */
		if (urb->actual_length > 19 && (d->int_buf[0] & 0x04)) {
			u8 flags = d->int_buf[19];

			if (flags & 0x04)
				WRITE_ONCE(d->t6->flip_done_fence,
					   get_unaligned_le32(d->int_buf + 12));
			if (flags & 0x03)
				schedule_work(&d->hotplug_work);
		} else if (type == 0x20) {
			schedule_work(&d->hotplug_work);
		}
	}
	if (urb->status != -ENOENT && urb->status != -ESHUTDOWN)
		usb_submit_urb(urb, GFP_ATOMIC);
}

/* --------------------------------------------------------------- driver */

DEFINE_DRM_GEM_FOPS(t6_drm_fops);

static void t6_drm_release(struct drm_device *dev)
{
	struct t6_drm *d = to_t6_drm(dev);
	int i;

	for (i = 0; i < T6_OUTPUTS; i++) {
		struct t6_pipe *p = &d->pipes[i];

		cancel_work_sync(&p->send_work);
		mutex_lock(&p->lock);
		t6_pipe_free_buffers(p);
		mutex_unlock(&p->lock);
		mutex_destroy(&p->lock);
	}
	t6_put(d->t6);
}

static const struct drm_driver t6_drm_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.name = "t6",
	.desc = "MCT Trigger 6 USB display adapter",
	.major = 1,
	.minor = 0,
	.fops = &t6_drm_fops,
	DRM_GEM_SHMEM_DRIVER_OPS,
	.release = t6_drm_release,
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

	/*
	 * Not devm_drm_dev_alloc: an open DRM client can keep the card alive
	 * after the USB interface is gone, so the DRM device must own its
	 * own lifetime and be released by the last drm_dev_put().
	 *
	 * Kernels before __drm_dev_alloc (6.8/6.12 era) only have
	 * __devm_drm_dev_alloc(); its devres action drops the initial
	 * reference at unbind, so take an extra reference to balance the
	 * explicit drm_dev_put() in t6_drm_fini().  The final release (and
	 * freeing of the container) still waits for open DRM clients.
	 */
#ifdef T6_HAVE_DRM_DEV_ALLOC
	d = __drm_dev_alloc(parent, &t6_drm_driver, sizeof(*d),
			    offsetof(struct t6_drm, drm));
#else
	d = __devm_drm_dev_alloc(parent, &t6_drm_driver, sizeof(*d),
				 offsetof(struct t6_drm, drm));
	if (!IS_ERR(d))
		drm_dev_get(&d->drm);
#endif
	if (IS_ERR(d))
		return PTR_ERR(d);
	t6_get(t6);
	d->t6 = t6;

	/* Every pipe's work/lock must be valid before any failure unwinds. */
	for (i = 0; i < T6_OUTPUTS; i++) {
		struct t6_pipe *p = &d->pipes[i];

		mutex_init(&p->lock);
		INIT_WORK(&p->send_work, t6_send_work);
		p->scan_slot = 0;
		p->use_flips = false;
	}

	ret = drmm_mode_config_init(&d->drm);
	if (ret)
		goto err_put;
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
			goto err_put;
		drm_connector_helper_add(&c->conn, &t6_conn_helper);
		ret = drm_simple_display_pipe_init(&d->drm, &p->pipe,
						  &t6_pipe_funcs, formats,
						  ARRAY_SIZE(formats), NULL,
						  &c->conn);
		if (ret)
			goto err_put;
		drm_plane_enable_fb_damage_clips(&p->pipe.plane);
	}

	drm_mode_config_reset(&d->drm);
	ret = drm_dev_register(&d->drm, 0);
	if (ret)
		goto err_put;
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

err_put:
	drm_dev_put(&d->drm);
	return ret;
}

void t6_drm_fini(struct t6_device *t6)
{
	struct t6_drm *d;
	int i;

	if (!t6->drm)
		return;
	d = to_t6_drm(t6->drm);
	if (d->int_urb) {
		usb_kill_urb(d->int_urb);
		usb_free_urb(d->int_urb);
		d->int_urb = NULL;
	}
	cancel_work_sync(&d->hotplug_work);
	for (i = 0; i < T6_OUTPUTS; i++)
		cancel_work_sync(&d->pipes[i].send_work);
	drm_kms_helper_poll_fini(&d->drm);
	drm_dev_unplug(&d->drm);
	drm_dev_put(&d->drm);
	t6->drm = NULL;
}
