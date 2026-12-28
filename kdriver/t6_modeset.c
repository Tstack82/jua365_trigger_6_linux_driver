// SPDX-License-Identifier: MIT
/*
 * t6_modeset - take DRM master and put a test image on the Trigger 6 card.
 *
 * Xwayland opens every DRM card and can end up holding master on ours, so
 * modetest's atomic ioctls get EACCES.  This helper finds the t6 card, takes
 * master (needs root), allocates a dumb buffer, fills it and sets a mode.
 *
 *     make t6_modeset
 *     sudo ./t6_modeset            # 1920x1080, colour bars
 *     sudo ./t6_modeset -c 255 0 0 # solid red
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

static int find_t6_card(void)
{
	char path[32];
	int i, fd;

	for (i = 0; i < 16; i++) {
		drmVersionPtr v;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR);
		if (fd < 0)
			continue;
		v = drmGetVersion(fd);
		if (v && !strcmp(v->name, "t6")) {
			drmFreeVersion(v);
			printf("using %s\n", path);
			return fd;
		}
		drmFreeVersion(v);
		close(fd);
	}
	return -1;
}

int main(int argc, char **argv)
{
	int fd, r, g, b, i, want_conn = -1;
	drmModeRes *res;
	drmModeConnector *conn = NULL;
	drmModeCrtc *crtc;
	uint32_t fb, handle, *map;
	uint64_t size;
	struct drm_mode_create_dumb dumb = { 0 };
	struct drm_mode_map_dumb mapreq = { 0 };
	unsigned int w, h, pitch;

	r = g = b = -1;
	if (argc >= 2)
		want_conn = atoi(argv[1]);
	if (argc == 5) {
		r = atoi(argv[2]);
		g = atoi(argv[3]);
		b = atoi(argv[4]);
	}

	fd = find_t6_card();
	if (fd < 0) {
		fprintf(stderr, "no t6 DRM card found\n");
		return 1;
	}

	if (drmSetMaster(fd))
		fprintf(stderr, "drmSetMaster: %s (continuing)\n", strerror(errno));

	res = drmModeGetResources(fd);
	if (!res) {
		fprintf(stderr, "drmModeGetResources: %s\n", strerror(errno));
		return 1;
	}

	for (i = 0; i < res->count_connectors; i++) {
		drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);

		if (want_conn >= 0 && c && c->connector_id != (uint32_t)want_conn) {
			drmModeFreeConnector(c);
			continue;
		}
		if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
			conn = c;
			break;
		}
		drmModeFreeConnector(c);
	}
	if (!conn) {
		fprintf(stderr, "no connected connector\n");
		return 1;
	}

	crtc = drmModeGetCrtc(fd, res->crtcs[0]);
	if (conn->encoder_id) {
		drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoder_id);

		if (enc) {
			drmModeFreeCrtc(crtc);
			crtc = drmModeGetCrtc(fd, enc->crtc_id);
			drmModeFreeEncoder(enc);
		}
	}
	if (!crtc) {
		fprintf(stderr, "no CRTC\n");
		return 1;
	}

	w = conn->modes[0].hdisplay;
	h = conn->modes[0].vdisplay;
	printf("connector %u mode %ux%u@%u crtc %u\n", conn->connector_id,
	       w, h, conn->modes[0].vrefresh, crtc->crtc_id);

	dumb.width = w;
	dumb.height = h;
	dumb.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb)) {
		fprintf(stderr, "CREATE_DUMB: %s\n", strerror(errno));
		return 1;
	}
	handle = dumb.handle;
	pitch = dumb.pitch;
	if (drmModeAddFB(fd, w, h, 24, 32, pitch, handle, &fb)) {
		fprintf(stderr, "AddFB: %s\n", strerror(errno));
		return 1;
	}

	mapreq.handle = handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mapreq)) {
		fprintf(stderr, "MAP_DUMB: %s\n", strerror(errno));
		return 1;
	}
	size = dumb.size;
	map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		   mapreq.offset);
	if (map == MAP_FAILED) {
		fprintf(stderr, "mmap: %s\n", strerror(errno));
		return 1;
	}

	if (r < 0) {
		/* Colour bars. */
		for (unsigned int y = 0; y < h; y++) {
			for (unsigned int x = 0; x < w; x++) {
				unsigned int bar = x * 8 / w;
				uint32_t c[] = { 0xffffff, 0xffff00, 0x00ffff,
						 0x00ff00, 0xff00ff, 0xff0000,
						 0x0000ff, 0x000000 };

				map[y * (pitch / 4) + x] = c[bar];
			}
		}
	} else {
		uint32_t px = (r << 16) | (g << 8) | b;

		for (uint64_t n = 0; n < size / 4; n++)
			map[n] = px;
	}

	if (drmModeSetCrtc(fd, crtc->crtc_id, fb, 0, 0, &conn->connector_id,
			  1, &conn->modes[0])) {
		fprintf(stderr, "SetCrtc: %s\n", strerror(errno));
		return 1;
	}
	printf("mode set. leaving it up; Ctrl+C to drop master and exit.\n");
	fflush(stdout);
	sleep(15);
	drmDropMaster(fd);
	close(fd);
	return 0;
}
