#!/usr/bin/env python3
"""Drive both HDMI outputs at once and measure shared throughput.

The outputs share video RAM and the single USB bulk endpoint, and this has
never been tested live.  Sets the same mode on both, then alternates frames
between them, reporting frames/s and any USB error.

    python3 dual_output_probe.py             # 200 frames, green + blue
    python3 dual_output_probe.py -n 400
"""

import argparse
import sys
import time

from t6poc import Trigger6, encode_jpeg, pick_mode, solid_color


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("-n", "--frames", type=int, default=200,
                   help="total frames, alternating outputs (default 200)")
    p.add_argument("--hold", type=float, default=5.0)
    p.add_argument("--max-chunk", type=int, default=102400)
    p.add_argument("-v", "--verbose", action="store_true")
    args = p.parse_args(argv)

    dev = Trigger6(verbose=args.verbose)
    dev.max_chunk = args.max_chunk
    dev.open()
    try:
        modes = dev.modes(0)
        edid = dev.edid(0)
        mode, why = pick_mode(modes, None, edid)
        size = (mode.h_active, mode.v_active)
        print(f"Mode: {mode}   ({why})")

        dev.init(0)
        # The Windows driver never sets a mode on an enabled output. Doing so
        # while the other output is live makes both signals blink. Measured on
        # hardware 16 Dec 2026: this order gives steady output on both.
        for out in (0, 1):
            dev.set_output_enabled(out, False)
        time.sleep(0.2)
        for out in (0, 1):
            dev.set_mode(out, mode)
        for out in (0, 1):
            dev.set_output_enabled(out, True)
        time.sleep(0.3)
        for out in (0, 1):
            dev.load_identity_gamma(out)

        colours = {0: (0, 255, 0), 1: (0, 0, 255)}   # green / blue
        jpegs = {o: encode_jpeg(solid_color(size, c), size)
                 for o, c in colours.items()}
        print(f"JPEG sizes: output 0 {len(jpegs[0])} B, "
              f"output 1 {len(jpegs[1])} B")

        t0 = time.perf_counter()
        for i in range(args.frames):
            out = i % 2
            dev.send_frame(jpegs[out], output=out, size=size)
        wall = time.perf_counter() - t0
        print(f"{args.frames} frames in {wall:.2f}s -> "
              f"{args.frames / wall:.1f} fps total, "
              f"{args.frames / wall / 2:.1f} fps per output")
        print("Both outputs should be solid: output 0 green, output 1 blue.")
        if args.hold:
            time.sleep(args.hold)

        # Leave something recognisable on both.
        for out in (0, 1):
            dev.send_frame(jpegs[out], output=out, size=size)
        print("Done.")
    except Exception as exc:
        name = type(exc).__name__
        if "USBTimeout" in name or "USBError" in name:
            print(f"\nUSB error: {exc}", file=sys.stderr)
            print("The adapter may be wedged: unplug/replug or run "
                  "'python3 t6poc.py reset'.", file=sys.stderr)
            return 2
        raise
    finally:
        dev.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
