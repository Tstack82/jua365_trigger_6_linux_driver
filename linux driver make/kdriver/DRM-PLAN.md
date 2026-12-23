# DRM layer plan (pickup point, after 17 Dec 2026)

The USB half works: `t6_usb.ko` binds `0711:5601`, runs bring-up, sets a mode,
enables an output, and paints raw NV12 into all three framebuffers. What is
missing is the DRM half that lets a compositor use it as a display.

Facts the DRM code can rely on (all verified on hardware):

- Raw pixel writes are accepted: select-session packet with the framebuffer
  address as destination, no 48-byte video header, luma plane
  `width * align16(height)` bytes, chroma `width * height / 2` bytes (NV12).
- Three framebuffer bases per output, rotated; we cannot read back which one
  is scanned, so write all three (or find a better answer, see open questions).
- Bring-up order for two outputs: disable both, set both modes, enable both,
  then gamma.
- Framebuffer bases (hardcoded from the Windows capture):
  - output 0: `0x00000030`, `0x00C55590`, `0x018AAAF0`
  - output 1: `0x02500430`, `0x029556F0`, `0x02DAA9B0`
- Output 0 is the right-hand monitor on this desk setup; do not assume the
  index matches the connector.
- Staging ring must start past the last framebuffer (`0x030B0000` at 1080p).

## Structure

```
t6_drm.c
  probe()
    t6_usb_probe()                  existing USB bring-up bits
    drm_dev_alloc / devm_drm_dev_alloc
    drm_mode_config_init
    per output (0, 1):
      drm_connector_init  (+ drm_connector_helper_funcs)
        detect: 0xc0,0x87
        get_modes: chip table 0xc0,0x89 + EDID 0xc0,0x80
      drm_crtc_init_with_planes
        mode_set: disable -> 0x40,0x12 -> enable -> gamma
      primary plane (NV12 or ARGB8888 -> convert to NV12 in the commit path)
    drm_mode_config_reset
    drm_dev_register
  atomic_commit()
    for each changed plane:
      map the GEM object
      convert to NV12 if needed
      bulk-write luma + chroma to the three buffers
```

Start simple:

1. One CRTC, one connector, one primary plane (output 0 only). Two-output
   support is a later patch.
2. Expose one fixed mode (1920x1080@60) first, then EDID/table modes.
3. Use `drm_gem_shmem` for dumb buffers (`drm_gem_shmem_dumb_create`).
4. Damage clips: pass them down later; packet type 7 is still unknown.

## Kernel API notes

- Kernel is `6.18.67-1-lts`; headers in `/lib/modules/$(uname -r)/build`.
- kbuild cannot handle this project path (spaces). The Makefile copies to
  `/tmp/t6_usb_build` first. Keep that for the DRM module too.
- `usb_control_msg()` needs DMA-able buffers: always use the kmalloc'd
  `ctrl_buf`, never a stack buffer.
- DRM helpers worth looking at: `drm_gem_shmem_helper`,
  `drm_atomic_helper`, `drm_connector_helper_funcs`,
  `drm_simple_display_pipe` (fits a single output but not two CRTCs).

## Known oddities, not blocking

- `0xc0,0xcc` stalls from the kernel driver but works from libusb. The read is
  optional; the driver logs and continues.
- `0xc0,0xa1` returns 0/16 bytes from the kernel. Also optional.
- Both may be timing or buffer-related; revisit only if the DRM path needs them.

## Pickup checklist

- [ ] Read the Trigger 5 DRM driver discussion (LKML, 10 Sep 2026) for
      structure, and any in-tree `drivers/gpu/drm/*` USB driver.
- [ ] Split `t6_usb.c` so the protocol helpers can be reused by the DRM code.
- [ ] Register a DRM device with one connector, one CRTC, one plane.
- [ ] Implement `mode_set` and a single atomic commit that paints a dumb
      buffer to output 0.
- [ ] Test: `modetest -M t6 -c` sees the connector, then `modetest` sets a mode.
- [ ] Test: `kmscube`, then a compositor.
- [ ] Add output 1 and hotplug from the interrupt endpoint.

## Test commands

```bash
cd kdriver && make
sudo make unload && sudo make load
modetest -M t6                       # list
modetest -M t6 -s <connector>:1920x1080
kmscube
sudo dmesg | tail -30
```
