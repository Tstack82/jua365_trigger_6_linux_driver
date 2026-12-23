# JUA365 / MCT Trigger 6 Linux driver

An out-of-tree Linux DRM/KMS driver for the **j5create JUA365** USB-to-dual-HDMI
adapter (MCT **T6-688SL**, USB `0711:5601`), plus the userspace tools used to
reverse-engineer it.

The adapter has no Linux driver from the vendor. This project gives it a real
display: both HDMI outputs show the desktop, hotplug works, and the driver talks
to the hardware with raw NV12 plane writes (no JPEG encoder needed in the
kernel).

Built on the protocol work in
[cyrozap/mct-usb-display-adapter-re](https://github.com/cyrozap/mct-usb-display-adapter-re).
Our findings are posted there as
[issue #12](https://github.com/cyrozap/mct-usb-display-adapter-re/issues/12).

## Status

Working, experimental. Verified on Arch/EndeavourOS with KDE Plasma (Wayland)
on kernel `6.18.70-1-lts`:

- Dual HDMI outputs at 1920x1080, KDE drives both monitors through the driver
- Hotplug via the adapter's interrupt endpoint
- Raw pixel writes straight to the framebuffer planes
- Dirty-row updates (only changed rows are sent over USB)

Known limitations:

- Framebuffer addresses are hardcoded from a Windows capture
- The latch frame is 1080p-only
- Some vendor control reads (`0xcc`, `0x89`) stall from kernel context
- Throughput is USB-bound; large updates are slow

## Layout

| Path | What |
|---|---|
| `kdriver/` | Kernel module `t6.ko`: USB driver, DRM/KMS layer, protocol core |
| `t6poc/` | Userspace proof-of-concept, probes and the capture verification harness |

The project tracker and status notes are kept privately by the maintainer and
are not part of this repository.

## Requirements

- Linux kernel headers matching the running kernel
  (`linux-lts-headers` on Arch)
- `gcc`, `make`
- For the userspace tools: Python 3 with `pyusb` and `Pillow`

## Build

```bash
cd kdriver
make
```

kbuild cannot handle a path containing spaces, so the Makefile copies the
sources to `/tmp/t6_usb_build` and builds there, then copies `t6.ko` back.

## Load

The module is safe to load by default: it binds the adapter but does nothing
until asked.

```bash
sudo make load          # USB driver only; sysfs paint trigger
sudo make load-fast2    # DRM desktop, one framebuffer write per output
sudo make load-drm      # DRM desktop, all three framebuffers
```

To let a normal user talk to the adapter, install this udev rule as
`/etc/udev/rules.d/99-mct-trigger6.rules`:

```
SUBSYSTEM=="usb", ATTR{idVendor}=="0711", ATTR{idProduct}=="5601", MODE="0666", TAG+="uaccess"
```

then `sudo udevadm control --reload-rules && sudo udevadm trigger` and replug.

The DRM outputs appear as `HDMI-A-2` and `HDMI-A-3`. Output 0 was the
right-hand monitor and output 1 the left-hand one on the test machine; do not
assume the index matches the connector label.

## Sysfs controls

With the module loaded (`/sys/bus/usb/drivers/t6_usb/<intf>/`):

```bash
echo "255 0 0" | sudo tee paint    # solid colour, R G B
echo 0 | sudo tee gamma           # zero a gamma channel: 0, 1, 2; -1 restores
```

Runtime tuning under `/sys/module/t6/parameters/`:

```bash
fb_mask          # framebuffer bitmask for output 0 (default 7 = all)
fb_mask_out1     # same for output 1
```

## Userspace proof-of-concept

```bash
cd t6poc
make setup
make dry-run
.venv/bin/python t6poc.py info
.venv/bin/python t6poc.py show -o 0
.venv/bin/python t6poc.py show -o 1
```

`t6poc/README.md` covers the troubleshooting flow, the raw-pixel probe and the
capture verification harness.

## Licence

GPL-2.0. The kernel module is GPL, so this is the compatible choice for the
whole repository.

The vendor's Windows driver binaries and the j5create installer are **not**
included, both for size and because they are the vendor's copyrighted work.
