# Convenience wrapper for the out-of-tree t6 module in kdriver/.
KDIR ?= /lib/modules/$(shell uname -r)/build

.PHONY: all clean install uninstall load load-fast2 t6_modeset help

all:
	$(MAKE) -C kdriver KDIR="$(KDIR)"

clean:
	$(MAKE) -C kdriver KDIR="$(KDIR)" clean

install: all
	$(MAKE) -C kdriver install

uninstall:
	$(MAKE) -C kdriver uninstall

load: all
	$(MAKE) -C kdriver load-fast2

load-fast2: all
	$(MAKE) -C kdriver load-fast2

t6_modeset:
	$(MAKE) -C kdriver t6_modeset

help:
	@echo "make              build kdriver/t6.ko against $(KDIR)"
	@echo "sudo make install copy t6.ko to /lib/modules/$(shell uname -r)/extra/ and depmod"
	@echo "sudo make uninstall remove the installed module"
	@echo "make load         build and insmod with the recommended DRM options"
	@echo "make clean        remove build products"
	@echo "Or run ./install.sh for a one-command install (also installs modprobe/udev config)."
	@echo "DKMS/AUR packaging: see packaging/README.md"
