#!/usr/bin/env python3
"""Find out which gamma channel is R, G and B.

The driver writes a 256-entry ramp to each channel with wIndex 0x0100, 0x0200
and 0x0400 (assumed R, G, B from the bit positions, never tested).  This shows a
white frame, then zeroes one channel at a time.  Watch which colour disappears:

    channel 0x0100 killed -> if the screen turns cyan, 0x0100 is RED
    channel 0x0200 killed -> if the screen turns magenta, 0x0200 is GREEN
    channel 0x0400 killed -> if the screen turns yellow, 0x0400 is BLUE

    python3 gamma_probe.py -o 0
"""

import argparse
import time

from t6poc import (KNOWN_MODES, Mode, Trigger6, encode_jpeg, pick_mode,
                   solid_color)

CHANNELS = (0x0100, 0x0200, 0x0400)
ACTIVITY_BUSY = bytes.fromhex("01000000000000008025000000000200")
ACTIVITY_IDLE = bytes.fromhex("00000000000000008025000000000200")


def set_gamma(dev, out, ramps):
    dev.ctrl_out(0x24, 0, 0, ACTIVITY_BUSY)
    dev.ctrl_out(0x1C, out << 8, 0)
    for ch, ramp in zip(CHANNELS, ramps):
        dev.ctrl_out(0x1D, out << 8, ch, ramp)
    dev.ctrl_out(0x1C, (out << 8) | 0x02, 0)
    dev.ctrl_out(0x24, 0, 0, ACTIVITY_IDLE)


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("-o", "--output", type=int, default=0, choices=(0, 1))
    p.add_argument("-m", "--mode", default=None)
    p.add_argument("--hold", type=float, default=5.0,
                   help="seconds per channel (default 5)")
    p.add_argument("-n", "--dry-run", action="store_true")
    args = p.parse_args(argv)

    want = None
    if args.mode:
        body, _, rate = args.mode.partition("@")
        w, _, h = body.lower().partition("x")
        want = (int(w), int(h), int(rate) if rate else None)

    identity = bytes(range(256))
    black = bytes(256)

    dev = Trigger6(dry_run=args.dry_run)
    if not args.dry_run:
        dev.open()
    try:
        edid = dev.edid(args.output) if not args.dry_run else b""
        modes = dev.modes(args.output)
        if not modes:
            mode = Mode(KNOWN_MODES["1920x1080@60"])
            why = "fallback 1080p struct (chip table empty)"
        else:
            mode, why = pick_mode(modes, want, edid)
        print(f"Mode: {mode}   ({why})")
        size = (mode.h_active, mode.v_active)

        dev.init(args.output)
        dev.set_mode(args.output, mode)
        dev.set_output_enabled(args.output, True)
        time.sleep(0.2)
        set_gamma(dev, args.output, [identity] * 3)

        white = encode_jpeg(solid_color(size, (255, 255, 255)), size)
        for _ in range(3):
            dev.send_frame(white, output=args.output, size=size)
        print("White frame sent. Watching one channel at a time...\n")

        for i, ch in enumerate(CHANNELS):
            ramps = [black if j == i else identity for j in range(3)]
            set_gamma(dev, args.output, ramps)
            print(f"  channel 0x{ch:04x} zeroed - which colour vanished?",
                  flush=True)
            time.sleep(args.hold)

        set_gamma(dev, args.output, [identity] * 3)
        pattern = encode_jpeg(solid_color(size, (255, 255, 255)), size)
        for _ in range(3):
            dev.send_frame(pattern, output=args.output, size=size)
        print("\nGamma restored.")
    finally:
        dev.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
