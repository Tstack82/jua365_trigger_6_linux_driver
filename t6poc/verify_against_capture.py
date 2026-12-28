#!/usr/bin/env python3
"""
Byte-for-byte check of t6poc.py against the reference JUA365 capture.

Run this on the capture from cyrozap/mct-usb-display-adapter-re:

    gunzip -c trace-JUA365-*.pcapng.gz > jua365.pcapng
    python3 verify_against_capture.py jua365.pcapng

It checks six things before you ever touch the hardware:

  1. Every 32-byte mode struct in the chip's own table round-trips through
     our parser without losing a bit.
  2. Which 0x40,0x12 payloads the Windows driver copied verbatim out of the
     chip's table, and which it synthesised itself.
  3. The PLL formula reproduces every stated pixel clock.
  4. pll_solve() can hit every one of those clocks back again.
  5. The mode structs embedded in t6poc.py match what the driver really sent.
  6. The "select session" packets t6poc.py builds are byte-identical to the
     ones the Windows driver sent, for single-chunk and multi-chunk frames.
"""

import struct
import sys
import os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from t6poc import Mode, Trigger6, MODE_STRUCT, KNOWN_MODES  # noqa: E402

HDR = struct.Struct('<Q c B B B H b b q i i I I 8s i i I I')
SEL = struct.Struct('<IIIIIIII')


def blocks(path):
    data = open(path, 'rb').read()
    off, n = 0, len(data)
    while off + 12 <= n:
        btype, blen = struct.unpack_from('<II', data, off)
        if blen < 12 or off + blen > n:
            break
        yield btype, data[off + 8: off + blen - 4]
        off += blen


def records(path):
    for bt, body in blocks(path):
        if bt != 6:
            continue
        caplen = struct.unpack_from('<IIIII', body, 0)[3]
        pkt = body[20:20 + caplen]
        if len(pkt) < 64:
            continue
        (uid, typ, xfer, ep, dev, bus, fsetup, fdata, ts_s, ts_us, status,
         length, len_cap, setup, interval, sf, flags, ndesc) = HDR.unpack_from(pkt, 0)
        yield dict(id=uid, type=typ.decode('latin1'), xfer=xfer, ep=ep,
                   setup=(setup if fsetup == 0 else None), length=length,
                   data=pkt[64:64 + len_cap])


def collect(path):
    table, setmode, bulk = [], [], []
    pending = {}
    for r in records(path):
        if r['xfer'] == 2:  # control
            if r['type'] == 'S' and r['setup']:
                b, rq, wv, wi, wl = struct.unpack('<BBHHH', r['setup'])
                pending[r['id']] = (b, rq, wv, wi, r['data'])
            elif r['type'] == 'C' and r['id'] in pending:
                b, rq, wv, wi, odata = pending.pop(r['id'])
                data = r['data'] if (b & 0x80) else odata
                if b == 0xC0 and rq == 0x89 and data:
                    for i in range(0, len(data) - 31, 32):
                        blk = data[i:i + 32]
                        if blk != b'\0' * 32:
                            table.append(blk)
                elif b == 0x40 and rq == 0x12 and data:
                    setmode.append(bytes(data[:32]))
        elif r['xfer'] == 3 and not (r['ep'] & 0x80) and r['type'] == 'S' and r['data']:
            bulk.append(bytes(r['data']))
    return table, setmode, bulk


def check(name, ok, detail=''):
    mark = 'PASS' if ok else 'FAIL'
    print(f'  [{mark}] {name}' + (f'  {detail}' if detail else ''))
    return ok


