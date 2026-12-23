# Trigger 6 (T6-688SL): gamma requests, output routing, JPEG constraints, and a correction

Hi — I've been working on a userspace proof-of-concept for a **j5create JUA365**
(T6-688SL, dual HDMI, `0711:5601`) on Linux, building on this repo's notes and
Wireshark dissector. It now lights up either HDMI output with a self-encoded
frame, so I can confirm most of this on hardware rather than only from a capture.

Everything below is either verified on my adapter or decoded from
`captures/trace-JUA365-20230820T2157-*.pcapng.gz` in this repo. I've marked
which is which. A patch against `doc/Protocol-T6.md` is attached / in the linked
branch if it's useful; happy to reshape it however you prefer.

Thanks for the notes and the dissector — the 32-byte mode struct in
`proto_t6.c` is what made the whole thing tractable.

---

## 1. Two undocumented control requests: gamma/LUT

Not in `doc/Protocol-T6.md` or `wireshark/proto_t6.c`.

* **`0x40, 0x1c`** — LUT control. `wValue = (output << 8) | op`, where op
  `0x00` begins an upload and `0x02` commits it. `wLength` 0.
* **`0x40, 0x1d`** — LUT data, 256 bytes. `wValue = output << 8`,
  `wIndex` is a channel bitmask: `0x0100`, `0x0200`, `0x0400`.

The Windows driver always writes the identity ramp `00 01 02 ... ff` to each of
the three channels. R/G/B is my assumption from the bit positions — I haven't
tested a non-identity ramp on one channel to confirm the order.

*Verified on hardware:* the sequence is part of my working bring-up.

## 2. `0x40, 0x23` is the read-modify-write partner of `0xc0, 0xa3`

The driver reads 40 bytes with `0xc0, 0xa3`, then writes them back with
`0x40, 0x23` with field 0 set to `3` and fields 2 and 3 set to `0x1f`,
everything else unchanged.

In the capture:

```
0xc0,0xa3 ->  ff 00 00 00  00 00 00 00  0f 00 00 00  0f 00 00 00  0f ...
0x40,0x23 <-  03 00 00 00  00 00 00 00  1f 00 00 00  1f 00 00 00  0f ...
```

I don't know what the fields mean.

## 3. Select-session: offset 20 is a fragment flag, not an output index

Currently documented as "Video output index?". In a three-chunk frame it reads
`1, 1, 0` — it tracks fragment position, clearing on the last chunk.

## 4. Correction: `0x00000030` is not an "uncompressed" address

The note at offset 8 reads:

> 0x00000030 for uncompressed, 0x03000000 for JPEG?
> Sending to 0x00000030 the address stays constant? But then it becomes 0x00c55590?

`0x00000030` and `0x00c55590` are two of **video output 0's three framebuffer
base addresses**. The "becomes" is the driver rotating buffers, not a mode
change. See below.

## 5. Output routing: packet type and framebuffer address

There is no output index in the bulk video path. Two things carry it, and in the
capture they agree on **all 102 frames**:

* **Video packet type** (offset 0): `3` → output 0, `4` → output 1.
  `7` is something else — small odd widths (32, 96, 224, 1728), no framebuffer
  address, possibly cursor or partial updates.
* **Destination addresses** at offsets 20 and 24, one set per output:

| Output | Framebuffer bases (rotated 0,1,2,0,1,2) |
|---|---|
| 0 | `0x00000030`, `0x00c55590`, `0x018aaaf0` |
| 1 | `0x02500430`, `0x029556f0`, `0x02daa9b0` |

The bases stayed fixed across mode changes — output 0 used the same base at
1080p and at 4K. They don't appear in any control response I could find, so they
look like driver-side allocation rather than something the device reports.

**The two addresses are the two planes of one frame:**

```
chroma - luma = width * align16(height)
```

`0x1fe000` at 1920x1080 (= 1920 × 1088), `0x7e9000` at 3840x2160. So the
decoder writes 4:2:0 semi-planar straight into video RAM.

*Verified on hardware:* setting packet type and the matching base is what makes
a frame appear on one port rather than the other. Getting it wrong puts the
image in the other port's memory.

## 6. Offsets 16 and 18 are both width

Currently "Height/width?" and "Width/height?". Both read `3840` on the 4K
frames, which rules out height. Ambiguous at 1080p because every frame there is
1920 wide.

## 7. JPEG payload constraints

The hardware decoder is strict, and this is not documented anywhere. The
Windows driver always sends:

