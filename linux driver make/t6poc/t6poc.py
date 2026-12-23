#!/usr/bin/env python3
"""
t6poc.py - userspace proof-of-concept for MCT "Trigger 6" USB display adapters.

Target hardware: j5create JUA365 (MCT T6-688SL, dual HDMI), USB ID 0711:5601.

Protocol facts used here were decoded from the packet capture in
cyrozap/mct-usb-display-adapter-re (captures/trace-JUA365-20230820T2157...) plus
that project's Wireshark dissector. See PROTOCOL-NOTES.md.

Requires: pyusb, Pillow.

    pip install pyusb pillow

Run as root, or install the udev rule in README.md first.
"""

import argparse
import io
import struct
import sys
import time

VID = 0x0711
PID = 0x5601

# ---------------------------------------------------------------- control reqs
# bmRequestType 0x40 = vendor, host->device.  0xc0 = vendor, device->host.
OUT = 0x40
IN = 0xC0

REQ_SET_OUTPUT_STATE = 0x03  # wValue=output, wIndex=0 disable / 1 enable
REQ_SET_VIDEO_MODE = 0x12    # wValue=output, 32-byte mode struct
REQ_GAMMA_CTL = 0x1C         # wValue=(output<<8)|op     (op 0x00 begin, 0x02 commit)
REQ_GAMMA_DATA = 0x1D        # wValue=(output<<8), wIndex=channel, 256 bytes
REQ_UNK_23 = 0x23            # 40 bytes, sent once at init
REQ_ACTIVITY = 0x24          # 16 bytes, "busy/idle" hint around mode changes
REQ_UNK_31 = 0x31            # no data, sent once at init

REQ_GET_EDID = 0x80          # wValue=byte offset, wIndex=output, 128 bytes
REQ_GET_CONNECTED = 0x87     # wValue=output, 1 byte: 0 no, 1 yes
REQ_GET_VRAM_MB = 0x88       # 1 byte
REQ_GET_MODES = 0x89         # wValue=output, wIndex=byte offset, 512 bytes
REQ_GET_INFO = 0xB0          # wIndex=field number

GAMMA_CHANNELS = (0x0100, 0x0200, 0x0400)  # R, G, B (order inferred)

# Mode structs the Windows driver actually sent to a JUA365, byte for byte.
# Used for --dry-run and as a sanity reference; at runtime we read the real
# table off the chip with 0xc0,0x89 instead.
KNOWN_MODES = {
    "1920x1080@60": bytes.fromhex(
        "144402003c0098088007d8072c00650438043c040500bb02e8031d0101010000"),
    "3840x2160@30": bytes.fromhex(
        "288804001e003011000fb00f5800ca08700878080a00bb02e8031d0301010000"),
}

# 0x40,0x24 payloads seen in the capture, verbatim.
ACTIVITY_BUSY = bytes.fromhex("01000000000000008025000000000200")
ACTIVITY_IDLE = bytes.fromhex("00000000000000008025000000000200")
# 0x40,0x23 payload seen once at init, verbatim.
INIT_23 = bytes.fromhex(
    "03000000000000001f0000001f0000000f0000000f0000000f0000000f0000000f0000000f000000"
)

# ------------------------------------------------------------------ bulk / video
EP_BULK_OUT = 0x02
EP_BULK_IN = 0x81
EP_INT_IN = 0x83

SESSION_VIDEO = 0
SESSION_AUDIO = 3
SESSION_FIRMWARE = 5

VIDEO_BASE_ADDR = 0x03000000  # JPEG staging window, start of the ring
MAX_CHUNK = 102400            # largest single bulk write seen in the capture

# The JPEG staging window is a RING that runs from VIDEO_BASE_ADDR to the end
# of video RAM.  On a JUA365 that is 58 MB total, so the ring is
# 0x3A00000 - 0x3000000 = 0x A00000 = exactly 10 MB.  Walking past the end of
# video RAM makes the bulk endpoint fail with an I/O error, so the address has
# to wrap.  Computed from the reported RAM size at open time; this is the
# fallback if that read fails.
VIDEO_RING_SIZE_FALLBACK = 0x00A00000

# The vendor's init sequence, in the exact order the Windows driver issues it
# before touching any display.  The reads are NOT decorative: 0x40,0x23 is a
# read-modify-write partner of 0xc0,0xa3, and the device may well expect the
# queries that arm it.  ("in", bRequest, wValue, wIndex, wLength).
INIT_READS_BEFORE_23 = [
    (0xB0, 0x0000, 0x0001, 4),    # boot code version
    (0xB0, 0x0000, 0x0002, 4),    # image code version
    (0xB0, 0x0000, 0x0004, 4),    # vendor command version
    (0xB0, 0x0000, 0x0000, 4),    # hardware platform
    (0xB0, 0x0000, 0x0005, 8),    # serial number
    (0xB4, 0x0000, 0x0000, 4),
    (0xB0, 0x0000, 0x0003, 16),   # project code
    (0xB1, 0x0000, 0x0000, 132),  # video session info
    (0xCC, 0x0001, 0x0000, 104),
    (0xB1, 0x0000, 0x0000, 132),
    (0xB1, 0x0000, 0x0003, 132),  # audio session info
    (0xA1, 0x0000, 0x0000, 16),
    (0xA4, 0x0000, 0x0000, 16),
    (0xA1, 0x0000, 0x0001, 16),
    (0xA5, 0x0000, 0x0000, 32),
    (0xA2, 0x0000, 0x0000, 16),
    (0xA3, 0x0000, 0x0000, 40),   # <- 0x40,0x23 writes a modified copy of this
]
INIT_READS_AFTER_23 = [
    (0xB3, 0x0000, 0x0000, 112),  # DISP data
    (0x88, 0x0000, 0x0000, 1),    # video RAM size
]

# The 48-byte video packet header, exactly as the Windows driver sent frame #1.
# NOTE: that frame went to OUTPUT 1, and bytes 20..27 carry output 1's
# framebuffer addresses - so --replay only lights up output 1.
FRAME1_HEADER = bytes.fromhex(
    "04000000" "b0070100" "01000000" "06000000"
    "80078007" "30045002" "30e46f02" "00000000"
    "0d000000" "00000000" "00000000" "00000000"
)

# Framebuffer base addresses inside the adapter's own video RAM, per output.
#
# This is what routes a frame to one HDMI port rather than the other.  There is
# no output index anywhere in the bulk video path - the destination addresses in
# the header ARE the routing.  The Windows driver allocated three buffers per
# output and rotated through them; the bases stayed fixed across mode changes
# (output 0 used the same base at 1080p and at 4K).
#
# These addresses are NOT reported by any control request - they are the
# Windows driver's own allocation policy inside the 58 MB of video RAM.  We
# reuse its layout because the hardware demonstrably accepts it.
OUTPUT_FB_BASES = {
    0: (0x00000030, 0x00C55590, 0x018AAAF0),
    1: (0x02500430, 0x029556F0, 0x02DAA9B0),
}