def main(path):
    table, setmode, bulk = collect(path)
    all_ok = True

    print(f'\n1. Mode-struct parser  ({len(table)} entries in the chip table)')
    bad = []
    for raw in table:
        m = Mode(raw)
        if MODE_STRUCT.pack(m.pixel_clk_khz, m.refresh_hz, m.h_total, m.h_active,
                            m.h_active_fp, m.h_sync, m.v_total, m.v_active,
                            m.v_active_fp, m.v_sync, m.pll, m.h_pol, m.v_pol,
                            m.reduced_blanking, m.flags) != raw:
            bad.append(m)
    all_ok &= check('every entry round-trips', not bad,
                    f'{len(table) - len(bad)}/{len(table)}')

    print(f'\n2. Set-mode payloads  ({len(setmode)} sent by the Windows driver)')
    tset = set(table)
    from_table = [m for m in setmode if m in tset]
    synthesised = [m for m in setmode if m not in tset]
    all_ok &= check('at least one 0x40,0x12 payload is a verbatim table entry',
                    bool(from_table), f'{len(from_table)}/{len(setmode)}')
    for raw in sorted(set(from_table)):
        print(f'        from table:  {Mode(raw)}')
    for raw in sorted(set(synthesised)):
        print(f'        synthesised: {Mode(raw)}   <- not in the chip table; the '
              f'driver built this from EDID')

    print('\n3. PLL formula  f = (idiv + fnum/fden) * 40MHz * mul / 32')
    worst, worst_m = 0.0, None
    for raw in table + setmode:
        m = Mode(raw)
        if not m.pixel_clk_khz:
            continue
        err = abs(m.actual_clock_khz() - m.pixel_clk_khz) / m.pixel_clk_khz
        if err > worst:
            worst, worst_m = err, m
    all_ok &= check('reproduces every stated pixel clock within 0.01%',
                    worst < 1e-4, f'worst {worst*100:.4f}% on {worst_m}')

    print('\n4. pll_solve() round-trips the real PLL configs')
    from t6poc import pll_solve
    rt_bad = []
    for raw in table:
        m = Mode(raw)
        if not m.pixel_clk_khz:
            continue
        _pll, got = pll_solve(m.actual_clock_khz())
        if abs(got - m.actual_clock_khz()) > 1.0:
            rt_bad.append(m)
    all_ok &= check('solver hits every table clock within 1 kHz', not rt_bad,
                    f'{len(table) - len(rt_bad)}/{len(table)}')

    print('\n5. Embedded KNOWN_MODES parse and match the capture')
    for label, raw in KNOWN_MODES.items():
        m = Mode(raw)
        all_ok &= check(f'{label} -> {m}', raw in set(setmode))

    print("\n6. Select-session packet builder")
    # Rebuild the session stream the way t6poc.py would, and compare against
    # every select packet the Windows driver actually sent for video sessions.
    frames, i = [], 0
    while i < len(bulk) - 1:
        if len(bulk[i]) == 32:
            s = SEL.unpack(bulk[i])
            if s[0] == 0:  # video session
                frames.append((s, len(bulk[i + 1])))
            i += 2
        else:
            i += 1

    dev = Trigger6(dry_run=True)
    sent = []
    dev.bulk_out = lambda d: sent.append(bytes(d))

    # Group the capture's selects into logical frames by session total length.
    logical, cur = [], []
    for s, plen in frames:
        cur.append((s, plen))
        if s[5] == 0:  # "more fragments" flag clear -> last chunk
            logical.append(cur)
            cur = []

    ok_frames = 0
    for chunks in logical[:40]:
        total = chunks[0][1 - 1][1]  # s[1] total length
        total = chunks[0][0][1]
        addr = chunks[0][0][2]
        seq_ok = True
        dev._video_addr = addr
        dev._staging_auto = False   # replay the captured staging address exactly
        sent.clear()
        dev.send_frame(b'\0' * (total - 48), header=b'\0' * 48, pad_to=0)
        produced = [d for d in sent if len(d) == 32]
        expected = [SEL.pack(*c[0]) for c in chunks]
        # our builder writes f6/f7 as 0, which is what the driver did too
        if produced != expected:
            seq_ok = False
            print(f'        mismatch at addr 0x{addr:08x}:')
            for p, e in zip(produced, expected):
                if p != e:
                    print(f'          ours     {p.hex(" ")}')
                    print(f'          capture  {e.hex(" ")}')
            break
        ok_frames += 1
    all_ok &= check('select packets match the Windows driver byte for byte',
                    ok_frames == len(logical[:40]),
                    f'{ok_frames}/{len(logical[:40])} frames '
                    f'(incl. {sum(1 for c in logical[:40] if len(c) > 1)} multi-chunk)')

    print('\n7. Video header builder, both outputs')
    from t6poc import OUTPUT_FB_BASES
    mode_of = {0: None, 1: None}
    pending = {}
    pend_sel = None
    exact = variant = 0
    per_output = {0: 0, 1: 0}
    for r in records(path):
        if r['xfer'] == 2:
            if r['type'] == 'S' and r['setup']:
                b, rq, wv, wi, wl = struct.unpack('<BBHHH', r['setup'])
                pending[r['id']] = (b, rq, wv, wi, r['data'])
            elif r['type'] == 'C' and r['id'] in pending:
                b, rq, wv, wi, od = pending.pop(r['id'])
                if b == 0x40 and rq == 0x12 and od:
                    mode_of[wv] = (struct.unpack_from('<H', od, 8)[0],
                                   struct.unpack_from('<H', od, 16)[0])
            continue
        if r['xfer'] != 3 or (r['ep'] & 0x80) or r['type'] != 'S' or not r['data']:
            continue
        d = r['data']
        if len(d) == 32 and pend_sel is None:
            s = SEL.unpack(d)
            if s[0] == 0:
                pend_sel = s
            continue
        if pend_sel is None:
            continue
        s, pend_sel = pend_sel, None
        if s[4] != 0 or len(d) < 48:
            continue
        hdr = d[:48]
        addr_a = struct.unpack_from('<I', hdr, 20)[0]
        out = next((o for o, bs in OUTPUT_FB_BASES.items() if addr_a in bs), None)
        if out is None:
            continue          # type-7 packet, not a full frame
        width = struct.unpack_from('<H', hdr, 16)[0]
        height = mode_of[out][1] if mode_of[out] else 1080
        dev2 = Trigger6(dry_run=True)
        dev2._seq = struct.unpack_from('<I', hdr, 8)[0]
        dev2._buffer_index = OUTPUT_FB_BASES[out].index(addr_a)
        built = dev2.build_header(struct.unpack_from('<I', hdr, 4)[0], out, (width, height))
        if built == hdr:
            exact += 1
            per_output[out] += 1
        else:
            variant += 1
    total_frames = exact + variant
    all_ok &= check('headers rebuilt byte for byte',
                    total_frames and exact / total_frames > 0.9,
                    f'{exact}/{total_frames}  (output 0: {per_output[0]}, '
                    f'output 1: {per_output[1]})')
    print(f'        {variant} frames use a variant form (extra pointer at byte 28, '
          f'byte 32 = 0x06 instead of 0x0d) - not reproduced, see notes')

    print('\n8. Our JPEG encoder matches the vendor JPEG structurally')
    try:
        from t6poc import encode_jpeg, make_test_pattern
        ours = encode_jpeg(make_test_pattern((1920, 1080)), (1920, 1080))
        props = jpeg_props(ours)
        # 1920x1080 at 4:2:0 -> 16x16 MCUs -> 120 x 68 = 8160, so 8159 gaps.
        expect_rst = (1920 + 15) // 16 * ((1080 + 15) // 16) - 1
        all_ok &= check('baseline, not progressive', props['baseline'])
        all_ok &= check('4:2:0 sampling (2x2,1x1,1x1)', props['sampling'] == [(2, 2), (1, 1), (1, 1)],
                        str(props['sampling']))
        all_ok &= check('DRI restart interval = 1 MCU', props['dri'] == 1,
                        f"got {props['dri']}")
        all_ok &= check('restart markers present in the scan',
                        props['restarts'] == expect_rst,
                        f"{props['restarts']} (expected {expect_rst})")
        all_ok &= check('component IDs 0,1,2 like the vendor',
                        props['comp_ids'] == [0, 1, 2], str(props['comp_ids']))
    except Exception as exc:                                  # pragma: no cover
        all_ok &= check('encoder check ran', False, f'{exc}')

    print('\n' + ('ALL CHECKS PASSED' if all_ok else 'SOME CHECKS FAILED') + '\n')
    return 0 if all_ok else 1


