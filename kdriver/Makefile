obj-m := t6.o
t6-y := t6_core.o t6_usb.o t6_drm.o

KDIR ?= /lib/modules/$(shell uname -r)/build
# Older kernels (6.8/6.12 era) expose the unlocked GEM vmap helpers and
# __devm_drm_dev_alloc instead of __drm_dev_alloc; detect them from headers.
# Debian/Ubuntu keep the DRM headers in a sibling *-common tree, so look there
# as well as in the build tree itself.
KDIR_REAL := $(realpath $(KDIR))
DRM_INC_HINTS := $(KDIR_REAL)/include/drm \
	$(dir $(KDIR_REAL))linux-headers-*-common/include/drm \
	$(dir $(KDIR_REAL))linux-headers-*-generic/include/drm
GEM_H := $(firstword $(wildcard $(addsuffix /drm_gem.h,$(DRM_INC_HINTS))))
DRV_H := $(firstword $(wildcard $(addsuffix /drm_drv.h,$(DRM_INC_HINTS))))
ccflags-y += $(shell test -n "$(GEM_H)" && grep -q 'drm_gem_vmap_unlocked' "$(GEM_H)" && echo -DT6_GEM_VMAP_UNLOCKED)
ccflags-y += $(shell test -n "$(DRV_H)" && grep -q '__drm_dev_alloc' "$(DRV_H)" && echo -DT6_HAVE_DRM_DEV_ALLOC)
# kbuild cannot parse an M= path containing spaces (some local checkout paths
# have one), so build from a clean copy in /tmp.  Override BUILD_DIR/KDIR as
# needed (DKMS passes its own KDIR and BUILD_DIR).
BUILD_DIR ?= /tmp/t6_usb_build

all:
	@rm -rf $(BUILD_DIR)
	@mkdir -p $(BUILD_DIR)
	@cp *.c *.h Makefile $(BUILD_DIR)/
	$(MAKE) -C $(KDIR) M=$(BUILD_DIR) modules
	@cp $(BUILD_DIR)/t6.ko .

clean:
	@$(MAKE) -C $(KDIR) M=$(BUILD_DIR) clean 2>/dev/null || true
	rm -f t6.ko t6_modeset

t6_modeset: t6_modeset.c
	gcc -O2 -Wall -I/usr/include/libdrm -o $@ $< -ldrm

load:
	sudo insmod t6.ko

install:
	sudo install -D -m 644 t6.ko /lib/modules/$(shell uname -r)/extra/t6.ko
	sudo depmod -a

uninstall:
	sudo rm -f /lib/modules/$(shell uname -r)/extra/t6.ko
	sudo depmod -a

load-drm:
	sudo insmod t6.ko drm_enable=1

load-bars:
	sudo insmod t6.ko drm_enable=1 fixed_bars=1

load-fast:
	sudo insmod t6.ko drm_enable=1 fb_mask=1

load-fast2:
	sudo insmod t6.ko drm_enable=1 fb_mask=1 fb_mask_out1=1

FB ?= 7
FB1 ?= 7
load-mask:
	sudo insmod t6.ko drm_enable=1 fb_mask=$(FB)

load-mask2:
	sudo insmod t6.ko drm_enable=1 fb_mask=$(FB) fb_mask_out1=$(FB1)

load-one:
	sudo insmod t6.ko drm_enable=1 fixed_bars=1 num_outputs=1

unload:
	sudo rmmod t6

.PHONY: all clean load load-drm load-bars load-fast load-mask load-mask2 unload install uninstall
