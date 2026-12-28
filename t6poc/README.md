# Trigger 6 userspace proof-of-concept

Lights up a display on a **j5create JUA365** (MCT **T6-688SL**, dual HDMI, USB `0711:5601`)
from userspace on Linux. No kernel module.

Built from the protocol work in
[cyrozap/mct-usb-display-adapter-re](https://github.com/cyrozap/mct-usb-display-adapter-re),
plus new decoding of that project's JUA365 capture. See `PROTOCOL-NOTES.md`.

---

## Setup on Arch

```bash
sudo pacman -S python-pyusb python-pillow
```

Or in a venv:

```bash
python -m venv .venv && source .venv/bin/activate
pip install pyusb pillow
```

**Run without root** — create `/etc/udev/rules.d/99-mct-trigger6.rules`:

```
SUBSYSTEM=="usb", ATTR{idVendor}=="0711", ATTR{idProduct}=="5601", MODE="0666", TAG+="uaccess"
```

Then:

```bash
sudo udevadm control --reload-rules && sudo udevadm trigger
```

Unplug and replug the adapter.

---

## Use it

Start here. This touches no hardware and prints every byte it would send:

```bash
python3 t6poc.py show --dry-run --verbose
```

Then, with the adapter plugged in:

```bash
python3 t6poc.py info                    # adapter + monitor details
python3 t6poc.py list-modes              # the chip's own mode table
python3 t6poc.py show                    # colour-bar test pattern, output 0
python3 t6poc.py show -o 1               # the other HDMI port
python3 t6poc.py show -c 00FF00          # solid green
python3 t6poc.py show -i photo.jpg       # your own image
python3 t6poc.py show -m 1280x720@60     # force a mode
python3 t6poc.py off                     # blank the output
```

### The known-good path

If your own frame does not appear, try replaying the exact frame the Windows
driver sent — same header bytes, same JPEG:

```bash
python3 t6poc.py show --replay frame1-1920x1080.jpg -m 1920x1080@60 -o 1
```

**`--replay` only works on output 1.** The captured header carries output 1's
framebuffer addresses baked in. Normal (non-replay) runs build the header for
whichever output you ask for.

If **that** shows a picture but your own image does not, the problem is in the
JPEG encoding or the header fields, not in the modesetting. If neither works,
the problem is upstream of the framebuffer entirely.

### Raw pixels, no JPEG

The adapter also accepts raw NV12 planes written straight to a framebuffer
address, which is what a kernel DRM driver would produce anyway:

```bash
python3 rawpixel_probe.py -o 0              # solid magenta on output 0
python3 rawpixel_probe.py -o 1 -c 0000FF    # solid blue on output 1
```

It writes luma and chroma for all three buffers, holds for a few seconds, then
restores the colour-bar pattern with a normal JPEG. This is the test that
decided a kernel driver needs no in-kernel JPEG encoder.

---

## Verify before you plug anything in

```bash
git clone https://github.com/cyrozap/mct-usb-display-adapter-re
gunzip -c mct-usb-display-adapter-re/captures/trace-JUA365-*.pcapng.gz > jua365.pcapng
python3 verify_against_capture.py jua365.pcapng
```

This replays the Windows driver's own traffic against this code and checks that
the bytes we generate are identical. All eight sections pass as of this writing
(re-verified 16 Dec 2026).

The same thing via the Makefile in this directory:

```bash
make verify CAPTURE=jua365.pcapng
```

---

## If nothing lights up

Work down this list in order.

**A. USB timeout, or an I/O error, on the very first command?**
The adapter is **wedged**, not broken. A run that stopped in the middle of a
bulk transfer leaves the chip waiting for bytes that never arrive, and it stops
answering anything at all.

```bash
python3 t6poc.py reset      # or just unplug it and plug it back in
```

This is device state. Nothing you typed caused it and nothing in the code will
clear it.

**0. Is a monitor actually in the port you are testing?**
`-o 0` and `-o 1` are the adapter's two HDMI ports. Testing `-o 0` with the
cable in the other port gives a black screen for the obvious reason. Run
`python3 t6poc.py info` — it says which outputs have a monitor on them.

**1. Is the connector even detected?**
`python3 t6poc.py info` should say `connected` and print your monitor's name
from its EDID. If it says nothing is plugged in, the HDMI cable or the port
index is the problem, not the protocol.

**2. Does the monitor change state?**
Even a wrong image usually makes a monitor leave standby. If the monitor stays
asleep, modesetting failed — `0x40,0x12` or `0x40,0x03`. Try `--replay`.

**2a. Does the result change between identical runs?**
Then it is the framebuffer, not your bytes. Each output has **three** buffers
and the display engine scans one of them; nothing lets us read back which. The
Windows driver never sends a single frame — it cycles `0, 1, 2, 0, 1, 2`
without stopping.

This tool now writes the same frame to **all three** buffers, so whichever one
is live gets it. `--single-buffer` goes back to the old behaviour if you want
to see the difference, and `--buffer N` writes just one buffer.

**2a-bis. Half the picture pixelated, the rest fine?**
The staging ring was overwriting a framebuffer. Output 1's third buffer ends at
`0x030A5BB0` (1080p), past the old ring start `0x03000000`. The tool now starts
the ring after the last framebuffer automatically (`0x030B0000` at 1080p); use
`--staging-addr` to override it.

**2b. Is the screen solid GREEN?**
Green means the monitor is syncing and scanning out correctly, but the buffer
it is scanning is **all zeros** — an all-zero YUV buffer converts to green, not
black. So modesetting worked and the adapter never decoded your frame.

Almost always the JPEG. The T6's decoder wants a **restart marker after every
MCU** (`DRI` interval 1), which is what the Windows driver sends. That is the
default here; `--restart 0` turns it off if you want to confirm the difference.

**3. Does the monitor wake but show black?**
Modesetting worked; the frame went somewhere else. The output is selected by
the video header — packet type (`3` = HDMI 0, `4` = HDMI 1) **and** the
destination framebuffer addresses. Run with `--verbose` and check the first
bulk write: byte 0 should be `03` for output 0 and `04` for output 1.

A frame built for the wrong output lands in the other port's video RAM, so the
port you are watching stays black while the other one would show the picture.

**4. USB errors on the bulk write?**
Check `dmesg`. A stall usually means the select-session packet and the payload
got out of step. Every payload write must be immediately preceded by its own
32-byte select packet.

**5. Nothing at all, no errors?**
Run with `--verbose` and compare the printed transfers against
`PROTOCOL-NOTES.md`.

---

## What this is not

This is a **proof-of-concept**, not a driver. It pushes single JPEG frames.
There is no damage tracking, no cursor, no audio, no compositor integration.
Those come with the kernel DRM driver, if you decide to go that way — see the
last section of `PROTOCOL-NOTES.md`.