def jpeg_props(buf):
    """Pull the structural properties the T6's decoder cares about."""
    out = {'baseline': False, 'sampling': [], 'dri': None, 'restarts': 0,
           'comp_ids': []}
    i, n = 0, len(buf)
    while i + 1 < n:
        if buf[i] != 0xFF:
            i += 1
            continue
        m = buf[i + 1]
        if m == 0xD8 or m == 0x01 or 0xD0 <= m <= 0xD7:
            i += 2
            continue
        if m == 0xD9 or i + 4 > n:
            break
        seglen = struct.unpack_from('>H', buf, i + 2)[0]
        if m == 0xC0:
            out['baseline'] = True
            ncomp = buf[i + 9]
            for c in range(ncomp):
                cid, samp, _tq = buf[i + 10 + c * 3: i + 13 + c * 3]
                out['comp_ids'].append(cid)
                out['sampling'].append((samp >> 4, samp & 0xF))
        elif m in (0xC1, 0xC2):
            out['baseline'] = False
        elif m == 0xDD:
            out['dri'] = struct.unpack_from('>H', buf, i + 4)[0]
        elif m == 0xDA:
            p = i + 2 + seglen
            while p + 1 < n:
                if buf[p] == 0xFF:
                    if 0xD0 <= buf[p + 1] <= 0xD7:
                        out['restarts'] += 1
                    elif buf[p + 1] == 0xD9:
                        break
                p += 1
            break
        i += 2 + seglen
    return out


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
