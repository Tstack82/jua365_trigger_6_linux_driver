# Changelog

All notable changes after the initial public release (`50be22e`).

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
