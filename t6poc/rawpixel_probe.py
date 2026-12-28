#!/usr/bin/env python3
"""Probe whether raw pixels can be DMA'd straight to a framebuffer.

The PoC always sends a complete JPEG, which the adapter's decoder converts into
NV12 planes inside video RAM.  If the device instead accepts raw YUV written
directly to a framebuffer address, a kernel driver needs no JPEG encoder at all
- that is the design question this script answers.

It sets a mode, then for every framebuffer of one output writes:
  - a solid luma plane to the luma address
  - a solid interleaved UV plane to the chroma address
using the same 32-byte select-session packet as the video path, but with the
framebuffer address as the destination instead of the staging ring.

Then it restores the screen with a normal JPEG frame.

    python3 rawpixel_probe.py -o 0            # magenta by default
    python3 rawpixel_probe.py -o 1 -c 00FF00  # solid green
    python3 rawpixel_probe.py --dry-run -v    # print, touch nothing
"""

import argparse
import struct
import sys
import time

from t6poc import (OUTPUT_FB_BASES, SESSION_VIDEO, Trigger6, align16,
                   encode_jpeg, framebuffer_pair, make_test_pattern, pick_mode)


def rgb_to_yuv(r, g, b):
    """BT.601 full-range RGB -> (Y, U, V), clamped."""
    y = 0.299 * r + 0.587 * g + 0.114 * b
    u = -0.169 * r - 0.331 * g + 0.500 * b + 128
    v = 0.500 * r - 0.419 * g - 0.081 * b + 128
    clamp = lambda n: max(0, min(255, int(round(n))))
    return clamp(y), clamp(u), clamp(v)


def write_at(dev, addr, data):
    """Bulk-write `data` to `addr` with select-session packets, no video header."""
    total = len(data)
    written = 0
    while written < total:
        chunk = data[written:written + dev.max_chunk]
        more = 1 if written + len(chunk) < total else 0
        select = struct.pack("<IIIIIIII", SESSION_VIDEO, total, addr,
                             len(chunk), written, more, 0, 0)
        dev.bulk_out(select)
        dev.bulk_out(chunk)
        written += len(chunk)


def parse_color(text):
    t = text.lstrip("#")
    if len(t) != 6:
        raise argparse.ArgumentTypeError("colour must be RRGGBB hex")
    return tuple(int(t[i:i + 2], 16) for i in (0, 2, 4))


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("-o", "--output", type=int, default=0, choices=(0, 1))
    p.add_argument("-m", "--mode", default=None, help="force a mode, e.g. 1920x1080@60")
    p.add_argument("-c", "--color", type=parse_color, default=(255, 0, 255),
                   help="solid colour, RRGGBB (default magenta)")
    p.add_argument("--hold", type=float, default=5.0,
                   help="seconds to leave the raw image up (default 5)")
    p.add_argument("--no-restore", action="store_true",
                   help="do not re-send a JPEG afterwards")
    p.add_argument("--no-setup", action="store_true",
                   help="skip init/modeset/enable; just write raw planes")
    p.add_argument("--size", default=None, metavar="WxH",
                   help="frame size for --no-setup (default 1920x1080)")
    p.add_argument("--max-chunk", type=int, default=102400)
    p.add_argument("-n", "--dry-run", action="store_true")
    p.add_argument("-v", "--verbose", action="store_true")
    args = p.parse_args(argv)

    want = None
    if args.mode:
        body, _, rate = args.mode.partition("@")
        w, _, h = body.lower().partition("x")
        want = (int(w), int(h), int(rate) if rate else None)

    dev = Trigger6(dry_run=args.dry_run, verbose=args.verbose)
    dev.max_chunk = args.max_chunk
    if not args.dry_run:
        dev.open()
    try:
        if not args.dry_run and not dev.connected(args.output):
            raise SystemExit(f"Output {args.output} reports no monitor connected.")

        edid = dev.edid(args.output) if not args.dry_run else b""
        modes = dev.modes(args.output)
        mode, why = pick_mode(modes, want, edid)
        width, height = mode.h_active, mode.v_active
        print(f"Mode: {mode}   ({why})")

        if args.no_setup:
            if args.size:
                width, height = (int(n) for n in args.size.lower().split("x"))
            print("--no-setup: writing raw planes only")
        else:
            dev.init(args.output)
            dev.set_mode(args.output, mode)
            dev.set_output_enabled(args.output, True)
            time.sleep(0.2)
            dev.load_identity_gamma(args.output)

        y, u, v = rgb_to_yuv(*args.color)
        luma_len = width * align16(height)
        chroma_len = width * height // 2
        luma = bytes([y]) * luma_len
        uv = bytes([u, v]) * (chroma_len // 2)
        print(f"Raw YUV: Y={y} U={u} V={v}  "
              f"(luma {luma_len} B, chroma {chroma_len} B)")

        for idx in range(len(OUTPUT_FB_BASES[args.output])):
            la, ca = framebuffer_pair(args.output, width, height, buffer_index=idx)
            print(f"  buffer {idx}: luma 0x{la:08x}  chroma 0x{ca:08x}")
            write_at(dev, la, luma)
            write_at(dev, ca, uv)

        print(f"Raw planes written. Look at output {args.output} now.")
        if args.hold:
            time.sleep(args.hold)

        if not args.no_restore:
            print("Restoring with a JPEG frame...")
            jpeg = encode_jpeg(make_test_pattern((width, height)), (width, height))
            for _ in range(len(OUTPUT_FB_BASES[args.output])):
                dev.send_frame(jpeg, output=args.output, size=(width, height))
            print("Restored.")
    except Exception as exc:
        name = type(exc).__name__
        if "USBTimeout" in name or "USBError" in name:
            print(f"\nUSB error: {exc}", file=sys.stderr)
            print("If this happened mid-write the adapter may be wedged: "
                  "unplug/replug or run 'python3 t6poc.py reset'.", file=sys.stderr)
            return 2
        raise
    finally:
        dev.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
