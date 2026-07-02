#!/usr/bin/env python3
"""Cross-validate the RS(31,26) parity check against ON-DEVICE SX1276 captures.

Answers: is the bitstream the firmware recovers (RSSI envelope -> bit-clock recovery ->
chip stream) the SAME stream the RS check was validated on (RTL-SDR / rtl_433 data)?
This replays the firmware's exact decode path (preamble anchor, base-6 alphabet map,
21-symbol extraction, RS syndromes) over raw RegRssiValue captures taken by the LoRa32
itself, so any preamble/alignment/stripping difference between the two paths shows up
as an RS failure on a frame whose fields decode correctly.

Usage: python3 rs_check_device.py [captures.txt]
       (default: results/2026-06-29-optionb-DECODED-captures.txt)
"""
import os
import sys

from rs_check import check_symbols  # the validated GF(32)/RS implementation

BIT_US = 30.5176
PREAMBLE = "".join(format(b, "08b") for b in [0x55, 0x55, 0x55, 0xA9, 0x66, 0x69, 0x65])
MAP16TO6 = {0x3: 0, 0x5: 1, 0x6: 2, 0xC: 3, 0xA: 4, 0x9: 5}


def parse(path):
    out, dt = [], 4.0
    for line in open(path):
        line = line.strip()
        if line.startswith("#") and "dt=" in line:
            dt = float(line.split("dt=")[1].split("us")[0])
        elif line.startswith("CAP:"):
            h = line[4:]
            out.append((dt, [int(h[i:i + 2], 16) for i in range(0, len(h) - 1, 2)]))
    return out


def median3(v):
    o = v[:]
    for i in range(1, len(v) - 1):
        o[i] = sorted((v[i - 1], v[i], v[i + 1]))[1]
    return o


def recover(vals, thresh, spb, phase):
    bits, guard = [], spb * 0.25
    k = 0
    while True:
        ia, ib = int(phase + k * spb + guard), int(phase + (k + 1) * spb - guard)
        if ib >= len(vals):
            break
        on = sum(1 for i in range(ia, ib + 1) if vals[i] < thresh)
        bits.append(1 if on * 2 >= (ib - ia + 1) else 0)
        k += 1
    return "".join(map(str, bits))


def firmware_decode(bits):
    """The firmware's r900_decode: anchor, alphabet, symbols. Returns (fields, syms) or None."""
    at = bits.find(PREAMBLE)
    while at >= 0:
        chips = bits[at + 56: at + 56 + 168]
        if len(chips) < 168:
            return None
        syms = []
        for c in range(21):
            byte = int(chips[c * 8:c * 8 + 8], 2)
            hi, lo = MAP16TO6.get(byte >> 4), MAP16TO6.get(byte & 0xF)
            if hi is None or lo is None or 6 * hi + lo > 31:
                syms = None
                break
            syms.append(6 * hi + lo)
        if syms:
            b105 = "".join(format(s, "05b") for s in syms)
            fields = {"id": int(b105[0:32], 2), "consumption": int(b105[48:72], 2)}
            return fields, syms
        at = bits.find(PREAMBLE, at + 1)
    return None


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        here, "results", "2026-06-29-optionb-DECODED-captures.txt")
    bursts = parse(path)
    print(f"{len(bursts)} on-device SX1276 captures from {os.path.basename(path)}")
    total_rs_ok = total_rs_fail = 0
    for bi, (dt, vals) in enumerate(bursts):
        vals = median3(vals)
        mn = min(vals)
        noise = sorted(vals)[int(len(vals) * 0.9)]
        glob_mid = (mn + noise) // 2
        active = [i for i, x in enumerate(vals) if x < glob_mid]
        lo, hi = (active[0], active[-1]) if active else (0, len(vals) - 1)
        region = vals[lo:hi + 1]
        rmn, roff = min(region), sorted(region)[int(len(region) * 0.75)]
        spb0 = BIT_US / dt
        # collect EVERY alphabet-valid recovery across the sweep, not just the first
        seen = {}
        for frac in (0.30, 0.40, 0.45, 0.50, 0.55, 0.60, 0.70):
            thresh = int(rmn + frac * (roff - rmn))
            for spb in (spb0 * 0.98, spb0 * 0.99, spb0, spb0 * 1.01, spb0 * 1.02):
                for phase in [p * 0.5 for p in range(0, int(2 * spb) + 1)]:
                    got = firmware_decode(recover(vals, thresh, spb, phase))
                    if got:
                        key = tuple(got[1])
                        seen.setdefault(key, got[0])
        if not seen:
            print(f"burst {bi}: no alphabet-valid recovery in sweep")
            continue
        for syms, fields in seen.items():
            ok = check_symbols(list(syms))
            total_rs_ok += ok
            total_rs_fail += (not ok)
            print(f"burst {bi}: id={fields['id']} consumption={fields['consumption']} "
                  f"parity={list(syms[16:])} -> {'RS OK' if ok else '** RS FAIL **'}")
    print(f"\ndevice-bitstream verdict: {total_rs_ok} RS-valid, {total_rs_fail} RS-fail "
          f"-> {'SAME stream, validation carries over' if total_rs_fail == 0 and total_rs_ok else 'MISMATCH — investigate'}")


if __name__ == "__main__":
    main()