* Baseline (`SOF0`), never progressive
* 4:2:0 (sampling factors 2x2, 1x1, 1x1)
* **A `DRI` marker with a restart interval of 1 MCU** — a restart marker after
  every macroblock, 8159 of them at 1920x1080
* Component IDs `0, 1, 2` rather than the JFIF-usual `1, 2, 3`
* Zero-padded to a 16-byte boundary

*Verified on hardware:* a valid baseline 4:2:0 JPEG **without** the restart
markers is rejected silently — no error on the bulk endpoint, framebuffer left
untouched. Since an all-zero YUV buffer converts to green, the symptom is a
**solid green screen**, which is easy to mistake for a failed modeset. Adding
`DRI = 1` was part of what made my own frames display.

I have not isolated which of the four properties is individually required; I
matched all of them at once.

## 8. The staging window is a ring and must wrap

The video destination address advances by the total session length per frame,
but it cannot run past the end of video RAM. On a JUA365 (58 MB) that gives:

```
0x03000000 .. 0x03a00000  =  0x00a00000  =  exactly 10 MB
```

*Verified on hardware:* streaming 113,664-byte frames fails on frame 93 with
`EIO` on the bulk endpoint. 93 × 113664 = 10,570,752, just over the 10,485,760
byte window. The write is rejected, not ignored — and the device then stops
answering control requests until it is reset.

The capture in this repo doesn't show the wrap because it only runs ~100 frames
at smaller sizes.

## 9. Transfer sizing, measured

At 1920x1080, by padding one JPEG to each target size so only the transfer
length varied:

* **102400 is not a device limit.** It's the largest the Windows driver sends,
  but a single bulk write of **229376 bytes (224 KB)** is accepted with no error
  and no slowdown.
* **Splitting costs nothing measurable.** One-chunk and two-chunk frames both
  timed 3.81 ms median across 65 sizes.
* **Steady-state cost is ~3.8 ms/frame, flat from 88 KB to 224 KB**, while
  throughput rises 24 → 60 MB/s. Time not scaling with bytes means that 3.8 ms
  is a fixed per-frame cost, not transfer time.
* **There's a warm-up regime.** The first ~15 frames of a fresh stream return in
  ~1 ms because the device's buffers are empty; times then rise, one frame
  stalls ~15 ms, and everything after sits at 3.8 ms. Short benchmarks measure
  the empty buffer rather than the device — I fooled myself with this twice.

## 10. Closing the PLL base-clock TODO

`proto_t6.c` has:

```c
/* TODO: Replace "40" with base clock MHz value based on parsed hardware
 * platform value (Lite: 48 MHz, Super Lite: 40 MHz). */
```

My JUA365 returns **1 ("Super Lite") from `0xc0, 0xb0` field 0**, so 40 MHz is
correct for this device. With that base, your formula reproduces **every one of
the 66 entries in the adapter's own mode table** (`0xc0, 0x89`) plus all three
modes the Windows driver set, to within **0.005%** — and the residual is the
vendor's rounding, not the formula. Worked example, 640x480@60:
`8c 00 | e8 03 | 14 | 00` → (20 + 0.140) × 40 × 1000 / 32 = 25175 kHz, exactly
the stated clock.

I don't have a "Lite" device to confirm the 48 MHz half.

Inverting it to solve for arbitrary timings also works — the Windows driver
synthesises modes the chip's table doesn't list (it sent a `3840x2160@30` struct
that isn't in the table, built from the monitor's EDID detailed timing), and a
solver reproduces valid PLL configs for every clock in the table.

---

## Still unknown, if anyone has a capture that would help

* **How the driver chooses the framebuffer base addresses.** I reuse the
  captured ones. The rule matters for other VRAM sizes, other resolutions, or
  more than one adapter.
* **Which of the three buffers the display engine is currently scanning.** I
  can't find a way to read it back, so I write all three.
* **Packet type 7.** Probably partial or cursor updates — that's the piece a
  DRM driver would most want, since it's what makes damage tracking possible.
* **The variant header form** — third pointer at offset 28, `0x06` at offset 32,
  on 6 of 102 frames around a mode change.
* **`0x40, 0x30`, `0x40, 0x31`, `0xc0, 0xa1`–`0xc0, 0xa5`, `0xc0, 0xcc`.**
  Still opaque; I replay them.
* **Gamma channel order** — `0x0100/0x0200/0x0400` assumed R/G/B, untested.

Happy to run experiments on the JUA365 if any of these would be useful to pin
down.