def align16(n):
    return (n + 15) & ~15


def framebuffer_pair(output, width, height, buffer_index=0):
    """(luma_addr, chroma_addr) for one frame on one output.

    The gap between the two is width * align16(height) in every captured frame:
    1920x1080 -> 0x1FE000 (1920*1088), 3840x2160 -> 0x7E9000 (3840*2160).  That
    is a luma plane followed by a chroma plane - the JPEG decoder writes 4:2:0
    semi-planar into video RAM.
    """
    bases = OUTPUT_FB_BASES[output]
    a = bases[buffer_index % len(bases)]
    return a, a + width * align16(height)

# ----------------------------------------------------------------- mode struct
MODE_STRUCT = struct.Struct("<I HHHHH HHHH 6s BBBB")
assert MODE_STRUCT.size == 32

# Base clock depends on the "Hardware Platform" field from 0xc0,0xb0 wIndex=0:
#   0 = "Lite"       -> 48 MHz
#   1 = "Super Lite" -> 40 MHz   (the JUA365 reports 1)
BASE_CLOCK_MHZ = {0: 48.0, 1: 40.0}


def pll_decode(pll6, base_mhz=40.0):
    """Pixel clock in kHz from the 6-byte PLL config.

    Verified against all 66 entries of a JUA365's own mode table: the formula
    reproduces every stated pixel clock to within 0.004%.

        f_kHz = (idiv + fnum/fden) * base_MHz * mul * 1000 / 32
        mul   = 4 if bit0 else 1, doubled if bit1
    """
    fnum, fden, idiv, mulb = struct.unpack("<HHBB", pll6)
    mul = (4 if mulb & 0x01 else 1) * (2 if mulb & 0x02 else 1)
    if fden == 0:
        return 0.0
    return (fnum + fden * idiv) * mul * base_mhz / 32.0


