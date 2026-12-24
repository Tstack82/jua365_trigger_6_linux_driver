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
	 * NV12 conversion buffers, double-buffered.  The commit path converts
	 * into the buffer the sender is not reading and returns immediately;
	 * send_work pushes the newest frame over USB, coalescing anything that
	 * arrived meanwhile.  This keeps KWin's commits from waiting on USB.
	 */
	u32 buf_w, buf_h;
	u8 *luma[2];
	u8 *chroma[2];
	int newest;		/* index of the latest converted frame, or -1 */
	int sending;		/* index the worker is sending, or -1 */
	struct t6_rect pending;
	bool pending_valid;
	struct mutex lock;	/* protects newest, sending, pending */
	struct work_struct send_work;

	/* last NV12 content actually written to the adapter */
	u8 *shadow_luma;
	u8 *shadow_chroma;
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
			    u8 *luma, u8 *chroma)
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
		u8 *out = luma + (size_t)y * w;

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
		u8 *crow = chroma + (size_t)(y / 2) * w;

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
			      u8 *luma, u8 *chroma)
{
#ifdef CONFIG_X86_64
	if (may_use_simd()) {
		kernel_fpu_begin();
		t6_convert_sse2(src, pitch, w, h, x0, y0, x1, y1, luma, chroma);
		kernel_fpu_end();
		return;
	}
#endif
	t6_convert_scalar(src, pitch, w, h, x0, y0, x1, y1, luma, chroma);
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

static void t6_pipe_free_buffers(struct t6_pipe *p)
{
	int i;

	for (i = 0; i < 2; i++) {
		vfree(p->luma[i]);
		vfree(p->chroma[i]);
		p->luma[i] = NULL;
		p->chroma[i] = NULL;
	}
	vfree(p->shadow_luma);
	vfree(p->shadow_chroma);
	p->shadow_luma = NULL;
	p->shadow_chroma = NULL;
	p->shadow_valid = false;
	p->buf_w = 0;
	p->buf_h = 0;
	p->newest = -1;
	p->sending = -1;
	p->pending_valid = false;
}

/* (Re)allocate the persistent buffers for a new framebuffer size. */
static int t6_pipe_alloc_buffers(struct t6_pipe *p, u32 w, u32 h)
{
	size_t luma_len = (size_t)w * t6_align16(h);
	size_t chroma_len = (size_t)w * h / 2;
	int i;

	if (p->buf_w == w && p->buf_h == h && p->luma[0] && p->luma[1])
		return 0;

	cancel_work_sync(&p->send_work);
	mutex_lock(&p->lock);
	t6_pipe_free_buffers(p);
	for (i = 0; i < 2; i++) {
		p->luma[i] = vzalloc(luma_len);
		p->chroma[i] = vzalloc(chroma_len);
	}
	p->shadow_luma = vzalloc(luma_len);
	p->shadow_chroma = vzalloc(chroma_len);
	p->buf_w = w;
	p->buf_h = h;
	p->shadow_valid = p->shadow_luma && p->shadow_chroma;
	mutex_unlock(&p->lock);

	if (p->luma[0] && p->luma[1] && p->chroma[0] && p->chroma[1] &&
	    p->shadow_valid)
		return 0;
	cancel_work_sync(&p->send_work);
	mutex_lock(&p->lock);
	t6_pipe_free_buffers(p);
	mutex_unlock(&p->lock);
	return -ENOMEM;
}

/*
 * Push the newest converted frame over the USB link.  Runs outside the atomic
 * commit; if another frame arrives while a transfer is in flight it is picked
 * up on the next pass, and the damaged region is always compared against the
 * shadow of what the adapter actually holds.
 */
static void t6_send_work(struct work_struct *work)
{
	struct t6_pipe *p = container_of(work, struct t6_pipe, send_work);
	struct t6_drm *d = to_t6_drm(p->pipe.crtc.dev);
	struct t6_device *t6 = d->t6;
	u32 w = p->buf_w, h = p->buf_h;

	for (;;) {
		struct t6_rect r;
		int idx, b, ret = 0;
		int cx0, cx1, cy0, cy1;
		bool force;

		mutex_lock(&p->lock);
		if (!p->pending_valid) {
			p->sending = -1;
			mutex_unlock(&p->lock);
			break;
		}
		idx = p->newest;
		r = p->pending;
		p->pending_valid = false;
		p->sending = idx;
		mutex_unlock(&p->lock);

		cx0 = r.x0 & ~1;
		cx1 = min((r.x1 + 1) & ~1, (int)w);
		cy0 = r.y0 / 2;
		cy1 = (r.y1 + 1) / 2;
		force = !p->shadow_valid;

		mutex_lock(&t6->lock);
		if (t6->disconnected) {
			mutex_unlock(&t6->lock);
			break;
		}
		for (b = 0; b < T6_BUFFERS; b++) {
			u32 la, ca;

			if (!((p->output ? fb_mask_out1 : fb_mask) & (1 << b)))
				continue;
			t6_fb_pair(p->output, w, h, b, &la, &ca);

			if (p->shadow_valid) {
				ret = t6_write_dirty(t6, la, w,
						     r.x0, r.y0, r.x1, r.y1,
						     p->luma[idx],
						     p->shadow_luma, force);
				if (ret)
					break;
				ret = t6_write_dirty(t6, ca, w,
						     cx0, cy0, cx1, cy1,
						     p->chroma[idx],
						     p->shadow_chroma, force);
				if (ret)
					break;
			} else {
				ret = t6_write_region(t6, la, w,
						      r.x0, r.y0, r.x1, r.y1,
						      p->luma[idx]);
				if (ret)
					break;
				ret = t6_write_region(t6, ca, w,
						      cx0, cy0, cx1, cy1,
						      p->chroma[idx]);
				if (ret)
					break;
			}
		}
		if (p->shadow_valid && !ret) {
			int y, cy;

			for (y = r.y0; y < r.y1; y++)
				memcpy(p->shadow_luma + (size_t)y * w + r.x0,
				       p->luma[idx] + (size_t)y * w + r.x0,
				       r.x1 - r.x0);
			for (cy = cy0; cy < cy1; cy++)
				memcpy(p->shadow_chroma + (size_t)cy * w + cx0,
				       p->chroma[idx] + (size_t)cy * w + cx0,
				       cx1 - cx0);
		}
		mutex_unlock(&t6->lock);

		if (ret) {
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
	bool mapped = false;
	int x0, y0, x1, y1, idx, ret = 0;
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

	ret = drm_gem_vmap(fb->obj[0], &map);
	if (ret) {
		dev_warn_ratelimited(pipe->crtc.dev->dev,
				     "update output %d vmap failed: %d\n",
				     p->output, ret);
		return;
	}
	mapped = true;

	/*
	 * Convert straight into the buffer the sender is not reading.  The lock
	 * is held across the conversion so the worker can never pick up a
	 * half-written frame.
	 */
	mutex_lock(&p->lock);
	idx = (p->sending >= 0) ? (1 - p->sending) : 0;
	if (p->newest != idx) {
		p->newest = idx;
		p->pending_valid = false;
	}
	if (!p->pending_valid) {
		p->pending.x0 = x0;
		p->pending.y0 = y0;
		p->pending.x1 = x1;
		p->pending.y1 = y1;
		p->pending_valid = true;
	} else {
		p->pending.x0 = min(p->pending.x0, x0);
		p->pending.y0 = min(p->pending.y0, y0);
		p->pending.x1 = max(p->pending.x1, x1);
		p->pending.y1 = max(p->pending.y1, y1);
	}
	t6_convert_region(map.vaddr, fb->pitches[0], w, h,
			  x0, y0, x1, y1, p->luma[idx], p->chroma[idx]);
	mutex_unlock(&p->lock);

	schedule_work(&p->send_work);

	if (mapped)
		drm_gem_vunmap(fb->obj[0], &map);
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
	if (t6->disconnected) {
		ret = -ENODEV;
		goto out;
	}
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

	cancel_work_sync(&p->send_work);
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
		/* 0x04 = status change, 0x20 = current state */
		if (type == 0x04 || type == 0x20)
			schedule_work(&d->hotplug_work);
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
	 */
	d = __drm_dev_alloc(parent, &t6_drm_driver, sizeof(*d),
			    offsetof(struct t6_drm, drm));
	if (IS_ERR(d))
		return PTR_ERR(d);
	t6_get(t6);
	d->t6 = t6;

	/* Every pipe's work/lock must be valid before any failure unwinds. */
	for (i = 0; i < T6_OUTPUTS; i++) {
		struct t6_pipe *p = &d->pipes[i];

		mutex_init(&p->lock);
		INIT_WORK(&p->send_work, t6_send_work);
		p->newest = -1;
		p->sending = -1;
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
