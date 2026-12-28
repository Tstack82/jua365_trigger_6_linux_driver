# Changelog

All notable changes after the initial public release (`50be22e`).

## Unreleased - 2026-12-27 (CI, contributing and kernel compatibility)

- Added `CONTRIBUTING.md`, GitHub issue forms (bug report / feature request)
  and a pull-request template.
- Added `.github/workflows/build.yml`: multi-distro build matrix (Arch,
  Debian 13, Ubuntu 24.04, Fedora) in containers plus a Python/shell lint job;
  README build badge. Uses `actions/checkout@v7` (Node 24) to avoid the
  Node.js 20 deprecation warning annotations. Added an "Install Node.js 24
  for actions" step so the checkout action also works on self-hosted runners
  (e.g. Forgejo) where job containers do not have Node mounted.
- Kernel compatibility shims so the module also compiles on 6.8/6.12-era
  headers: use `drm_gem_vmap_unlocked`/`vunmap_unlocked` when present, fall
  back to `__devm_drm_dev_alloc` + `drm_dev_get()` where `__drm_dev_alloc` is
  missing, and include `asm/unaligned.h` before 6.12. Verified by container
  builds: Arch 6.18 LTS, Debian 6.12, Ubuntu 6.8, Fedora 7.3.
- NOTE: v1.2.0 release tag remains at `3a360db`; the AUR source checksum
  matches that tag. This entry is after the tag (will be part of the next
  release).

## v1.2.0 - 2026-12-27 (packaging and repo polish)

- Moved `kdriver/` and `t6poc/` to the repository root (the previous
  `linux driver make/` wrapper is gone); README instructions now match a clone.
- Added root `Makefile` (`make`, `sudo make install`, `make load`, ...) and
  `install.sh` for one-command builds/installs including modprobe + udev files.
- Added DKMS support: `dkms.conf`, `packaging/dkms-install.sh`, and an Arch
  `packaging/arch/PKGBUILD` + install script for `jua365-trigger6-dkms`;
  `packaging/t6.conf` and `packaging/99-mct-trigger6.rules` shared config files.
- Added `packaging/README.md` with per-distro prerequisites and uninstall steps.
- Added `docs/release-notes-v1.2.0.md`, `docs/benchmark-chart.svg` (generated
  by `scripts/make_benchmark_chart.py`), and `docs/screenshots/README.md`.
- README: badges, Highlights section, embedded benchmark chart, streamlined
  install/DKMS section, per-distro dependency table, contributing/star CTA,
  updated layout. `STATUS.md` updated.

## Unreleased - 2026-12-25 (hardware follow-up)

- Added `BENCHMARK.md`: two-output averages improved from 16.60 to 49.39 fps
  and sustained commit-to-present from 159.26 to 30.98 ms between `50be22e`
  and `7a9468e`, now ahead of the DisplayLink 6000 (36.20 fps / 44.97 ms) on
  the same host and workload; includes the full comparison tables and method.

- Hardware readout on the JUA365 confirmed the layout and mode-table work:
  `VRAM 58 MiB, 2 output(s), fixed-split layout, slots 12629 KiB/4436 KiB`,
  `table_widest 3840` / `2048`, slots `0x0/0xc55560/0x18aaac0` and
  `0x2500400/0x29556c0/0x2daa980`, `flip_fence`/`flip_done_fence` advancing
  (fence echo from EP `0x83`), no transfer or flip errors.
- The per-frame hidden-slot rotation/flip path (`slot_flips=1`) felt sluggish
  on desktop scrolling and window movement compared with the previous
  in-place path. Changes:
  - `slot_flips` module parameter added, default `0`: the scanned slot is
    written in place as before (fast, may tear). `slot_flips=1` enables the
    hidden-slot rotation with a flip per frame (experimental).
  - The data-less flip command is still used once at enable to latch scanout
    at any resolution (replacing the 1080p JPEG latch for the normal path).
  - Removed the full-frame snapshot/memcmp/shadow copies from the worker.
    Per-slot row dirty bitmaps now track which rows changed; commits mark
    rows, the worker copies/sends only those rows (coalesced runs), so small
    updates cost almost nothing. Errors restore the dirty bits for retry.
  - Flip header field `plane 2` now carries the luma address like the
    reference drivers (was 0).

## Unreleased - 2026-12-24 (VRAM layout, flips, mode tables)

