#!/usr/bin/env python3
"""Labelled 68k listing of the Firefly/PalmGOS extender (dev aid).

The extender in Snails480x320.prc is the only specification of the runtime ABI
that the ARM engine was built against, so being able to read it easily matters.
This tool:

  * decodes the code resource with capstone m68k, coping with the inline A-line
    trap words that capstone cannot decode on its own (``4E4F Axxx``),
  * names every Palm OS trap from the SDK's CoreTraps.h (fetched once, cached),
  * resolves the compiler's long-call trampolines (``pea x(pc); pea y(pc);
    addi.l #d,(a7); rts``) into a real target address and a label,
  * prints 4CC constants (``#1D...`` immediates) as text,
  * emits a symbol table so functions can be referred to by address.

Usage:
    python tools/disasm68k.py --start 0x1d00 --end 0x1f60
    python tools/disasm68k.py --function 0x2b0b
    python tools/disasm68k.py --symbols
"""
from __future__ import annotations

import argparse
import json
import os
import re
import struct
import sys
import urllib.request

import capstone

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CACHE = os.path.join(ROOT, "build", "coretraps.json")
TRAPS_URL = ("https://raw.githubusercontent.com/jichu4n/palm-os-sdk/master/"
             "sdk-5r3/include/Core/CoreTraps.h")

# Extender entry points verified while writing docs/abi.md.  Only names that
# were actually read out of the code are listed; everything else stays numeric.
KNOWN = {
    0x00161: "runtime_error",
    0x00263: "runtime_error_noalert",
    0x014f7: "fatal_error_dialog",
    0x01de9: "cmd0_scratch_alloc",
    0x01e28: "engine_cmd1_init",
    0x02b0b: "pce_native_call",
    0x02cc9: "engine_cmd0_ping",
    0x02cef: "engine_cmd1_dispatch",
    0x02d47: "engine_cmd2_message",
    0x02d69: "engine_cmd5_sound",
    0x02d8b: "engine_cmd6_frame",
    0x02db9: "engine_cmd3_input",
    0x02e45: "engine_pen_event",
    0x02ef7: "engine_cmd4_exit",
    0x02594: "heap_init",
    0x04701: "heap_chunk_provider",
    0x04881: "heap_chunk_record_write",
}


def load_traps() -> dict:
    if os.path.exists(CACHE):
        raw = json.load(open(CACHE))
    else:
        try:
            text = urllib.request.urlopen(TRAPS_URL, timeout=30).read().decode("latin-1")
        except Exception as exc:                      # offline: degrade gracefully
            print("warning: no trap table (%s)" % exc, file=sys.stderr)
            return {}
        raw = {}
        for line in text.splitlines():
            m = re.match(r"\s*#define\s+(sysTrap\w+)\s+(0xA[0-9A-Fa-f]+)", line)
            if m:
                raw[m.group(1)] = int(m.group(2), 16)
        os.makedirs(os.path.dirname(CACHE), exist_ok=True)
        json.dump(raw, open(CACHE, "w"))
    return {int(v): k for k, v in raw.items()} if isinstance(list(raw.values())[0], int) else raw


def fourcc(v: int) -> str | None:
    b = struct.pack(">I", v & 0xFFFFFFFF)
    if all(0x20 <= c < 0x7F for c in b):
        return b.decode("ascii")
    return None


def decode(blob: bytes, base: int) -> list:
    md = capstone.Cs(capstone.CS_ARCH_M68K, capstone.CS_MODE_BIG_ENDIAN)
    out, pos = [], 0
    while pos < len(blob):
        got = False
        for ins in md.disasm(blob[pos:pos + 16], base + pos):
            out.append({"addr": ins.address, "bytes": ins.bytes.hex(),
                        "mnemonic": ins.mnemonic, "op": ins.op_str})
            pos += ins.size
            got = True
            break
        if not got:
            w = struct.unpack(">H", blob[pos:pos + 2])[0]
            out.append({"addr": base + pos, "bytes": blob[pos:pos + 2].hex(),
                        "mnemonic": "SYSCALL", "op": "0x%04X" % w})
            pos += 2
    return out


def annotate(listing: list, traps: dict) -> None:
    """Turn ``trap #15`` + inline word into a named SYSCALL row."""
    for i, ins in enumerate(listing):
        if ins["mnemonic"] == "trap" and ins["op"] == "#$f" and i + 1 < len(listing):
            nxt = listing[i + 1]
            if nxt["mnemonic"] != "SYSCALL":
                continue
            value = int(nxt["op"], 16)
            name = traps.get(value, "")
            nxt["mnemonic"] = "SYSCALL"
            nxt["op"] = "0x%04X %s" % (value, name)
            nxt["trap"] = value
    # Resolve long-call trampolines.
    for i in range(len(listing) - 3):
        a, b, c, d = listing[i:i + 4]
        if (a["mnemonic"] == "pea.l" and a["op"].endswith("(pc)") and
                b["mnemonic"] == "pea.l" and b["op"].endswith("(pc)") and
                c["mnemonic"].startswith("addi") and c["op"].endswith("(a7)")):
            y = int(b["op"].split("$")[1].split("(")[0], 16)
            z = int(c["op"].split("#$")[1].split(",")[0], 16)
            if z >= 0x80000000:
                z -= 0x100000000
            a["call"] = (y + z) & 0xFFFFFFFF


def render(listing: list, start: int, end: int, symbols: bool = True) -> None:
    for ins in listing:
        if not (start <= ins["addr"] <= end):
            continue
        if symbols and ins["addr"] in KNOWN:
            print("\n; --- %s ---" % KNOWN[ins["addr"]])
        note = ""
        if "trap" in ins:
            note = ""
        elif ins["mnemonic"] in ("move.l", "cmpi.l") and "#$" in ins["op"]:
            imm = ins["op"].split("#$")[1].split(",")[0]
            try:
                tag = fourcc(int(imm, 16))
            except ValueError:
                tag = None
            if tag:
                note = "  ; '%s'" % tag
        if "call" in ins:
            tgt = ins["call"]
            note += "  ; -> 0x%X %s" % (tgt, KNOWN.get(tgt, ""))
        print("%05X: %-10s %-9s %s%s" % (ins["addr"], ins["bytes"], ins["mnemonic"], ins["op"], note))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--prc", default=os.path.join(ROOT, "Snails480x320.prc"))
    ap.add_argument("--start", type=lambda s: int(s, 0), default=0xDD)
    ap.add_argument("--end", type=lambda s: int(s, 0), default=0x4BFF)
    ap.add_argument("--function", type=lambda s: int(s, 0))
    ap.add_argument("--symbols", action="store_true")
    ap.add_argument("--no-symbols", action="store_true")
    args = ap.parse_args()

    if args.symbols:
        for addr, name in sorted(KNOWN.items()):
            print("0x%05X %s" % (addr, name))
        return 0

    data = open(args.prc, "rb").read()
    listing = decode(data[0xDD:0x4BFF], 0xDD)
    traps = load_traps()
    annotate(listing, traps)
    start, end = args.start, args.end
    if args.function is not None:
        start, end = args.function, args.function + 0x400
    render(listing, start, end, symbols=not args.no_symbols)
    return 0


if __name__ == "__main__":
    sys.exit(main())