def pll_solve(target_khz, base_mhz=40.0, fden=1000):
    """Inverse of pll_decode: pick fnum/fden/idiv/mul for a target pixel clock.

    Returns (pll6_bytes, achieved_khz). Experimental - the chip's own table is
    always the safer source when it already lists the mode you want.
    """
    # Every idiv the vendor's own table uses falls in this window, so prefer a
    # solution that lands inside it and only fall back outside if forced.
    PREFERRED_IDIV = range(16, 64)

    candidates = []
    for mulb, mul in ((0x03, 8), (0x01, 4), (0x02, 2), (0x00, 1)):
        # target = (fnum + fden*idiv) * mul * base / 32
        units = target_khz * 32.0 / (mul * base_mhz)   # == fnum + fden*idiv
        if units <= 0:
            continue
        idiv = int(units // fden)
        fnum = int(round(units - fden * idiv))
        if fnum >= fden:
            idiv, fnum = idiv + 1, fnum - fden
        if not (0 <= idiv <= 255 and 0 <= fnum <= 0xFFFF):
            continue
        pll = struct.pack("<HHBB", fnum, fden, idiv, mulb)
        got = pll_decode(pll, base_mhz)
        candidates.append((0 if idiv in PREFERRED_IDIV else 1,
                           abs(got - target_khz), pll, got))
    if not candidates:
        raise ValueError(f"cannot realise {target_khz} kHz with a {base_mhz} MHz base")
    candidates.sort(key=lambda c: (c[0], c[1]))
    return candidates[0][2], candidates[0][3]


class Mode:
    __slots__ = ("raw", "pixel_clk_khz", "refresh_hz", "h_total", "h_active",
                 "h_active_fp", "h_sync", "v_total", "v_active", "v_active_fp",
                 "v_sync", "pll", "h_pol", "v_pol", "reduced_blanking", "flags")

    def __init__(self, raw):
        if len(raw) != 32:
            raise ValueError("mode struct must be 32 bytes")
        self.raw = bytes(raw)
        (self.pixel_clk_khz, self.refresh_hz, self.h_total, self.h_active,
         self.h_active_fp, self.h_sync, self.v_total, self.v_active,
         self.v_active_fp, self.v_sync, self.pll, self.h_pol, self.v_pol,
         self.reduced_blanking, self.flags) = MODE_STRUCT.unpack(self.raw)

    @property
    def blank(self):
        return self.raw == b"\x00" * 32

    def actual_clock_khz(self, base_mhz=40.0):
        return pll_decode(self.pll, base_mhz)

    @classmethod
    def build(cls, h_active, v_active, refresh_hz, pixel_clk_khz,
              h_total, h_active_fp, h_sync, v_total, v_active_fp, v_sync,
              h_pol=1, v_pol=1, reduced_blanking=0, flags=0, base_mhz=40.0):
        """Synthesise a mode struct for timings the chip's table doesn't list.

        This is how the Windows driver produced 3840x2160@30 for a 4K panel:
        that struct is NOT in the table the chip reports, so the driver built
        it from the monitor's EDID detailed timing plus a solved PLL config.
        """
        pll, _got = pll_solve(pixel_clk_khz, base_mhz)
        raw = MODE_STRUCT.pack(int(pixel_clk_khz), refresh_hz, h_total, h_active,
                               h_active_fp, h_sync, v_total, v_active,
                               v_active_fp, v_sync, pll, h_pol, v_pol,
                               reduced_blanking, flags)
        return cls(raw)

    def __str__(self):
        return (f"{self.h_active}x{self.v_active}@{self.refresh_hz}Hz "
                f"({self.pixel_clk_khz/1000:.3f} MHz"
                f"{', reduced blanking' if self.reduced_blanking else ''})")

    def detail(self):
        return (f"{self}\n"
                f"      H: total {self.h_total}  active {self.h_active}  "
                f"+front porch {self.h_active_fp}  sync {self.h_sync}  "
                f"pol {'+' if self.h_pol else '-'}\n"
                f"      V: total {self.v_total}  active {self.v_active}  "
                f"+front porch {self.v_active_fp}  sync {self.v_sync}  "
                f"pol {'+' if self.v_pol else '-'}\n"
                f"      PLL {self.pll.hex()}  flags 0x{self.flags:02x}")


# --------------------------------------------------------------------- device
class Trigger6:
    def __init__(self, dry_run=False, verbose=False):
        self.dry_run = dry_run
        self.verbose = verbose
        self.dev = None
        self._video_addr = VIDEO_BASE_ADDR
        self._ring_start = VIDEO_BASE_ADDR
        self._ring_end = VIDEO_BASE_ADDR + VIDEO_RING_SIZE_FALLBACK
        self._staging_auto = True
        self._overlap_warned = False
        self._seq = 1
        self._buffer_index = 0
        self.forced_buffer = None
        self._ring_size = VIDEO_RING_SIZE_FALLBACK
        self.max_chunk = MAX_CHUNK

    # -- plumbing ---------------------------------------------------------
    def open(self):
        import usb.core
        import usb.util
        self.usb_util = usb.util
        self.dev = usb.core.find(idVendor=VID, idProduct=PID)
        if self.dev is None:
            raise SystemExit(
                f"No device {VID:04x}:{PID:04x} found. Is the adapter plugged in?")
        try:
            if self.dev.is_kernel_driver_active(0):
                self.dev.detach_kernel_driver(0)
        except (NotImplementedError, Exception):
            pass
        self.dev.set_configuration()
        usb.util.claim_interface(self.dev, 0)
        return self

    def close(self):
        if self.dev is not None:
            try:
                self.usb_util.release_interface(self.dev, 0)
                self.usb_util.dispose_resources(self.dev)
            except Exception:
                pass

    def _log(self, text):
        if self.verbose or self.dry_run:
            print(text)

    def ctrl_out(self, request, wValue=0, wIndex=0, data=b""):
        self._log(f"  CTRL OUT 0x40,0x{request:02x} wValue=0x{wValue:04x} "
                  f"wIndex=0x{wIndex:04x} len={len(data)}"
                  + (f"\n           {data.hex(' ')}" if data and self.verbose else ""))
        if self.dry_run:
            return
        self.dev.ctrl_transfer(OUT, request, wValue, wIndex, data, timeout=2000)

    def ctrl_in(self, request, wValue=0, wIndex=0, length=1):
        self._log(f"  CTRL IN  0xc0,0x{request:02x} wValue=0x{wValue:04x} "
                  f"wIndex=0x{wIndex:04x} len={length}")
        if self.dry_run:
            return bytes(length)
        return bytes(self.dev.ctrl_transfer(IN, request, wValue, wIndex, length,
                                           timeout=2000))

    def bulk_out(self, data):
        self._log(f"  BULK OUT {len(data)} bytes: {data[:32].hex(' ')}"
                  + (" ..." if len(data) > 32 else ""))
        if self.dry_run:
            return
        self.dev.write(EP_BULK_OUT, data, timeout=5000)

    # -- queries ----------------------------------------------------------
    def info(self):
        fields = {}
        for idx, name, size in ((0, "hardware_platform", 4), (1, "boot_code_version", 4),
                                (2, "image_code_version", 4), (3, "project_code", 16),
                                (4, "vendor_command_version", 4), (5, "serial_number", 8)):
            try:
                raw = self.ctrl_in(REQ_GET_INFO, 0, idx, size)
            except Exception as exc:
                fields[name] = f"<error: {exc}>"
                continue
            if name == "project_code":
                fields[name] = raw.split(b"\0")[0].decode("ascii", "replace")
            elif size == 4:
                fields[name] = struct.unpack("<I", raw)[0]
            else:
                fields[name] = raw.hex()
        return fields

    def vram_mb(self):
        return self.ctrl_in(REQ_GET_VRAM_MB, 0, 0, 1)[0]

    def connected(self, output):
        return bool(self.ctrl_in(REQ_GET_CONNECTED, output, 0, 1)[0])

    def edid(self, output, blocks=2):
        data = b""
        for i in range(blocks):
            try:
                data += self.ctrl_in(REQ_GET_EDID, i * 128, output, 128)
            except Exception:
                break
        return data

    def modes(self, output=0, max_bytes=4096):
        if self.dry_run:
            return [Mode(raw) for raw in KNOWN_MODES.values()]
        out = []
        offset = 0
        while offset < max_bytes:
            chunk = self.ctrl_in(REQ_GET_MODES, output, offset, 512)
            if not chunk or chunk == b"\0" * len(chunk):
                break
            for i in range(0, len(chunk) - 31, 32):
                m = Mode(chunk[i:i + 32])
                if m.blank or m.h_active == 0:
                    return out
                out.append(m)
            offset += 512
        return out

    # -- modesetting ------------------------------------------------------
    def init(self, output):
        """Replay the vendor's full 23-step init, in order, reads included.

        Skipping the reads was a guess on my part; the Windows driver never
        does.  0x40,0x23 in particular is written straight after reading
        0xc0,0xa3, and its payload is that response with a few fields changed -
        so issuing the write without the read is not the same operation.
        """
        self._log("[init] replaying the vendor init sequence")
        a3 = None
        for req, wv, wi, wl in INIT_READS_BEFORE_23:
            try:
                data = self.ctrl_in(req, wv, wi, wl)
                if req == 0xA3:
                    a3 = data
            except Exception as exc:
                self._log(f"    (0x{req:02x} read failed: {exc})")

        payload = INIT_23
        if a3 and len(a3) == 40:
            # Same transform the Windows driver applied to the 0xc0,0xa3
            # response: field 0 -> 3, fields 2 and 3 -> 0x1f, rest untouched.
            fields = list(struct.unpack("<10I", a3))
            fields[0] = 3
            fields[2] = 0x1F
            fields[3] = 0x1F
            payload = struct.pack("<10I", *fields)
        self.ctrl_out(REQ_UNK_23, 0, 0, payload)

        for req, wv, wi, wl in INIT_READS_AFTER_23:
            try:
                data = self.ctrl_in(req, wv, wi, wl)
                if req == 0x88 and data:
                    self._set_ring_from_vram(data[0])
            except Exception as exc:
                self._log(f"    (0x{req:02x} read failed: {exc})")

        # The driver arms BOTH outputs here, not just the one being used.
        self.ctrl_out(REQ_GAMMA_CTL, 0x0000, 0)
        self.ctrl_out(REQ_GAMMA_CTL, 0x0100, 0)
        self.ctrl_out(REQ_UNK_31, 0, 0)

    def _set_ring_from_vram(self, vram_mb):
        """The JPEG staging ring runs from VIDEO_BASE_ADDR to the end of RAM."""
        end = vram_mb * 1024 * 1024
        if end > VIDEO_BASE_ADDR:
            self._ring_end = end
            self._ring_size = end - VIDEO_BASE_ADDR
            self._log(f"    video RAM {vram_mb} MB -> staging ring "
                      f"0x{VIDEO_BASE_ADDR:08x}..0x{end:08x} "
                      f"({self._ring_size/1e6:.1f} MB)")

    @staticmethod
    def _framebuffer_end(output, size):
        """Last byte used by the highest framebuffer of one output.

        Luma plane is width * align16(height); the NV12 chroma plane after it
        is width * height / 2 bytes.
        """
        width, height = size
        bases = OUTPUT_FB_BASES[output]
        _luma, chroma = framebuffer_pair(output, width, height,
                                        buffer_index=len(bases) - 1)
        return chroma + (width * height) // 2

    def _ensure_staging_base(self, size):
        """Keep the staging ring from overwriting a framebuffer.

        On a JUA365 output 1's third buffer ends at 0x030A5BB0 (1080p), past
        the documented ring start 0x03000000.  Writing JPEGs at the ring start
        then clobbers the bottom of that buffer, which scans out as a
        half-pixelated image.  Starting the ring after the last framebuffer
        fixes it (verified on hardware 16 Dec 2026).
        """
        if not self._staging_auto:
            return
        if size is None:
            size = (1920, 1080)
        max_end = max(self._framebuffer_end(o, size) for o in OUTPUT_FB_BASES)
        safe = (max_end + 0xFFFF) & ~0xFFFF
        if safe <= self._ring_start:
            return
        if safe < self._ring_end:
            self._ring_start = safe
            if self._video_addr < safe:
                self._video_addr = safe
            self._log(f"[ring] staging starts at 0x{safe:08x}, past the "
                      f"framebuffers (end 0x{max_end:08x})")
        elif not self._overlap_warned:
            print(f"Warning: framebuffers end at 0x{max_end:08x}, with no room "
                  f"left before the staging end 0x{self._ring_end:08x}. "
                  f"Keeping the ring start at 0x{VIDEO_BASE_ADDR:08x}; a "
                  f"framebuffer may be overwritten.", file=sys.stderr)
            self._overlap_warned = True

    def set_mode(self, output, mode):
        self._log(f"[set mode] output {output} -> {mode}")
        self.ctrl_out(REQ_SET_VIDEO_MODE, output, 0, mode.raw)

    def set_output_enabled(self, output, enabled):
        self._log(f"[output {output}] {'enable' if enabled else 'disable'}")
        self.ctrl_out(REQ_SET_OUTPUT_STATE, output, 1 if enabled else 0)

    def load_identity_gamma(self, output):
        self._log(f"[gamma] identity ramp on output {output}")
        ramp = bytes(range(256))
        self.ctrl_out(REQ_ACTIVITY, 0, 0, ACTIVITY_BUSY)
        self.ctrl_out(REQ_GAMMA_CTL, output << 8, 0)
        for ch in GAMMA_CHANNELS:
            self.ctrl_out(REQ_GAMMA_DATA, output << 8, ch, ramp)
        self.ctrl_out(REQ_GAMMA_CTL, (output << 8) | 0x02, 0)
        self.ctrl_out(REQ_ACTIVITY, 0, 0, ACTIVITY_IDLE)

    def read_status(self, count=4, timeout=300):
        """Drain the interrupt endpoint - the adapter's only feedback channel.

        Type 0x20 packets report current connector state; 0x04 report changes.
        Nothing here is an error code, but it does tell you whether the device
        still thinks a monitor is attached after a modeset.
        """
        if self.dry_run:
            return []
        out = []
        for _ in range(count):
            try:
                data = bytes(self.dev.read(EP_INT_IN, 64, timeout=timeout))
            except Exception:
                break
            if not data:
                break
            ptype = struct.unpack_from("<I", data, 0)[0]
            flags = struct.unpack_from("<I", data, 32)[0]
            out.append((ptype, flags, data))
        return out

    def log_status(self, label=""):
        pkts = self.read_status()
        if not pkts:
            return
        print(f"  interrupt endpoint {label}:")
        for ptype, flags, data in pkts:
            note = ""
            if ptype == 0x20:
                c0 = "yes" if flags & (1 << 25) else "no"
                c1 = "yes" if flags & (1 << 26) else "no"
                note = f"  state: output0 connected={c0}, output1 connected={c1}"
            elif ptype == 0x04:
                note = "  status change"
            print(f"    type 0x{ptype:02x}{note}")

    # -- framebuffer ------------------------------------------------------
    def send_frame(self, jpeg, header=None, pad_to=16, output=0, size=None):
        """Push one JPEG frame to the video session.

        `output` and `size` decide the destination framebuffer, which is what
        actually routes the frame to one HDMI port or the other.
        """
        payload = bytes(jpeg)
        if pad_to and len(payload) % pad_to:
            payload += b"\0" * (pad_to - len(payload) % pad_to)

        if header is None:
            header = self.build_header(len(payload), output, size)
        else:
            header = bytearray(header)
            struct.pack_into("<I", header, 4, len(payload))
            struct.pack_into("<I", header, 8, self._seq)
            header = bytes(header)

        body = header + payload
        total = len(body)

        # Keep the staging writes clear of the framebuffers, then wrap the
        # ring rather than walking off the end of video RAM. Running past the
        # end makes the bulk endpoint return an I/O error.
        self._ensure_staging_base(size)
        if total > self._ring_end - self._ring_start:
            if not self._overlap_warned:
                print(f"Warning: one frame ({total} bytes) does not fit after "
                      f"the framebuffers (0x{self._ring_start:08x}.."
                      f"0x{self._ring_end:08x}); falling back to "
                      f"0x{VIDEO_BASE_ADDR:08x}, a framebuffer may be "
                      f"overwritten.", file=sys.stderr)
                self._overlap_warned = True
            self._ring_start = VIDEO_BASE_ADDR
            self._video_addr = VIDEO_BASE_ADDR
        if self._video_addr + total > self._ring_end:
            self._video_addr = self._ring_start
            self._log(f"[ring] staging address wrapped to 0x{self._ring_start:08x}")
        self._log(f"[frame] seq {self._seq}  header 48B + payload {len(payload)}B"
                  f"  addr 0x{self._video_addr:08x}")

        written = 0
        while written < total:
            chunk = body[written:written + self.max_chunk]
            more = 1 if written + len(chunk) < total else 0
            select = struct.pack("<IIIIIIII", SESSION_VIDEO, total,
                                 self._video_addr, len(chunk), written, more, 0, 0)
            self.bulk_out(select)
            self.bulk_out(chunk)
            written += len(chunk)

        self._video_addr += total
        self._seq += 1

    def build_header(self, payload_len, output=0, size=None):
        """48-byte video packet header.

        Layout confirmed against the capture for both outputs and both
        resolutions; see PROTOCOL-NOTES.md section 4.
        """
        if size is None:
            size = (1920, 1080)
        width, height = size
        idx = self.forced_buffer if self.forced_buffer is not None else self._buffer_index
        addr_a, addr_b = framebuffer_pair(output, width, height,
                                          buffer_index=idx)
        h = bytearray(48)
        # Packet type encodes the destination output: 3 -> HDMI 0, 4 -> HDMI 1.
        # In the capture this agrees with the framebuffer addresses on all 102
        # frames, with no exceptions. (Type 7 is a different kind of packet -
        # small, odd widths, no framebuffer base. Not a full frame.)
        struct.pack_into("<I", h, 0, 3 + output)
        struct.pack_into("<I", h, 4, payload_len)
        struct.pack_into("<I", h, 8, self._seq)
        struct.pack_into("<I", h, 12, 6)              # constant in every frame seen
        struct.pack_into("<H", h, 16, width)
        struct.pack_into("<H", h, 18, width)          # width again, not height
        struct.pack_into("<I", h, 20, addr_a)         # luma plane
        struct.pack_into("<I", h, 24, addr_b)         # chroma plane
        struct.pack_into("<I", h, 28, 0)
        struct.pack_into("<I", h, 32, 0x0D)
        self._buffer_index += 1
        return bytes(h)


# ------------------------------------------------------------------ EDID bits
def edid_preferred_timing(edid):
    """Return (h_active, v_active) from the first detailed timing descriptor."""
    if len(edid) < 128 or edid[:8] != b"\x00\xff\xff\xff\xff\xff\xff\x00":
        return None
    d = edid[54:72]
    if d[0] == 0 and d[1] == 0:
        return None
    h = d[2] | ((d[4] & 0xF0) << 4)
    v = d[5] | ((d[7] & 0xF0) << 4)
    return (h, v) if h and v else None


def edid_monitor_name(edid):
    for off in (54, 72, 90, 108):
        d = edid[off:off + 18]
        if len(d) == 18 and d[:3] == b"\0\0\0" and d[3] == 0xFC:
            return d[5:18].split(b"\n")[0].decode("ascii", "replace").strip()
    return None


def pick_mode(modes, want=None, edid=None):
    """Choose a mode: explicit request, else EDID preferred, else largest 60 Hz."""
    if want:
        w, h, r = want
        for m in modes:
            if m.h_active == w and m.v_active == h and (r is None or m.refresh_hz == r):
                return m, f"requested {w}x{h}" + (f"@{r}" if r else "")
        raise SystemExit(f"No {w}x{h}" + (f"@{r}Hz" if r else "") +
                         " in the adapter's mode table. Use --list-modes.")
    if edid:
        pref = edid_preferred_timing(edid)
        if pref:
            cands = [m for m in modes if (m.h_active, m.v_active) == pref]
            if cands:
                best = max(cands, key=lambda m: m.refresh_hz)
                return best, f"EDID preferred timing {pref[0]}x{pref[1]}"
    sixty = [m for m in modes if m.refresh_hz == 60] or modes
    best = max(sixty, key=lambda m: m.h_active * m.v_active)
    return best, "largest 60 Hz mode in the table"


# -------------------------------------------------------------- image helpers
def retag_components(jpeg, first_id=0):
    """Renumber JPEG colour component IDs, consistently in SOF and SOS.

    Pillow numbers components 1,2,3 (the JFIF convention).  The Windows driver
    numbers them 0,1,2.  A compliant decoder matches SOS selectors against SOF
    IDs and does not care, but hardware decoders sometimes assume.  Rewriting
    both headers together keeps the file valid either way.
    """
    b = bytearray(jpeg)
    n = len(b)
    i = 0
    mapping = {}
    while i + 1 < n:
        if b[i] != 0xFF:
            i += 1
            continue
        m = b[i + 1]
        if m == 0xD8 or m == 0x01 or 0xD0 <= m <= 0xD7:
            i += 2
            continue
        if m == 0xD9 or i + 4 > n:
            break
        seglen = struct.unpack_from(">H", b, i + 2)[0]
        if 0xC0 <= m <= 0xCF and m not in (0xC4, 0xC8, 0xCC):
            ncomp = b[i + 9]
            for c in range(ncomp):
                off = i + 10 + c * 3
                mapping[b[off]] = first_id + c
                b[off] = first_id + c
        elif m == 0xDA:
            ns = b[i + 4]
            for c in range(ns):
                off = i + 5 + c * 2
                if b[off] in mapping:
                    b[off] = mapping[b[off]]
            break          # entropy data follows; stop scanning
        i += 2 + seglen
    return bytes(b)


def encode_jpeg(img, size, quality=92, restart_blocks=1, comp_ids=0):
    """Encode to the JPEG shape the T6's hardware decoder expects.

    The critical part is `restart_blocks=1`: the Windows driver emits a DRI
    marker with a restart interval of ONE MCU, so the scan carries a restart
    marker after every macroblock (8159 of them at 1920x1080).  A hardware
    decoder that wants to parse MCUs independently needs those; without them
    the T6 appears to reject the frame silently, leaving the framebuffer
    untouched - which scans out as solid green, because an all-zero YUV buffer
    converts to green, not black.

    Everything else matches too: baseline (never progressive), 4:2:0 chroma
    subsampling, JFIF.
    """
    from PIL import Image
    canvas = Image.new("RGB", size, (0, 0, 0))
    src = img.convert("RGB")
    src.thumbnail(size, Image.LANCZOS)
    canvas.paste(src, ((size[0] - src.width) // 2, (size[1] - src.height) // 2))
    buf = io.BytesIO()
    opts = dict(quality=quality, subsampling=2, progressive=False)
    if restart_blocks:
        opts["restart_marker_blocks"] = restart_blocks
    canvas.save(buf, "JPEG", **opts)
    data = buf.getvalue()
    if comp_ids is not None:
        data = retag_components(data, comp_ids)
    return data


def make_test_pattern(size):
    from PIL import Image, ImageDraw
    w, h = size
    img = Image.new("RGB", size, (16, 16, 20))
    d = ImageDraw.Draw(img)
    bars = [(255, 255, 255), (255, 255, 0), (0, 255, 255), (0, 255, 0),
            (255, 0, 255), (255, 0, 0), (0, 0, 255), (0, 0, 0)]
    bw = w // len(bars)
    for i, c in enumerate(bars):
        d.rectangle([i * bw, 0, (i + 1) * bw - 1, int(h * 0.62)], fill=c)
    step = max(1, w // 64)
    for x in range(0, w, step):
        g = int(255 * x / max(1, w - 1))
        d.rectangle([x, int(h * 0.62), x + step, int(h * 0.80)], fill=(g, g, g))
    d.rectangle([0, 0, w - 1, h - 1], outline=(255, 0, 0), width=4)
    label = f"Trigger 6 PoC   {w}x{h}"
    d.text((24, int(h * 0.86)), label, fill=(255, 255, 255))
    return img


def solid_color(size, rgb):
    from PIL import Image
    return Image.new("RGB", size, rgb)


# --------------------------------------------------------------------- main
def cmd_info(dev, args):
    print(f"Adapter {VID:04x}:{PID:04x}")
    for k, v in dev.info().items():
        print(f"  {k:24s} {v}")
    try:
        print(f"  {'video ram (MB)':24s} {dev.vram_mb()}")
    except Exception as exc:
        print(f"  video ram: <error: {exc}>")
    for out in (0, 1):
        try:
            conn = dev.connected(out)
        except Exception as exc:
            print(f"\nOutput {out}: <error: {exc}>")
            continue
        print(f"\nOutput {out}: {'connected' if conn else 'nothing plugged in'}")
        if not conn:
            continue
        ed = dev.edid(out)
        if ed and len(ed) >= 128:
            name = edid_monitor_name(ed)
            pref = edid_preferred_timing(ed)
            print(f"  monitor          {name or '(no name in EDID)'}")
            print(f"  preferred timing {pref[0]}x{pref[1]}" if pref else
                  "  preferred timing (none found)")
            print(f"  edid             {len(ed)} bytes")


def cmd_list_modes(dev, args):
    modes = dev.modes(args.output)
    print(f"{len(modes)} modes reported by the chip for output {args.output}:\n")
    for i, m in enumerate(modes):
        print(f"  [{i:2d}] {m.detail()}")


def cmd_bench(dev, args):
    """Measure where the time actually goes: JPEG encode vs USB transfer.

    This is the number that decides whether a kernel DRM driver is worth
    writing.  The T6 wants a whole JPEG per frame, so a driver would have to
    encode JPEG in kernel space - and if encoding is already the bottleneck in
    userspace, moving it into the kernel does not make it faster.
    """
    from PIL import Image

    if not dev.connected(args.output):
        raise SystemExit(f"Output {args.output} reports no monitor connected.")

    modes = dev.modes(args.output)
    ed = dev.edid(args.output)
    mode, _why = pick_mode(modes, args.want_mode, ed)
    size = (mode.h_active, mode.v_active)
    print(f"Benchmarking {size[0]}x{size[1]} on output {args.output}\n")

    # A photo-like source: gradients and noise compress much more like a real
    # desktop than flat colour bars do.
    import random
    random.seed(7)
    src = make_test_pattern(size)

    dev.init(args.output)
    dev.set_mode(args.output, mode)
    dev.set_output_enabled(args.output, True)
    time.sleep(0.2)
    dev.load_identity_gamma(args.output)

    print(f"{'quality':>8} {'KB/frame':>10} {'encode ms':>11} {'send ms':>9} "
          f"{'total ms':>9} {'max fps':>8} {'MB/s':>7}")
    print("  " + "-" * 66)

    results = []
    for q in args.qualities:
        # Encode several times to get a stable number.
        t0 = time.perf_counter()
        for _ in range(args.rounds):
            jpeg = encode_jpeg(src, size, quality=q, restart_blocks=args.restart,
                               comp_ids=None if args.jfif_comp_ids else 0)
        encode_ms = (time.perf_counter() - t0) * 1000 / args.rounds

        t0 = time.perf_counter()
        for _ in range(args.rounds):
            dev.send_frame(jpeg, output=args.output, size=size)
        send_ms = (time.perf_counter() - t0) * 1000 / args.rounds

        total_ms = encode_ms + send_ms
        fps = 1000.0 / total_ms if total_ms else 0
        mbs = len(jpeg) / (send_ms / 1000) / 1e6 if send_ms else 0
        print(f"{q:>8} {len(jpeg)/1024:>10.1f} {encode_ms:>11.1f} {send_ms:>9.1f} "
              f"{total_ms:>9.1f} {fps:>8.1f} {mbs:>7.1f}")
        results.append((q, len(jpeg), encode_ms, send_ms, fps))

    # --- sustained send, the honest number -------------------------------
    #
    # The per-quality "send ms" above is NOT a frame rate.  pyusb's write()
    # returns once the transfer is handed to the kernel, not once the adapter
    # has decoded it, so short bursts measure the USB buffer rather than the
    # device.  You can see it in the numbers: one quality will read 1 ms and
    # the next 9 ms for a near-identical payload.
    #
    # Pushing frames back to back for several seconds fills those buffers and
    # forces the device's real consumption rate to show up as backpressure.
    print()
    print(f"Sustained send test: {args.sustained} frames back to back, "
          f"no encoding in the loop...")
    jpeg = encode_jpeg(src, size, quality=85, restart_blocks=args.restart,
                       comp_ids=None if args.jfif_comp_ids else 0)
    t0 = time.perf_counter()
    sent = 0
    try:
        for _ in range(args.sustained):
            dev.send_frame(jpeg, output=args.output, size=size)
            sent += 1
    except Exception as exc:
        print(f"  stopped after {sent} frames: {exc}")
    wall = time.perf_counter() - t0
    if sent and wall > 0:
        sus_fps = sent / wall
        sus_ms = wall * 1000 / sent
        sus_mbs = sent * len(jpeg) / wall / 1e6
        print(f"  {sent} frames in {wall:.2f}s -> {sus_fps:.1f} fps, "
              f"{sus_ms:.1f} ms/frame, {sus_mbs:.1f} MB/s")
    else:
        sus_ms = 0

    # --- verdict ---------------------------------------------------------
    print()
    q85 = next((r for r in results if r[0] == 85), results[-1])
    enc = q85[2]
    combined = enc + sus_ms
    real_fps = 1000.0 / combined if combined else 0
    print(f"Realistic ceiling at quality 85: {real_fps:.0f} fps")
    print(f"  encode {enc:.0f} ms + sustained send {sus_ms:.1f} ms "
          f"= {combined:.0f} ms/frame")
    print()
    bottleneck = "JPEG encoding" if enc > sus_ms else "USB transfer"
    print(f"Bottleneck: {bottleneck}")
    print()
    if bottleneck == "JPEG encoding":
        print("Encoding dominates, so moving the code into the kernel does not")
        print("make it faster - the same work happens either way.")
        print()
        print("What a kernel DRM driver WOULD buy you:")
        print("  - damage tracking: re-encode only the rectangles that changed,")
        print("    which on a normal desktop is most of the win")
        print("  - it becomes a real display the compositor can drive")
        print("Both are about integration, not throughput.")
    else:
        print("Transfer dominates. Damage tracking in a DRM driver would cut")
        print("the bytes on the wire and help directly.")


def cmd_sizesweep(dev, args):
    """Time bulk transfers across a range of payload sizes, looking for spikes.

    The quality-75 row of `bench` was ~8x slower than its neighbours in two
    separate runs, at a payload only a few KB different.  That smells like a USB
    transfer-size boundary rather than anything about the image.  A driver hits
    every payload size, so a reproducible stall at one of them matters.

    Method: take ONE valid JPEG and pad it to each target size.  Bytes after the
    JPEG's EOI marker are ignored by any decoder, so the image stays decodable
    and only the transfer length changes.  That isolates size from content.
    """
    if not dev.connected(args.output):
        raise SystemExit(f"Output {args.output} reports no monitor connected.")

    modes = dev.modes(args.output)
    ed = dev.edid(args.output)
    mode, _why = pick_mode(modes, args.want_mode, ed)
    size = (mode.h_active, mode.v_active)

    dev.init(args.output)
    dev.set_mode(args.output, mode)
    dev.set_output_enabled(args.output, True)
    time.sleep(0.2)
    dev.load_identity_gamma(args.output)

    # A small but valid base image, so we can pad UP to every target size.
    base = encode_jpeg(solid_color(size, (0, 0, 40)), size, quality=40,
                       restart_blocks=0,
                       comp_ids=None if args.jfif_comp_ids else 0)
    lo = max(align16(len(base) + 48), align16(args.sweep_from))
    hi = align16(args.sweep_to)
    step = align16(max(16, args.sweep_step))
    print(f"Base JPEG {len(base)/1024:.1f} KB at {size[0]}x{size[1]}")
    print(f"Sweeping total transfer {lo/1024:.0f} KB -> {hi/1024:.0f} KB "
          f"in {step/1024:.1f} KB steps, {args.rounds} sends each\n")

    print(f"{'total B':>9} {'KB':>7} {'chunks':>7} {'ms/frame':>9} {'MB/s':>7}  note")
    print("  " + "-" * 62)

    rows = []
    for total in range(lo, hi + 1, step):
        payload = base + b"\0" * (total - 48 - len(base))
        chunks = (total + dev.max_chunk - 1) // dev.max_chunk
        try:
            dev.send_frame(payload, output=args.output, size=size, pad_to=0)
            t0 = time.perf_counter()
            for _ in range(args.rounds):
                dev.send_frame(payload, output=args.output, size=size, pad_to=0)
            ms = (time.perf_counter() - t0) * 1000 / args.rounds
        except Exception as exc:
            print(f"{total:>9} {total/1024:>7.1f} {chunks:>7}   ERROR  {exc}")
            break
        mbs = total / (ms / 1000) / 1e6 if ms else 0
        rows.append((total, chunks, ms))
        print(f"{total:>9} {total/1024:>7.1f} {chunks:>7} {ms:>9.2f} {mbs:>7.1f}", end="")
        print("  <-- exact multiple of 1024" if total % 1024 == 0 else "")

    if not rows:
        return

    # Group by chunk count first.  Splitting a frame carries a large fixed
    # cost, so a global median mixes two populations and hides real spikes
    # inside the slower one.
    print()
    by_chunks = {}
    for total, chunks, ms in rows:
        by_chunks.setdefault(chunks, []).append((total, ms))
    print("Per chunk count:")
    medians = {}
    for chunks in sorted(by_chunks):
        vals = sorted(m for _t, m in by_chunks[chunks])
        med = vals[len(vals) // 2]
        medians[chunks] = med
        print(f"  {chunks} chunk(s): median {med:.2f} ms  "
              f"(min {vals[0]:.2f}, max {vals[-1]:.2f}, n={len(vals)})")
    if 1 in medians and 2 in medians:
        penalty = medians[2] - medians[1]
        print(f"\n  Splitting a frame costs {penalty:+.2f} ms, flat. "
              f"Staying under {dev.max_chunk} bytes is worth ~"
              f"{medians[2]/medians[1]:.1f}x on transfer time.")

    # Spikes are judged against the median FOR THEIR OWN chunk count.
    spikes = [r for r in rows if r[2] > medians[r[1]] * 2.5]
    median = medians.get(1, rows[0][2])
    if spikes:
        print(f"\n{len(spikes)} size(s) over 2.5x the median for their chunk count:\n")
        for total, chunks, ms in spikes:
            print(f"  {total} bytes ({total/1024:.1f} KB, {chunks} chunk(s)): "
                  f"{ms:.2f} ms vs {medians[chunks]:.2f} median")
            # Report what the size actually divides by, rather than asserting
            # a cause.  A boundary only means something if its NEIGHBOURS in
            # the sweep do not share it.
            divisors = [d for d in (512, 1024, 4096, 15360, 16384, 32768, 65536)
                        if total % d == 0]
            print(f"      divides evenly by: "
                  f"{', '.join(str(d) for d in divisors) or 'none of the usual sizes'}")
            last = total % dev.max_chunk or dev.max_chunk
            print(f"      last chunk {last} bytes"
                  + (f", itself a multiple of 1024" if last % 1024 == 0 else ""))
        print("\nA divisor only explains the spike if the sweep step is NOT a")
        print("multiple of it - otherwise every sample shares the property.")
        print(f"This run stepped by {step}, so any divisor of {step} is meaningless here.")
        print("\nNarrow it down with a step that is coprime to the suspects:")
        lo_n = max(rows[0][0], spikes[0][0] - 8192)
        hi_n = spikes[0][0] + 8192
        print(f"  python3 t6poc.py sizesweep -o {args.output} \\")
        print(f"      --sweep-from {lo_n} --sweep-to {hi_n} --sweep-step 256")
    else:
        print("\nNo size stalls relative to its own chunk count.")
    print("\nRun 'show' afterwards to confirm the adapter is still healthy.")


def cmd_show(dev, args):
    from PIL import Image

    if not dev.dry_run and not args.force and not dev.connected(args.output):
        raise SystemExit(f"Output {args.output} reports no monitor connected. "
                         f"Plug one in, or pass --force.")

    ed = dev.edid(args.output) if not dev.dry_run else b""
    modes = dev.modes(args.output)
    if not modes:
        raise SystemExit("The adapter returned an empty mode table.")

    mode, why = pick_mode(modes, args.want_mode, ed)
    print(f"Mode: {mode}   ({why})")

    size = (mode.h_active, mode.v_active)

    if args.replay:
        jpeg = open(args.replay, "rb").read()
        if args.verbatim:
            header = FRAME1_HEADER
            print(f"Replaying captured frame VERBATIM: {args.replay} "
                  f"({len(jpeg)} bytes) - header hardcoded to output 1")
        else:
            # Known-good JPEG, header rebuilt for whichever output was asked
            # for.  This is the clean way to separate "is my JPEG wrong?" from
            # "is this output broken?".
            header = None
            print(f"Replaying captured frame: {args.replay} ({len(jpeg)} bytes), "
                  f"header rebuilt for output {args.output}")
    else:
        header = None
        if args.image:
            img = Image.open(args.image)
        elif args.color:
            img = solid_color(size, args.color)
        else:
            img = make_test_pattern(size)
        jpeg = encode_jpeg(img, size, quality=args.quality,
                           restart_blocks=args.restart,
                           comp_ids=None if args.jfif_comp_ids else 0)
        print(f"Encoded JPEG: {len(jpeg)} bytes at {size[0]}x{size[1]}")

    if args.solo:
        # The capture disabled BOTH outputs before re-enabling one of them.
        for other in (1, 0):
            dev.set_output_enabled(other, False)
        time.sleep(0.1)
    if args.init:
        dev.init(args.output)
    dev.set_mode(args.output, mode)
    dev.set_output_enabled(args.output, True)
    time.sleep(0.15)
    dev.load_identity_gamma(args.output)
    time.sleep(0.05)

    # The Windows driver never sends one frame - it cycles buffers 0,1,2,0,1,2
    # continuously.  Which buffer the display engine is currently scanning is
    # not something we can read, so for a still image we write the SAME frame
    # to every buffer.  Whichever one is live then shows it.
    n_buffers = 1 if (args.single_buffer or args.verbatim or args.buffer is not None) \
        else len(OUTPUT_FB_BASES[args.output])
    if args.buffer is not None:
        dev.forced_buffer = args.buffer
    total_frames = args.repeat * n_buffers

    sent = 0
    try:
        for i in range(args.repeat):
            for _ in range(n_buffers):
                dev.send_frame(jpeg, header=header, output=args.output, size=size)
                sent += 1
            if i + 1 < args.repeat:
                time.sleep(1.0 / max(1, args.fps))
    except Exception as exc:
        name = type(exc).__name__
        if "USBTimeout" in name or "USBError" in name:
            print(f"\nStopped after {sent} frame(s): {exc}", file=sys.stderr)
            print(WEDGED_HINT, file=sys.stderr)
            return
        raise

    if args.verbose:
        dev.log_status("after frames")

    print(f"Sent {total_frames} frame(s)"
          + (f" across {n_buffers} framebuffers" if n_buffers > 1 else "")
          + ".")
    if args.hold > 0:
        # Releasing the USB interface immediately may cut a decode short.
        print(f"Holding the connection open for {args.hold:g}s - "
              f"look at the screen now.")
        time.sleep(args.hold)


def cmd_off(dev, args):
    dev.set_output_enabled(args.output, False)
    print(f"Output {args.output} disabled.")


def parse_mode_arg(text):
    if not text:
        return None
    body, _, rate = text.partition("@")
    w, _, h = body.lower().partition("x")
    try:
        return int(w), int(h), int(rate) if rate else None
    except ValueError:
        raise argparse.ArgumentTypeError(f"bad mode {text!r}, want e.g. 1920x1080@60")


def parse_color(text):
    if not text:
        return None
    t = text.lstrip("#")
    if len(t) != 6:
        raise argparse.ArgumentTypeError("colour must be RRGGBB hex")
    return tuple(int(t[i:i + 2], 16) for i in (0, 2, 4))


WEDGED_HINT = """
The adapter is not answering. This almost always means it is wedged from an
earlier run that stopped in the middle of a bulk transfer - the chip is still
waiting for bytes that never arrived, and it will not answer anything until it
is reset.

  Fix it:   unplug the adapter, plug it back in, and run the command again.
            (or try:  python3 t6poc.py reset)

This is device state, not a bad command.
"""


def cmd_reset(dev, args):
    """Ask the kernel to re-enumerate the device - clears a wedged session."""
    print("Resetting the adapter over USB...")
    try:
        dev.dev.reset()
    except Exception as exc:
        raise SystemExit(f"Reset failed: {exc}\n"
                         f"Unplug the adapter and plug it back in instead.")
    print("Reset sent. Give it a second, then run your command again.")


def main(argv=None):
    p = argparse.ArgumentParser(
        description="Userspace proof-of-concept for MCT Trigger 6 USB display adapters "
                    "(j5create JUA365 / T6-688SL).")
    p.add_argument("command", choices=("info", "list-modes", "show", "off", "reset", "bench", "sizesweep"),
                   help="info: dump adapter and monitor details.  "
                        "list-modes: print the chip's mode table.  "
                        "show: light up a display.  off: disable an output.")
    p.add_argument("-o", "--output", type=int, default=0, choices=(0, 1),
                   help="HDMI output index (default 0)")
    p.add_argument("-m", "--mode", dest="want_mode", type=parse_mode_arg,
                   help="force a mode, e.g. 1920x1080@60")
    p.add_argument("-i", "--image", help="image file to display")
    p.add_argument("-c", "--color", type=parse_color, help="solid colour, RRGGBB")
    p.add_argument("--replay", metavar="JPEG",
                   help="send a captured frame verbatim with the original header "
                        "(use frame1-1920x1080.jpg to test the known-good path)")
    p.add_argument("--quality", type=int, default=92,
                   help="JPEG quality, 1-95 (default 92)")
    p.add_argument("--restart", type=int, default=1, metavar="MCUS",
                   help="JPEG restart interval in MCUs (default 1, matching the "
                        "Windows driver). 0 disables restart markers - the T6 "
                        "appears to need them, so only use 0 to experiment.")
    p.add_argument("--jfif-comp-ids", action="store_true",
                   help="keep Pillow's 1,2,3 component IDs instead of the "
                        "0,1,2 the Windows driver uses")
    p.add_argument("--verbatim", action="store_true",
                   help="with --replay, send the captured header unchanged "
                        "(output 1 only)")
    p.add_argument("--solo", action="store_true",
                   help="disable the other output first, the way the Windows "
                        "driver did before bringing up output 0")
    p.add_argument("--no-init", dest="init", action="store_false",
                   help="skip the replayed 0x40,0x23 init payload")
    p.add_argument("--single-buffer", action="store_true",
                   help="write only framebuffer 0 instead of all three")
    p.add_argument("--buffer", type=int, choices=(0, 1, 2), default=None,
                   metavar="N",
                   help="write only framebuffer N (0-2) for this output")
    p.add_argument("--staging-addr", type=lambda s: int(s, 0), default=None,
                   metavar="ADDR",
                   help="start the JPEG staging ring at ADDR (hex ok), for "
                        "isolating overlaps with a framebuffer")
    p.add_argument("--hold", type=float, default=3.0, metavar="SECS",
                   help="keep the USB interface open this long after the last "
                        "frame (default 3; 0 to exit immediately)")
    p.add_argument("--qualities", type=lambda t: [int(x) for x in t.split(",")],
                   default=[60, 75, 85, 92],
                   help="bench: JPEG qualities to try (default 60,75,85,92)")
    p.add_argument("--rounds", type=int, default=10,
                   help="bench: frames per measurement (default 10)")
    p.add_argument("--max-chunk", type=int, default=MAX_CHUNK, metavar="B",
                   help="largest single bulk write (default 102400, the "
                        "biggest the Windows driver ever sent - raise it to "
                        "test whether that is a device limit or just its habit)")
    p.add_argument("--sweep-from", type=int, default=64 * 1024, metavar="B",
                   help="sizesweep: first total transfer size in bytes")
    p.add_argument("--sweep-to", type=int, default=224 * 1024, metavar="B",
                   help="sizesweep: last total transfer size in bytes")
    p.add_argument("--sweep-step", type=int, default=2048, metavar="B",
                   help="sizesweep: step between sizes (default 2048)")
    p.add_argument("--sustained", type=int, default=300, metavar="N",
                   help="bench: frames for the sustained send test "
                        "(default 300 - enough to fill USB buffers and "
                        "cross the staging ring)")
    p.add_argument("--repeat", type=int, default=1, help="send the frame N times")
    p.add_argument("--fps", type=int, default=10, help="rate for --repeat")
    p.add_argument("--force", action="store_true",
                   help="proceed even if the connector reports nothing plugged in")
    p.add_argument("-n", "--dry-run", action="store_true",
                   help="print every transfer, touch no hardware")
    p.add_argument("-v", "--verbose", action="store_true")
    args = p.parse_args(argv)

    dev = Trigger6(dry_run=args.dry_run, verbose=args.verbose)
    dev.max_chunk = args.max_chunk
    if args.staging_addr is not None:
        dev._video_addr = args.staging_addr
        dev._ring_start = args.staging_addr
        dev._staging_auto = False
    if not args.dry_run:
        dev.open()
    try:
        {"info": cmd_info, "list-modes": cmd_list_modes,
         "show": cmd_show, "off": cmd_off,
         "reset": cmd_reset, "bench": cmd_bench,
         "sizesweep": cmd_sizesweep}[args.command](dev, args)
    except Exception as exc:
        name = type(exc).__name__
        if "USBTimeout" in name or "USBError" in name:
            print(f"\nUSB error: {exc}", file=sys.stderr)
            print(WEDGED_HINT, file=sys.stderr)
            return 2
        raise
    finally:
        dev.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