This pass fills in the last two open protocol questions (framebuffer allocation
rule and which buffer is scanned) using facts documented by
[XXCoreRangerX/mct-linux](https://github.com/XXCoreRangerX/mct-linux) and
[nvaert1986/trigger6-kernel-module](https://github.com/nvaert1986/trigger6-kernel-module).
**Built and checked against the protocol docs; not yet re-verified on the JUA365
test machine** (the previous build matches what is currently installed on it).

### Added

- Vendor VRAM layout rule (`t6_vram_layout()` in `t6_core.c`): the adapter
  reports its video RAM size (`0xc0 0x88`, 58 MiB here) and its mode table
  (`0xc0 0x89`); a JPEG ring occupies `VRAM - 0xA00000`, a `0x400` gap sits
  below it, and the rest is split into three frame slots per output. One
  output uses the whole area, two outputs share it in halves, unless any
  output's mode table has a mode at least 2560 wide, which selects the
  vendor's fixed split (`0x0..0x2500000` for output 0,
  `0x2500400..VRAM-0x800400` for output 1). On the JUA365 (58 MiB, two
  outputs, wide mode table) this reproduces the captured Windows addresses
  exactly: slot bases `0x0`, `0xC55560`, `0x18AAAC0` and `0x2500400`,
  `0x29556C0`, `0x2DAA980` (Y plane at base + `0x30`).
- Device information block (`0xc0 0xB3`) parsing: output count and per-output
  mode-table entry count.
- Mode table reading (`0xc0 0x89`, `wValue` = output, `wIndex` = byte offset,
  512-byte chunks, control buffer enlarged to 1024 bytes). Used for the
  layout choice and by `t6_find_mode_raw()` so non-1080p modes can use the
  adapter's own timing blob instead of the 1080p fallback.
- Empty flip command (`t6_flip()`): a 48-byte video header with data length 0
  naming the NV12 plane addresses, pitch, target/source format NV12 and a
  fence ID. Replaces the embedded 1080p JPEG latch (`t6_latch()` remains only
  as a fallback if the flip fails).
- Interrupt endpoint decoding for flip-done events: byte 19 flag `0x04`,
  fence ID at offset 12 (stored in `flip_done_fence`); monitor-change flags
  `0x01`/`0x02` still trigger the hotplug work. Byte 0 bit `0x04` marks a
  video event.
- Read-only sysfs `layout` attribute: VRAM, layout kind, slot addresses, mode
  table widths and flip fence counters.

### Changed

- Frame updates now write into the **hidden** VRAM slot, never the slot being
  scanned. Each output keeps a mirror of what each of its three slots holds;
  the send worker compares the newest complete NV12 frame against the target
  slot and sends only differing rows, then flips to it. The slot on screen is
  tracked from the flips sent (no readback register exists). The commit path
  converts damage into a complete persistent frame buffer; the worker
  snapshots it before sending, so conversion and USB transfers still overlap.
- `t6_pipe_enable()` blanks slot 0 and latches scanout with a data-less flip
  at any resolution instead of only at 1080p. If the flip fails it falls back
  to the old JPEG latch (1080p) and in-place writes.
- `t6_fb_pair()` now takes the device and returns a pitch of `align16(width)`;
  conversion and row writes use that pitch.
- `fb_mask`/`fb_mask_out1` are accepted for compatibility but no longer used.

### Removed

- Hardcoded captured framebuffer base addresses (the layout rule replaces
  them; the captured values fall out of the rule for this adapter).

### Related projects credited in README

- XXCoreRangerX/mct-linux, nvaert1986/trigger6-kernel-module,
  ramifriedman/mct-t6-linux, mcttrigger/triggerdm, JingYenLoh/trigger6.

## Unreleased - 2026-12-24

### Added

- `chunk_kb` module parameter (16-2048 KiB, default 100 KiB) to set the USB
  bulk chunk size. The previous fixed 102400-byte limit was the Windows
  driver's habit, not a device limit.
- `chunk_kb` sysfs attribute (`/sys/bus/usb/devices/<interface>/chunk_kb`),
  writable while the module is loaded; it reallocates the chunk buffer and
  takes effect on the next transfer without a reboot.
- SSE2 XRGB8888 to NV12 conversion (8 luma pixels / 16 chroma pixels per
  pass), used only inside `kernel_fpu_begin()`/`kernel_fpu_end()`, with the
  original scalar routine kept as a fallback. Built against GCC vector
  builtins because kernel builds with `-nostdinc`.
- `make install` / `make uninstall` targets for `/lib/modules/<version>/extra/`.
- Persistence instructions in the README: `modprobe.d` options, udev rule that
  runs `modprobe t6` on plug-in, and a note for kernel updates.

### Changed

- `t6_pipe_update()` no longer performs the USB writes inline. It converts the
  damaged region into one of two persistent NV12 buffers and schedules
  `send_work`, which sends the newest frame and drops intermediate ones.
  KWin's atomic commits return immediately instead of waiting for USB.
- Coalescing damage: damage rectangles accumulate until the worker picks the
  frame up, and the worker still skips rows that match the shadow of what the
  adapter actually holds.
- Convert and shadow buffers are allocated once per mode instead of
  `vzalloc()`/`vfree()` on every commit (removed ~3 MB of zeroed allocation
  and page-fault work per frame).
- Chunk buffer is allocated by the driver with a halving fallback and freed on
  disconnect, instead of being devm-managed.
- README updated for the new defaults, sysfs controls, installation flow and
  performance figures.

### Fixed

- Use-after-free when unbinding or unplugging the adapter while a DRM client
  still has the card open. The old teardown called `drm_dev_unplug()` while the
  DRM device and `t6` state were devres-managed; a pending
  `drm_mode_rmfb_work_fn` commit then dereferenced freed memory in
  `t6_pipe_disable()` and could hang the machine.
  - `t6` is now reference counted (USB bind + DRM device).
  - The DRM device is allocated with `__drm_dev_alloc()` and released by the
    last `drm_dev_put()`, with a `.release` callback freeing the pipe buffers.
  - Pipe work is cancelled on disconnect, and all DRM callbacks (enable,
    disable, update, detect, get_modes) bail out once disconnected so they
    never touch a stale `usb_device`.

### Performance (Intel i7-7500U, 1920x1080 on both outputs, full-surface motion)

| Metric | Before (`50be22e`) | After |
|---|---:|---:|
| Presented frame rate | 16.6 fps | ~50 fps |
| Mean commit to present | 159 ms | ~32 ms |
| p95 presentation interval | ~78 ms | ~22-23 ms |
| XRGB to NV12 conversion | ~8.4 ms/frame | ~2.2 ms/frame |
| Bulk chunk size used | 100 KiB | 512 KiB |

### Notes

- `fb_mask=1 fb_mask_out1=1` (one framebuffer per output) and `chunk_kb=512`
  are the recommended runtime options.
- Still open (unchanged since `50be22e`): framebuffer addresses are hardcoded
  from a Windows capture, the scanout latch frame is 1080p-only, and some
  vendor control reads (`0xcc`, `0x89`) stall from kernel context.
