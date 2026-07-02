#!/usr/bin/env python3
"""Validate that the R900 trailing "extra" field is Reed-Solomon parity.

Hypothesis (from rtlamr r900.go + r900/gf/gf.go — bemasher/rtlamr):
  - The 105-bit payload is 21 symbols over GF(32), poly 37 (x^5+x^2+1), generator 2.
  - Symbols 0..15 (80 bits) are the data fields; symbols 16..20 (25 bits) are RS parity.
  - Codeword: rsBuf[31] with data at [0..15], zeros at [16..25], parity at [26..30]
    (shortened RS(31,26), 5 parity symbols -> min distance 6).
  - Valid frame <=> all 5 syndromes zero, S_i = C(alpha^(29+i)) for i = 0..4.

rtl_433's neptune_r900.c extracts only 104 bits, so its "extra" field is the first
24 of the 25 parity bits. This script checks the hypothesis two ways:

  1. corpus bitbuffer (full chip stream incl. the 105th bit): direct syndrome check.
  2. rtl_433 oracle JSON logs (fields + 24-bit extra): brute the missing last bit;
     the hypothesis holds iff EXACTLY ONE of the two candidates zeroes the syndromes.

Usage: python3 rs_check.py [oracle.log|bitbuffer.json ...]
       (no args: runs the r900-test-harness corpus + all results/*oracle* logs)
"""
import glob
import json
import os
import sys

ORDER, POLY = 32, 37
EXP = [0] * 62
LOG = [0] * 32


def _init_field():
    x = 1
    for i in range(31):
        EXP[i] = EXP[i + 31] = x
        LOG[x] = i
        # multiply x by generator 2 in GF(32)/poly37
        x <<= 1
        if x & ORDER:
            x ^= POLY
    LOG[0] = 31


_init_field()


def gf_mul(a, b):
    if a == 0 or b == 0:
        return 0
    return EXP[LOG[a] + LOG[b]]


def syndromes(msg, count=5, offset=29):
    out = []
    for i in range(count):
        alpha = EXP[(offset + i) % 31]
        syn = msg[0]
        for v in msg[1:]:
            syn = gf_mul(syn, alpha) ^ v
        out.append(syn)
    return out


def check_symbols(sym21):
    """sym21: 21 GF(32) symbols. True iff all 5 syndromes are zero."""
    buf = list(sym21[:16]) + [0] * 10 + list(sym21[16:21])
    return syndromes(buf) == [0] * 5


def bits_to_symbols(bits105):
    return [int(bits105[i * 5:i * 5 + 5], 2) for i in range(21)]


# nibble (4 chips) -> base-6 digit, per the R900 2-of-4 constant-weight code
MAP16TO6 = {0x3: 0, 0x5: 1, 0x6: 2, 0xC: 3, 0xA: 4, 0x9: 5}


def check_bitbuffer(path):
    d = json.load(open(path))
    row = d["bitbuffer_rows"][0]
    nbits = int(row[1:row.index("}")])
    hexs = row[row.index("}") + 1:]
    bits = bin(int(hexs, 16))[2:].zfill(len(hexs) * 4)[:nbits]
    # anchor exactly as rtl_433 does: on the 1-bit-shifted preamble 55 55 55 a9 66 69 65
    pre = "".join(format(b, "08b") for b in [0x55, 0x55, 0x55, 0xA9, 0x66, 0x69, 0x65])
    at = bits.find(pre)
    assert at >= 0, "preamble not found"
    chips = bits[at + len(pre): at + len(pre) + 168]
    syms = []
    for c in range(21):
        byte = int(chips[c * 8:c * 8 + 8], 2)
        hi, lo = MAP16TO6.get(byte >> 4), MAP16TO6.get(byte & 0xF)
        assert hi is not None and lo is not None, f"bad chip nibble in symbol {c}"
        sym = 6 * hi + lo
        assert sym <= 31, f"symbol {c} out of GF(32) range: {sym}"
        syms.append(sym)
    # sanity: the id recovered from the symbols must match the capture's expected id
    bits105 = "".join(format(s, "05b") for s in syms)
    got_id = int(bits105[:32], 2)
    assert got_id == d["expected"]["id"], f"id mismatch: {got_id} != {d['expected']['id']}"
    ok = check_symbols(syms)
    print(f"  bitbuffer {os.path.basename(path)}: id={d['expected']['id']} "
          f"parity_syms={syms[16:]} -> {'RS OK' if ok else 'RS FAIL'}")
    return ok


def frame_to_bits104(f):
    """Rebuild the first 104 payload bits from a rtl_433 oracle JSON frame."""
    b = [0] * 13
    mid = f["id"]
    b[0], b[1], b[2], b[3] = mid >> 24 & 255, mid >> 16 & 255, mid >> 8 & 255, mid & 255
    b[4] = f["unkn1"]
    b[5] = (f["unkn2"] << 5) | (f["nouse"] << 2) | f["backflow"]
    c = f["consumption"]
    b[6], b[7], b[8] = c >> 16 & 255, c >> 8 & 255, c & 255
    b[9] = (f["unkn3"] << 5) | (f["leak"] << 2) | f["leaknow"]
    extra = int(f["extra"], 16)
    b[10], b[11], b[12] = extra >> 16 & 255, extra >> 8 & 255, extra & 255
    return "".join(format(x, "08b") for x in b)


def check_oracle(paths):
    frames, seen = [], set()
    for p in paths:
        for line in open(p, errors="replace"):
            line = line.strip()
            if '"Neptune-R900"' not in line or '"extra"' not in line:
                continue
            try:
                f = json.loads(line[line.index("{"):])
            except (ValueError, KeyError):
                continue
            key = (f["id"], f["consumption"], f["extra"])
            if key in seen:
                continue
            seen.add(key)
            frames.append(f)
    ok = amb = fail = 0
    meters = set()
    for f in frames:
        bits104 = frame_to_bits104(f)
        hits = [lb for lb in "01" if check_symbols(bits_to_symbols(bits104 + lb))]
        if len(hits) == 1:
            ok += 1
            meters.add(f["id"])
        elif len(hits) == 2:
            amb += 1
        else:
            fail += 1
            print(f"  RS FAIL: id={f['id']} cons={f['consumption']} extra={f['extra']}")
    print(f"  oracle frames: {len(frames)} unique -> {ok} RS-valid (exactly one last-bit), "
          f"{amb} ambiguous, {fail} fail; {len(meters)} distinct meters")
    return fail == 0 and ok > 0


if __name__ == "__main__":
    args = sys.argv[1:]
    here = os.path.dirname(os.path.abspath(__file__))
    if not args:
        args = glob.glob(os.path.expanduser(
            "~/workspace/r900-test-harness/corpus/*.bitbuffer.json"))
        args += glob.glob(os.path.join(here, "results", "*oracle*.log"))
        args += glob.glob(os.path.join(here, "results", "*", "oracle_*.txt"))
    bb = [a for a in args if a.endswith(".bitbuffer.json")]
    logs = [a for a in args if not a.endswith(".bitbuffer.json")]
    allok = True
    for p in bb:
        allok &= check_bitbuffer(p)
    if logs:
        allok &= check_oracle(logs)
    print("VERDICT:", "RS(31,26)/GF(32) parity CONFIRMED" if allok else "hypothesis NOT confirmed")
