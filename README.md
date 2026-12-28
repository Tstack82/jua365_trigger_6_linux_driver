# JUA365 / MCT Trigger 6 Linux driver

An out-of-tree Linux DRM/KMS driver for the **j5create JUA365** USB-to-dual-HDMI
adapter (MCT **T6-688SL**, USB `0711:5601`), plus the userspace tools used to
reverse-engineer it.

![License: GPL-2.0](https://img.shields.io/badge/license-GPL--2.0-blue.svg)
![Tested kernel](https://img.shields.io/badge/kernel-6.18.70--1--lts-informational)
![Status](https://img.shields.io/badge/status-working%20experimental-orange)
[![Build](https://github.com/Tstack82/jua365_trigger_6_linux_driver/actions/workflows/build.yml/badge.svg)](https://github.com/Tstack82/jua365_trigger_6_linux_driver/actions/workflows/build.yml)

The adapter has no Linux driver from the vendor. This project gives it a real
display: both HDMI outputs show the desktop, hotplug works, and the driver talks
to the hardware with raw NV12 plane writes (no JPEG encoder needed in the
kernel).

Built on the protocol work in
[cyrozap/mct-usb-display-adapter-re](https://github.com/cyrozap/mct-usb-display-adapter-re).
Our findings are posted there as
[issue #12](https://github.com/cyrozap/mct-usb-display-adapter-re/issues/12).

## Highlights

- **Dual HDMI outputs at 1920×1080** driven by KDE Plasma Wayland, hotplug via
  the interrupt endpoint, no userspace helper daemon.
- **~49 fps full-surface 1080p** (up from 16.6 fps), sustained commit→present
  **31 ms** (up from 159 ms), ahead of the DisplayLink 6000 on the same host
  and workload (36 fps / 45 ms). See [`BENCHMARK.md`](BENCHMARK.md).
- **SSE2 XRGB8888→NV12 conversion** in the kernel (~2.2 ms/frame), asynchronous
  coalescing updates, dirty-row skipping and 512 KiB bulk chunks.
- **Vendor VRAM layout** from the reported RAM size and mode tables, data-less
  flip latch at any resolution, mode timing blobs from the adapter's own table.
- **Easy install:** `./install.sh`, DKMS (`packaging/dkms-install.sh`) and an
  Arch `PKGBUILD`. Safe to unbind/unplug while the desktop is running.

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
- Device memory laid out with the vendor's VRAM rule (from the reported VRAM
  size and mode tables), not hardcoded addresses
- Three frame slots per output with the vendor layout; a data-less flip
  command latches scanout at any resolution and flip-done fence IDs are read
  back from the interrupt endpoint. By default (`slot_flips=0`) frames are
  written to the scanned slot in place; `slot_flips=1` writes to a hidden slot
  and flips per frame (experimental, currently slower on the test machine)
- Mode timing blobs come from the adapter's own mode table (request `0x89`)
- Safe to unbind, unplug or re-attach the adapter while the desktop is running

Known limitations:

- Some vendor control reads (`0xcc`, `0xa1`) stall from kernel context; they
  are logged and tolerated
- Bulk throughput is USB/device-bound; large full-screen updates are still the
  bottleneck
- `slot_flips=1` (hidden-slot rotation with a flip per frame) is implemented
  and flips are confirmed by the adapter's fence echo, but it felt sluggish
  with scrolling and window movement in testing; the default in-place path is
  kept for smoothness until that is investigated
- Tested on one adapter model/desktop/kernel; other distros and kernels are
  untested

See [`CHANGELOG.md`](CHANGELOG.md) for changes since the initial release and
[`STATUS.md`](STATUS.md) for the public milestone table.

## Performance

Measured on the same laptop (Intel Core i7-7500U, kernel `6.18.70-1-lts`,
KDE Plasma 6.8.4 Wayland) with the same two HP VH240a monitors at 1920×1080,
full-surface scrolling-bar workload, and the same automated method for both
adapters:

![Benchmark comparison: JUA365 vs DisplayLink 6000](docs/benchmark-chart.svg)

| Metric (two-output average) | Initial release (`50be22e`) | Current (`7a9468e`) | DisplayLink 6000 |
|---|---:|---:|---:|
| Presented FPS | 16.6 | **49.4** | 36.2 |
| Sustained commit → present | 159.3 ms | **31.0 ms** | 45.0 ms |
| Isolated compositor → present | 66.5 ms | 36.3 ms | 32.5 ms |
| Mean presentation interval | 59.5 ms | **20.3 ms** | 27.6 ms |
| p95 presentation interval | 77.7 ms | **23.6 ms** | 46.9 ms |
| Estimated dropped frames / 60 s | 2547 | **118** | 1209 |
| Stutter intervals (normalized) | 100% | **~14.5%** | ~72% |

Current settings: `chunk_kb=512`, `slot_flips=0` (in-place updates).
XRGB8888→NV12 conversion is SSE2-accelerated at ~2.2 ms per 1080p frame
(down from ~8.4 ms scalar). Bulk throughput remains USB-bound, so full-screen
updates are the bottleneck; normal desktop updates are much smaller and
benefit from dirty-row skipping.

These are software compositor/DRM/USB measurements, not camera-based photon
latency. See [`BENCHMARK.md`](BENCHMARK.md) for the full methodology,
per-monitor tables and limitations. The chart is generated by
`scripts/make_benchmark_chart.py`.

## Installation

### One-command install

```bash
git clone https://github.com/Tstack82/jua365_trigger_6_linux_driver.git
cd jua365_trigger_6_linux_driver
./install.sh
```

This builds `kdriver/t6.ko`, installs it into `/lib/modules/$(uname -r)/extra/`,
installs the modprobe and udev files, reloads udev and loads `t6`.

### DKMS (any distro)

```bash
sudo ./packaging/dkms-install.sh
```

Requires `dkms` and the kernel headers for the running kernel. See
[`packaging/README.md`](packaging/README.md) for the package names on
Arch/EndeavourOS, Debian/Ubuntu, Fedora and openSUSE, and for Arch `PKGBUILD` /
AUR instructions. DKMS rebuilds the module automatically on kernel updates.

### Manual build and load

```bash
make                    # build kdriver/t6.ko
sudo make install       # copy to /lib/modules/$(uname -r)/extra/ and depmod
```

Or load straight from the build tree:

```bash
sudo make load          # USB driver only; sysfs paint trigger
sudo make load-fast2    # DRM desktop, one framebuffer write per output
make -C kdriver load-drm   # DRM desktop, all three framebuffers
```

`kdriver/Makefile` builds from a clean copy in `/tmp` because kbuild cannot
parse an `M=` path containing spaces (some local checkout paths have one).

The DRM outputs appear as `HDMI-A-2` and `HDMI-A-3`. Output 0 was the
right-hand monitor and output 1 the left-hand one on the test machine; do not
assume the index matches the connector label.

### Install and load automatically (manual config)

The manual installer installs these files; to do it yourself:

`/etc/modprobe.d/t6.conf`:

```
options t6 drm_enable=1 fb_mask=1 fb_mask_out1=1 chunk_kb=512
```

`/etc/udev/rules.d/99-mct-trigger6.rules`:

```
ACTION=="add", SUBSYSTEM=="usb", ATTR{idVendor}=="0711", ATTR{idProduct}=="5601", MODE="0666", TAG+="uaccess", RUN+="/usr/bin/modprobe t6"
```

Then `sudo udevadm control --reload-rules && sudo udevadm trigger --subsystem-match=usb`.
The module loads whenever the adapter is plugged in (or at boot with it
attached), with the recommended options.

**Kernel updates without DKMS:** reinstall the matching headers, run `make`,
then `sudo make install` and reboot.

Reloading without a reboot is safe: unbind/rebind the USB interface
(`/sys/bus/usb/drivers/t6_usb/{unbind,bind}`) or, for a new build,
`echo 2-1:1.0 | sudo tee /sys/bus/usb/drivers/t6_usb/unbind`, `sudo rmmod t6`,
then load the new module. Rebooting is the simplest route after `make install`.

## Sysfs controls

With the module loaded (`/sys/bus/usb/drivers/t6_usb/<intf>/`):

```bash
echo "255 0 0" | sudo tee paint    # solid colour, R G B
echo 0 | sudo tee gamma           # zero a gamma channel: 0, 1, 2; -1 restores
echo 512 | sudo tee chunk_kb      # bulk chunk size in KiB (16-2048), takes effect immediately
```

Runtime tuning under `/sys/module/t6/parameters/`:

```bash
chunk_kb         # initial bulk chunk size in KiB (default 100; 512 recommended)
slot_flips       # 1 = hidden-slot writes + flip per frame (experimental); 0 = in-place (default)
fb_mask          # accepted for compatibility; no longer used
fb_mask_out1     # same for output 1
```

Read-only diagnostics in the same attribute directory:

```bash
cat layout       # VRAM size, chosen layout, slot addresses, flip fence counters
```

`chunk_kb` is read at probe; the sysfs `chunk_kb` attribute above changes a
running module by reallocating the chunk buffer. The previous fixed
102400-byte chunk limit was the Windows driver's habit, not a hardware limit.

## Layout

| Path | What |
|---|---|
| `kdriver/` | Kernel module `t6.ko`: USB driver, DRM/KMS layer, protocol core |
| `t6poc/` | Userspace proof-of-concept, probes and the capture verification harness |
| `packaging/` | DKMS installer, Arch PKGBUILD, modprobe config, udev rule |
| `scripts/` | Benchmark chart generator |
| `docs/` | Release notes, benchmark chart, screenshot guide |
| `BENCHMARK.md` | Benchmark report: before/after and vs. DisplayLink 6000 |
| `CHANGELOG.md` | Changes since the initial release |
| `STATUS.md` | Public milestone status table |

The project tracker and status notes are kept privately by the maintainer and
are not part of this repository.

## Requirements

- Linux kernel headers matching the running kernel
- `gcc`, `make`
- For DKMS: `dkms` and the kernel headers for every kernel you want to build for
- For the userspace tools: Python 3 with `pyusb` and `Pillow`

| Distro | Kernel headers / build packages |
|---|---|
| Arch / EndeavourOS | `sudo pacman -S --needed base-devel linux-lts-headers` (or `linux-headers`) |
| Debian / Ubuntu | `sudo apt install build-essential linux-headers-$(uname -r)` |
| Fedora | `sudo dnf install make gcc kernel-devel kernel-headers` |
| openSUSE | `sudo zypper install make gcc kernel-devel` |

For DKMS add `dkms` to the package list (Arch keeps headers per kernel).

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

## Related projects and credits

This is an independent implementation; these projects did their own
reverse engineering and paved the way. Thanks to them:

- [cyrozap/mct-usb-display-adapter-re](https://github.com/cyrozap/mct-usb-display-adapter-re) —
  the original protocol reverse-engineering notes and USB capture for the MCT
  Trigger chips. This project started from that work, and our findings are
  posted there as [issue #12](https://github.com/cyrozap/mct-usb-display-adapter-re/issues/12).
- [XXCoreRangerX/mct-linux](https://github.com/XXCoreRangerX/mct-linux) —
  protocol reference (`docs/reference/protocol-t6.md`, `t6-limits.md`) and a
  mature kernel driver for single-output Trigger 6 adapters and the Trigger II
  pen display. Its docs supplied the VRAM layout rule, flip command and fence
  event, rectangle writes, cursor and audio protocol.
- [nvaert1986/trigger6-kernel-module](https://github.com/nvaert1986/trigger6-kernel-module)
  — actively maintained fork of `mct-t6-linux` with dual-output support, HDMI
  audio, hardware cursor, gamma table, partial updates and packages. The
  vendor VRAM layout split constants come from its `trigger6_model.c`.
- [ramifriedman/mct-t6-linux](https://github.com/ramifriedman/mct-t6-linux) —
  the earlier kernel driver that `trigger6-kernel-module` is based on.
- [mcttrigger/triggerdm](https://github.com/mcttrigger/triggerdm) — MCT's own
  GPL-2.0 userspace Linux driver (EVDI + libusb + libjpeg-turbo), a primary
  source of protocol facts.
- [JingYenLoh/trigger6](https://github.com/JingYenLoh/trigger6) — the first
  open kernel driver for the T6.

Licences: the driver here is GPL-2.0; the `mct-t6-linux` protocol
documentation is CC BY-SA 4.0 and the drivers are GPL-2.0. No code was copied
from those projects; the facts used are documented and credited in
`CHANGELOG.md`, `t6poc/PROTOCOL-NOTES.md` and the kernel source comments.

## Contributing

Issues and pull requests are welcome — especially build reports on other
distros/kernels, testing on other Trigger 6 adapters, and the remaining
optimisations (URB pipelining towards 60 fps, `slot_flips=1` profiling). If
this driver works for you, please star the repo and open an issue with your
distro, kernel version and `cat .../layout` output.

## Licence

GPL-2.0. The kernel module is GPL, so this is the compatible choice for the
whole repository.

The vendor's Windows driver binaries and the j5create installer are **not**
included, both for size and because they are the vendor's copyrighted work.
