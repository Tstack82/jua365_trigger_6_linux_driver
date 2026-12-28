# JUA365 / MCT Trigger 6 Linux driver — v1.2.0

Release date: 2026-12-27

First packaged release since the initial `50be22e` import. It turns the working
proof-of-concept into an easy-to-install, benchmarked dual-HDMI driver.

## Highlights

- **Both HDMI outputs work as desktop displays** on the j5create JUA365
  (`0711:5601`, MCT T6-688SL), hotplug included, with no userspace helper.
- **~49 fps at 1920×1080** full-surface motion (up from 16.6 fps), sustained
  commit→present **31 ms** (up from 159 ms), p95 frame interval 24 ms — ahead of
  the DisplayLink 6000 on the same host/workload (36 fps / 45 ms / 47 ms).
  See [`BENCHMARK.md`](../BENCHMARK.md).
- **SSE2 XRGB8888→NV12 conversion** in the kernel, ~2.2 ms/frame (from ~8.4 ms
  scalar).
- **Asynchronous coalescing updates** with per-slot row dirty maps; 512 KiB
  bulk chunks (`chunk_kb` parameter and live sysfs knob).
- **Vendor VRAM layout** computed from reported VRAM size + mode tables;
  data-less flip command latches scanout at any resolution and flip-done fence
  IDs are read from the interrupt endpoint. `slot_flips=0` keeps the fast
  in-place path; `slot_flips=1` (hidden-slot rotation) is experimental.
- **Mode timing blobs** from the adapter's own mode table (`0x89`).
- **Safe unbind/unplug** with an open desktop session (reference-counted device
  lifetime).
- **Packaging**: root `Makefile`/`install.sh`, DKMS (`dkms.conf`,
  `packaging/dkms-install.sh`), Arch `PKGBUILD`, modprobe/udev config files.

## Install

```bash
git clone https://github.com/Tstack82/jua365_trigger_6_linux_driver.git
cd jua365_trigger_6_linux_driver
./install.sh                 # manual install
# or, for DKMS on any distro:
sudo ./packaging/dkms-install.sh
```

See [`packaging/README.md`](../packaging/README.md) for distro dependencies,
AUR packaging and uninstall commands.

## Known limitations

- Bulk throughput is USB/device-bound; large full-screen updates are the
  bottleneck. URB pipelining (target ~60 fps) is the next optimisation.
- Some vendor control reads (`0xcc`, `0xa1`) stall from kernel context and are
  logged/tolerated.
- Tested on Arch/EndeavourOS + KDE Plasma Wayland, kernel `6.18.70-1-lts`.
  Other distros/kernels are untested (build checks welcome).
- Software-path benchmark only; no camera photon-latency measurement yet.

## Credits

Built on protocol work from
[cyrozap/mct-usb-display-adapter-re](https://github.com/cyrozap/mct-usb-display-adapter-re)
(issue #12), with facts from
[XXCoreRangerX/mct-linux](https://github.com/XXCoreRangerX/mct-linux),
[nvaert1986/trigger6-kernel-module](https://github.com/nvaert1986/trigger6-kernel-module),
[ramifriedman/mct-t6-linux](https://github.com/ramifriedman/mct-t6-linux),
[mcttrigger/triggerdm](https://github.com/mcttrigger/triggerdm) and
[JingYenLoh/trigger6](https://github.com/JingYenLoh/trigger6).

Licence: GPL-2.0.
