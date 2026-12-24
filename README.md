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
- Asynchronous presentation: the atomic commit only converts the damaged
  region and queues it; a worker sends the newest frame over USB (last frame
  wins, so frames never queue up stale)
- SSE2 XRGB8888 to NV12 conversion (scalar fallback)
- Safe to unbind, unplug or re-attach the adapter while the desktop is running

Known limitations:

- Framebuffer addresses are hardcoded from a Windows capture
- The scanout latch frame is 1080p-only
- Some vendor control reads (`0xcc`, `0x89`) stall from kernel context
- Bulk throughput is USB/device-bound; large full-screen updates are still the
  bottleneck

See [`CHANGELOG.md`](CHANGELOG.md) for changes since the initial release.

## Performance

Indicative figures from the test machine (Intel i7-7500U, kernel
`6.18.70-1-lts`, KDE Plasma Wayland, 1920x1080 on both outputs, full-surface
scrolling-bar workload, `chunk_kb=512`):

| Metric | Value |
|---|---:|
| Presented frame rate | ~50 fps |
| Mean commit to present | ~32 ms |
| p95 presentation interval | ~22-23 ms |
| XRGB to NV12 conversion | ~2.2 ms per 1080p frame |

These are software path measurements, not camera-based photon latency. Normal
desktop updates are much smaller than the full-surface test and benefit from
dirty-row skipping.

## Layout

| Path | What |
|---|---|
| `kdriver/` | Kernel module `t6.ko`: USB driver, DRM/KMS layer, protocol core |
| `t6poc/` | Userspace proof-of-concept, probes and the capture verification harness |
| `CHANGELOG.md` | Changes since the initial release |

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

### Install and load automatically

To have the adapter work as soon as it is plugged in (and let a normal user
talk to it), install the module and two config files:

```bash
cd kdriver
sudo make install          # copies t6.ko to /lib/modules/$(uname -r)/extra/ and runs depmod
```

`/etc/modprobe.d/t6.conf`:

```
options t6 drm_enable=1 fb_mask=1 fb_mask_out1=1 chunk_kb=512
```

`/etc/udev/rules.d/99-mct-trigger6.rules`:

```
ACTION=="add", SUBSYSTEM=="usb", ATTR{idVendor}=="0711", ATTR{idProduct}=="5601", MODE="0666", TAG+="uaccess", RUN+="/usr/bin/modprobe t6"
```

Then reload udev rules:

```bash
sudo udevadm control --reload-rules
sudo udevadm trigger --subsystem-match=usb
```

The module now loads whenever the adapter is plugged in (or at boot with the
adapter attached), with the recommended options above.

**Kernel updates:** after a kernel upgrade the installed module is stale.
Install the matching headers (`linux-lts-headers` on Arch), run `make`, then
`sudo make install` again and reboot.

Reloading without a reboot is safe: unbind/rebind the USB interface
(`/sys/bus/usb/drivers/t6_usb/{unbind,bind}`) or, for a new build,
`echo 2-1:1.0 | sudo tee /sys/bus/usb/drivers/t6_usb/unbind`, `sudo rmmod t6`,
then load the new module. Rebooting is the simplest route after `make install`.

The DRM outputs appear as `HDMI-A-2` and `HDMI-A-3`. Output 0 was the
right-hand monitor and output 1 the left-hand one on the test machine; do not
assume the index matches the connector label.

## Sysfs controls

With the module loaded (`/sys/bus/usb/drivers/t6_usb/<intf>/`):

```bash
echo "255 0 0" | sudo tee paint    # solid colour, R G B
echo 0 | sudo tee gamma           # zero a gamma channel: 0, 1, 2; -1 restores
echo 512 | sudo tee chunk_kb      # bulk chunk size in KiB (16-2048), takes effect immediately
```

Runtime tuning under `/sys/module/t6/parameters/`:

```bash
fb_mask          # framebuffer bitmask for output 0 (default 7 = all, load-fast2 uses 1)
fb_mask_out1     # same for output 1
chunk_kb         # initial bulk chunk size in KiB (default 100; 512 recommended)
```

The `chunk_kb` parameter is read at probe; the sysfs `chunk_kb` attribute above
changes a running module by reallocating the chunk buffer. The previous fixed
102400-byte chunk limit was the Windows driver's habit, not a hardware limit.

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
