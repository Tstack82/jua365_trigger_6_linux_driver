# MCT Trigger 6 (T6-688SL) — protocol notes

Decoded for the **j5create JUA365**, USB `0711:5601`, "T6 USB Station".

Sources:

- [cyrozap/mct-usb-display-adapter-re](https://github.com/cyrozap/mct-usb-display-adapter-re)
  — `doc/Protocol-T6.md` and the Wireshark dissector `wireshark/proto_t6.c`.
- That project's own capture `captures/trace-JUA365-20230820T2157-win10-...pcapng.gz`,
  re-analysed here. It is a **usbmon** capture (pcapng link type 220), not USBPcap.

Everything below marked **NEW** is not in the upstream markdown docs.

---

## 1. Device shape

| | |
|---|---|
| USB ID | `0711:5601` |
| Class | Vendor specific, 1 interface, 3 endpoints |
| `0x02` | Bulk OUT — video, audio, firmware |
| `0x81` | Bulk IN |
| `0x83` | Interrupt IN, 64-byte packets — hotplug events |
| Speed | SuperSpeed (also enumerates at HS/FS) |
| Video RAM | JUA365 reports `0x3a` = **58 MB** via `0xc0,0x88` |
| Hardware platform | `0xc0,0xb0` field 0 returns **1 = "Super Lite"** → **40 MHz base clock** |
| Project code | `A8610HH2` |

---

## 2. Bring-up sequence that lights a display

This is the order the Windows driver used, reduced to what actually matters.

```
  0xc0,0xb0  wIndex=0..5          read adapter info        (optional)
  0xc0,0x88                       read video RAM size      (optional)
  0x40,0x23  40 bytes                                      (once, at init)
  0x40,0x1c  wValue=(out<<8)                               (once, per output)
  0x40,0x31                                                (once, at init)

  0xc0,0x87  wValue=out           connected? 0x00 / 0x01
  0xc0,0x80  wValue=off wIndex=out  EDID, 128 bytes at a time
  0xc0,0x89  wValue=out wIndex=off  mode table, 512 bytes at a time

  0x40,0x12  wValue=out           SET MODE — 32-byte struct
  0x40,0x03  wValue=out wIndex=1  ENABLE OUTPUT

  0x40,0x24  16 bytes "busy"
  0x40,0x1c  wValue=(out<<8)|0x00   gamma: begin
  0x40,0x1d  wValue=(out<<8) wIndex=0x0100  256-byte ramp   (R)
  0x40,0x1d  wValue=(out<<8) wIndex=0x0200  256-byte ramp   (G)
  0x40,0x1d  wValue=(out<<8) wIndex=0x0400  256-byte ramp   (B)
  0x40,0x1c  wValue=(out<<8)|0x02   gamma: commit
  0x40,0x24  16 bytes "idle"

  bulk OUT: select-session packet, then the frame
```

### **NEW** — the init sequence is 23 transfers, mostly reads

The Windows driver issues **17 reads** before its first write, and the reads are
not decorative:

```
  0xc0,0xb0 x5   0xc0,0xb4   0xc0,0xb0(3)   0xc0,0xb1
  0xc0,0xcc      0xc0,0xb1 x2
  0xc0,0xa1      0xc0,0xa4   0xc0,0xa1      0xc0,0xa5
  0xc0,0xa2      0xc0,0xa3   <- read
  0x40,0x23      <- write: the 0xc0,0xa3 response with field 0 set to 3
                    and fields 2,3 set to 0x1f
  0xc0,0xb3      0xc0,0x88
  0x40,0x1c wValue=0x0000    <- BOTH outputs armed, not just the one in use
  0x40,0x1c wValue=0x0100
  0x40,0x31
```

`0x40,0x23` is the **read-modify-write partner of `0xc0,0xa3`**. Sending the
captured payload blind, without the read, is not the same operation.

### **NEW** (16 Dec 2026) — two outputs need a specific order

Bringing up both HDMI outputs at once works, but only in this order:

```
  disable both     0x40,0x03  wValue=output  wIndex=0
  set both modes   0x40,0x12  wValue=output  32-byte struct
  enable both      0x40,0x03  wValue=output  wIndex=1
  gamma per output 0x40,0x1c / 0x1d / 0x24
```

Setting a mode on an output that is still enabled makes **both** HDMI signals
blink. Verified at 1920x1080 with two monitors: steady image on both.

Also do not assume the output index matches the physical connector. On the
test unit output 0 drove the **right-hand** monitor and output 1 the
left-hand one.

### **NEW** — requests absent from `doc/Protocol-T6.md`

| Request | Meaning |
|---|---|
| `0x40,0x1c` | Gamma/LUT control. `wValue` = `(output << 8) \| op`. `op 0x00` = begin, `op 0x02` = commit. |
| `0x40,0x1d` | Gamma/LUT data, 256 bytes. `wValue` = `output << 8`. `wIndex` = channel bitmask: `0x0100`, `0x0200`, `0x0400`. The Windows driver always wrote an identity ramp `00 01 02 … ff`. **Channel order tested on hardware 22 Dec 2026: `0x0100` = blue, `0x0200` = green, `0x0400` = red** (zeroing one channel gave yellow, magenta, cyan). |
| `0x40,0x24` | 16-byte activity hint around mode changes. Two payloads seen, differing only in byte 0 (`01` = busy, `00` = idle): `01 00 00 00 00 00 00 00 80 25 00 00 00 00 02 00`. Appears non-essential. |

---

## 3. The 32-byte video mode struct

Used by **both** `0x40,0x12` (set) and `0xc0,0x89` (the chip's table). Same layout
both directions — so **the simplest correct modeset is to echo a table entry back**.

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | Pixel clock, kHz |
| 4 | 2 | Refresh rate, Hz (nominal) |
| 6 | 2 | Line total pixels (H total) |
| 8 | 2 | Line active pixels (H active) |
| 10 | 2 | Line active + front porch |
| 12 | 2 | Line sync width |
| 14 | 2 | Frame total lines (V total) |
| 16 | 2 | Frame active lines (V active) |
| 18 | 2 | Frame active + front porch |
| 20 | 2 | Frame sync width |
| 22 | 6 | PLL config — see below |
| 28 | 1 | H sync polarity |
| 29 | 1 | V sync polarity |
| 30 | 1 | Reduced blanking |
| 31 | 1 | Flags (bit 1 = timing variant) |

Example, 1920x1080@60 as the driver sent it:

```
14 44 02 00  3c 00  98 08  80 07  d8 07  2c 00
65 04  38 04  3c 04  05 00  bb 02 e8 03 1d 01  01 01 00 00
```

### **NEW** — the PLL config is solvable

Upstream marks the 6 PLL bytes as opaque. They decode as:

```
  uint16  fnum        fractional numerator
  uint16  fden        fractional denominator  (always 1000 in the tables seen)
  uint8   idiv        integer divider
  uint8   mul_flags   bit 0 -> x4,  bit 1 -> x2   (both set -> x8)

  pixel_clock_kHz = (idiv + fnum/fden) * base_MHz * mul * 1000 / 32
  base_MHz = 40 for "Super Lite" (JUA365), 48 for "Lite"
```

Checked against all 66 entries of the JUA365's own table plus every mode the
Windows driver set: **worst error 0.005%**, and that error is in the vendor's own
rounding, not the formula.

Worked example — 640x480@60: `8c 00 | e8 03 | 14 | 00` →
fnum 140, fden 1000, idiv 20, mul 1 → `(20 + 0.140) × 40 × 1000 / 32` = **25175 kHz**,
exactly the stated clock.

`t6poc.py` implements both `pll_decode()` and `pll_solve()`.

### **NEW** — the driver synthesises modes the chip doesn't list

The chip's table for the JUA365 tops out at 1920x1200-class modes. When a 4K
monitor was plugged in, the Windows driver sent a `3840x2160@30` struct that is
**not in the table** — it built the timings from the monitor's EDID detailed
timing block and solved the PLL itself. The struct it produced is consistent
with the formula above (`bb 02 e8 03 1d 03` → mul 8 → 297000 kHz).

So a full driver needs the PLL solver; a proof-of-concept targeting a listed
mode does not.

---

## 4. Bulk video path

Every payload write is preceded by its own **32-byte select-session packet**:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | Session: `0` video, `3` audio, `5` firmware |
| 4 | 4 | **Total** session payload length |
| 8 | 4 | Destination address |
| 12 | 4 | Length of the **next** bulk write |
| 16 | 4 | Bytes of this session already written |
| 20 | 4 | **NEW** — "more fragments follow" flag, `1` then `0` on the last chunk |
| 24 | 8 | Zero in every packet observed |

Upstream guessed offset 20 was a video output index. It is not: in a 3-chunk
frame it read `1, 1, 0`, tracking the fragment position exactly.

**Address**: video frames go to `0x03000000` plus a running byte offset that
advances by the full session length per frame. It stays constant across the
chunks of one frame. Audio (session 3) uses address `0`.

**Chunking**: the largest single bulk write the Windows driver ever sends is
**102400 bytes**. Longer frames split; only the first chunk carries the 48-byte
video header.

### **NEW** — 102400 is the driver's habit, not a device limit

Tested on hardware: a **single bulk write of 229376 bytes (224 KB)** is accepted
with no error and no slowdown. Every size from 96 KB to 224 KB went as one
chunk and timed the same as the split versions.

So a driver is free to pick its own chunk size. Splitting also costs nothing
measurable — 1-chunk and 2-chunk frames both timed 3.81 ms median across 65
sizes.

### **NEW** — transfer time is flat, and does not depend on payload size

Measured at 1920x1080 by padding one JPEG to each target size, so only the
transfer length varied:

| | |
|---|---|
| Steady-state cost | **~3.8 ms per frame**, 88 KB through 224 KB |
| Throughput | 24 MB/s at 88 KB rising to 60 MB/s at 224 KB |
| Implied rate | ~260 frames/s, well above any display refresh |

Time per frame stays at 3.8 ms while bytes-per-frame more than doubles, so that
3.8 ms is **not** transfer time. It is a fixed per-frame cost — the device's
steady-state consumption rate.

**There is a warm-up regime.** The first ~15 frames of a fresh stream complete
in ~1 ms because the device's buffers are empty and the writes return before it
has consumed them. Times then creep up, one frame stalls for ~15 ms, and
everything after that sits at 3.8 ms. Benchmarks that only send a handful of
frames measure the empty buffer, not the device.

That ~15 ms stall is the **transition into steady state**, not a payload-size
boundary. Three sweeps put it at 98304, 131072 and 91136 bytes — different
sizes, similar frame counts.

### **NEW** — the staging window is a ring, and it must wrap

The address advances by the full session length per frame, but it cannot run
past the end of video RAM. On a JUA365 (58 MB) the usable window is:

```
  0x03000000  ..  0x03A00000     =  0x00A00000  =  exactly 10 MB
```

Walk past the end and the **bulk endpoint fails with an I/O error** — the write
is rejected, not silently ignored. Confirmed on hardware: streaming 113,664-byte
frames died on frame 93, and 93 x 113664 = 10,570,752, just over the 10,485,760
byte ring.

The reference capture never shows the wrap because it only runs ~100 frames at
smaller sizes, so this is only visible from a device that streams long enough.

### **NEW** (16 Dec 2026) — the ring start must clear the framebuffers

The end of the ring is the hard limit (end of video RAM). The **start is ours to
choose**, and `0x03000000` is not safe: output 1's third framebuffer runs
`0x02DAA9B0..0x030A5BB0` at 1080p, so the first `0xA5BB0` bytes of the ring
overlap it. Staging writes there clobbered the bottom half of that buffer, which
scanned out as a half-pixelated image. Moving the staging start to
`0x030B0000` fixed it on hardware. `t6poc.py` now computes the start past the
last framebuffer automatically; `--staging-addr` overrides it.

### Video packet header — 48 bytes, then a complete JPEG file

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | Packet type — **selects the output**: `3` = HDMI 0, `4` = HDMI 1. (`7` is a partial-update packet, see below.) |
| 4 | 4 | Payload length after this header |
| 8 | 4 | Sequence counter, starts at 1 |
| 12 | 4 | Constant `6` in every frame seen |
| 16 | 2 | Width |
| 18 | 2 | Width again — **not** height |
| 20 | 4 | Destination luma plane address |
| 24 | 4 | Destination chroma plane address |
| 28 | 4 | Zero in the normal form |
| 32 | 4 | `0x0d` in the normal form |
| 36 | 12 | Zero |

**NEW — how a frame reaches one HDMI port rather than the other.**

There is no "output index" field in the bulk path. Two things carry it, and in
the capture they agree on all 102 frames with no exceptions:

1. **Packet type at offset 0** — `3` for output 0, `4` for output 1.
2. **The destination addresses at offsets 20 and 24** — each output has its own
   region of video RAM.

Framebuffer bases the Windows driver used, three per output, rotated:

| Output | Buffer bases |
|---|---|
| 0 | `0x00000030`, `0x00C55590`, `0x018AAAF0` |
| 1 | `0x02500430`, `0x029556F0`, `0x02DAA9B0` |

These bases stayed **fixed across mode changes** — output 0 used the same base
at 1080p and at 16x9 4K. They are **not** reported by any control request; they
are the Windows driver's own allocation inside the 58 MB of video RAM.

**RESOLVED 24 Dec 2026 — the allocation rule.** The layout is computed from
the video RAM size (`0xc0 0x88`, 1 byte, MiB) and the mode tables
(`0xc0 0x89`), as documented by
[XXCoreRangerX/mct-linux](https://github.com/XXCoreRangerX/mct-linux)
(`docs/reference/protocol-t6.md`, `t6-limits.md`) and
[nvaert1986/trigger6-kernel-module](https://github.com/nvaert1986/trigger6-kernel-module)
(`kernel/trigger6_model.c`):

- A JPEG ring occupies the top of memory (`VRAM - 0xA00000`; `0x3000000` on
  58 MiB) with a `0x400` gap below it.
- The frame area below that is divided into three slots per output, slot
  starts rounded up to 32 bytes. One output uses the whole area; two outputs
  share it in halves, unless either output's mode table contains a mode at
  least 2560 wide. In that case the vendor's fixed split applies: output 0
  gets `0x0..0x2500000`, output 1 gets `0x2500400..VRAM-0x800400`.
- Each slot starts with the 48-byte video header; the Y plane is at
  `slot + 0x30`, pitch `align16(width)`, and UV immediately after the Y plane
  (`pitch * height` bytes).

For the JUA365 (58 MiB, two outputs, mode table has wide modes) the fixed
split gives slot bases `0x0`, `0xC55560`, `0x18AAAC0` (output 0) and
`0x2500400`, `0x29556C0`, `0x2DAA980` (output 1) — adding the `0x30` header
reproduces the captured bases in the table above exactly. Buffer addresses are
therefore no longer hardcoded; see `t6_vram_layout()` in `kdriver/t6_core.c`.

**NEW (22 Dec 2026) — packet type 7 is a JPEG partial update.**
It is the Windows driver's damage tracking. The payload is a complete JFIF
JPEG, just like a full frame. Header offsets 16/18 carry region dimensions,
offsets 24/28 carry destination addresses, and the `0x0d` marker sits at
offset 36 instead of 32. Because it is JPEG-encoded it does not remove the
need for an encoder; the Linux driver sends raw dirty rows instead.

**The two addresses are the two planes of one frame:**

```
  chroma_addr - luma_addr = width * align16(height)
```

1920x1080 → `0x1FE000` = 1920 x 1088. 3840x2160 → `0x7E9000` = 3840 x 2160.
So the JPEG decoder writes 4:2:0 semi-planar straight into video RAM.

**NEW — offsets 16 and 18 are both width.** Confirmed by the 4K frames, where
both read 3840. This was previously ambiguous because every 1080p frame had
1920 in both.

**Variant form, 6 frames of 102.** A few 4K frames carried a third pointer at
offset 28 (a repeat of the luma address) and `0x06` at offset 32 instead of
`0x0d`. They appeared only around a mode change. `t6poc.py` emits the dominant
form, which the hardware accepts on both outputs at both resolutions.

### **NEW** — what the JPEG payload must look like

The payload is a **complete JFIF file** — `ff d8` through `ff d9` — then
zero-padded to a 16-byte boundary. Not raw entropy-coded data.

The hardware decoder is picky. The Windows driver's frames are:

| Property | Value |
|---|---|
| Process | Baseline (`SOF0`). Never progressive. |
| Chroma | 4:2:0 — sampling `2x2, 1x1, 1x1` |
| **Restart interval** | **`DRI` = 1 MCU** — a restart marker after *every* macroblock |
| Component IDs | `0, 1, 2` (not the JFIF-usual `1, 2, 3`) |
| Huffman | Standard tables, 12 DC / 162 AC codes each |

At 1920x1080 that restart interval produces **8159 restart markers** — one
between every pair of the 120 x 68 MCUs. A decoder that wants to work on MCUs
independently needs them.

**Symptom when the JPEG is wrong:** the output scans out **solid green**.
An all-zero YUV buffer converts to green (Y=0, U=0, V=0 → R 0, G ~135, B 0),
so green means "modeset fine, buffer never written" — the adapter rejected the
frame silently. There is no error returned on the bulk endpoint.

### **NEW** (16 Dec 2026) — raw pixels can be written straight to a framebuffer

The video path does not require JPEG at all. A select-session packet whose
destination address is a **framebuffer plane address** (instead of the staging
ring) DMA-copies its payload there verbatim. No 48-byte video header is sent.

| Plane | Destination | Payload |
|---|---|---|
| Luma | luma address, e.g. `0x00000030` | `width * align16(height)` bytes, one Y per pixel |
| Chroma | luma + `width * align16(height)` | `width * height / 2` bytes, interleaved U,V (NV12) |

Verified on hardware on **both HDMI outputs**: solid magenta (`Y=105 U=212
V=235`) and solid blue (`Y=29 U=255 V=107`) filled the screen for the duration
of the hold, then a normal JPEG restored the test pattern. Writing all three
buffers of an output works the same way.

This is the design decision the kernel-driver question hung on: **no in-kernel
JPEG encoder is needed**. Raw planes are exactly what a DRM driver produces
from its framebuffer anyway. `t6poc/rawpixel_probe.py` is the test.


## 5. Interrupt endpoint — hotplug

64-byte packets on `0x83`.

- Byte 0 bit `0x04` marks a video/display event. Byte 19 flags say what:
  - `0x04` = frame displayed. The fence ID from the flip header is echoed at
    offset 12 (u32). There is no readback register for the scanned buffer:
    the driver knows it from the flip commands it sent, and the flip-done
    event confirms completion.
  - `0x01` / `0x02` = monitor connection changed on output 0 / 1 (these are
    the bits at offset 16 bit 24 / bit 25 from the earlier notes).
  - `0x10` = redraw request (seen in vendor code).
- Byte 0 `0x20` = current-state event around startup/hotplug; offset 32 bit 25
  = connector 0 present, bit 26 = connector 1 present.
- Type `0x80` = firmware update progress.

A driver should watch this rather than polling `0xc0,0x87`.

The flip command (48-byte header, command `3` = output 0 / `4` = output 1,
data length 0 for a data-less flip) carries the target format (6 = NV12),
pitch, Y/UV plane addresses and a fence ID; the scanout switches to those
planes when the header arrives. Writing into a hidden slot and flipping to it
is tear-free. Sources: mct-linux `protocol-t6.md`, nvaert1986
`trigger6_drv.c` / `trigger6.h`.

---

## 6. Open questions

**Resolved since the first draft** (all three confirmed on hardware — a frame
now lights up either HDMI port):

- ~~Video header bytes 20–27.~~ Per-output framebuffer plane addresses.
- ~~Header bytes 16–19.~~ Both are width.
- ~~Output routing in the bulk path.~~ Packet type plus destination address.

Still open:

1. ~~Framebuffer allocation policy.~~ **Resolved 24 Dec 2026:** derived from
   VRAM size (`0xc0 0x88`) and mode-table width (see "Framebuffer bases"
   above and `t6_vram_layout()`); it reproduces the captured bases exactly.
   Which buffer is scanned also has no readback register — **resolved 24 Dec
   2026** by tracking flips and the fence echoed in the flip-done event
   (interrupt endpoint 0x83).
2. **The variant header form.** Third pointer at offset 28, `0x06` at offset 32.
   Seen only on 4K frames around a mode change.
3. ~~Packet type 7.~~ **Resolved 22 Dec 2026:** partial JPEG updates (region
   dimensions at offsets 16/18, plane addresses at 24/28, `0x0d` at offset 36).
4. **`0x40,0x23`, `0x40,0x30`, `0x40,0x31`, `0xc0,0xa1`–`0xc0,0xa5`, `0xc0,0xcc`.**
   Still opaque. Replayed verbatim.
5. ~~Gamma channel encoding.~~ **Resolved 22 Dec 2026:** `0x0100` = blue,
   `0x0200` = green, `0x0400` = red. Zeroing one channel at a time gave
   yellow, magenta and cyan.

Mode tables are read with `0xc0 0x89`, `wValue` = output, `wIndex` = byte
offset, 512-byte chunks (32-byte timing entries: pixel clock, refresh, htotal,
hdisplay, ..., vtotal, vdisplay, ...). The device information block
(`0xc0 0xB3`, 112 bytes, starts with `DISP`) reports per-output presence and
mode-table entry counts at offset 88 + 4 * output. Credit: mct-linux
`protocol-t6.md`, nvaert1986 `trigger6_drv.c`.

## 7. Toward a kernel DRM driver

A **Trigger 5** DRM driver was posted to LKML on **10 Sep 2026** by Ho Jie Feng
("drm/trigger5: Add MCT Trigger 5 USB display driver"). It uses GEM SHMEM
helpers, atomic modesetting, shadow-plane helpers and
`drm_plane_enable_fb_damage_clips`.

Wrong chip generation, but the right skeleton: connector detection, EDID
retrieval, modesetting and USB framebuffer updates are all structured the same
way. A `trigger6` driver would differ mainly in the mode struct, the PLL config,
and JPEG rather than Trigger 5's custom compression — meaning it needs an
in-kernel JPEG encoder, which is the real design question. Trigger 5's
compression is simpler to do in kernel; Trigger 6 wanting whole JPEG files is
awkward there.

That is the decision to make before writing kernel code, and the userspace PoC
is the cheap way to measure it: if JPEG encoding at 1080p60 is too expensive in
userspace, it will not get cheaper in kernel.
