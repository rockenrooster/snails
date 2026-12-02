#!/usr/bin/env python3
"""Extract the Snails Palm OS distribution into build/gamedata.

Two container layouts are involved:

  * Snails480x320.prc is a Palm OS *resource* database, but with a 10-byte
    record table (4CC type, u16 id, u32 offset) instead of the 8-byte record
    layout you would find in a plain PDB.
  * SnailsCDataDB480.pdb / SnailsDDataDB480x320.pdb are plain Palm databases
    (8-byte record table: u32 offset, u8 attr, u24 uid) whose 32 KiB records
    concatenate into one blob.  CData is an ARM Windows-CE PE, DData is a ZIP.

Usage:  python tools/extract.py [--root .] [--out build/gamedata]
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import struct
import sys
import zipfile

PRC_NAME = "Snails480x320.prc"
CDATA_NAME = "SnailsCDataDB480.pdb"
DDATA_NAME = "SnailsDDataDB480x320.pdb"


# --------------------------------------------------------------------------- #
# Palm containers
# --------------------------------------------------------------------------- #
def read_header(buf: bytes) -> dict:
    if len(buf) < 78:
        raise ValueError("not a Palm database: file shorter than 78-byte header")
    return {
        "name": buf[0:32].rstrip(b"\0").decode("latin-1"),
        "attributes": struct.unpack(">H", buf[32:34])[0],
        "version": struct.unpack(">H", buf[34:36])[0],
        "created": struct.unpack(">I", buf[36:40])[0],
        "modified": struct.unpack(">I", buf[40:44])[0],
        "type": buf[60:64].decode("latin-1"),
        "creator": buf[64:68].decode("latin-1"),
        "num_records": struct.unpack(">H", buf[76:78])[0],
    }


def read_resource_db(buf: bytes) -> dict:
    """The 10-byte-entry variant used by Snails480x320.prc."""
    hdr = read_header(buf)
    entries = []
    for i in range(hdr["num_records"]):
        o = 78 + i * 10
        rtype = buf[o:o + 4].decode("latin-1")
        rid = struct.unpack(">H", buf[o + 4:o + 6])[0]
        roff = struct.unpack(">I", buf[o + 6:o + 10])[0]
        entries.append({"type": rtype, "id": rid, "offset": roff})
    # Data starts after the table (plus two alignment bytes on this file).
    first = min(e["offset"] for e in entries)
    if not (78 + hdr["num_records"] * 10) <= first <= 78 + hdr["num_records"] * 10 + 8:
        raise ValueError("unexpected resource data start 0x%x" % first)
    entries.sort(key=lambda e: e["offset"])
    for i, e in enumerate(entries):
        e["size"] = (entries[i + 1]["offset"] if i + 1 < len(entries) else len(buf)) - e["offset"]
        e["data"] = buf[e["offset"]:e["offset"] + e["size"]]
    hdr["resources"] = entries
    return hdr


def read_pdb(buf: bytes) -> dict:
    """Plain Palm database; records concatenate into a single blob."""
    hdr = read_header(buf)
    offsets = []
    for i in range(hdr["num_records"]):
        o = 78 + i * 8
        offsets.append(struct.unpack(">I", buf[o:o + 4])[0])
    records = []
    for i, off in enumerate(offsets):
        end = offsets[i + 1] if i + 1 < len(offsets) else len(buf)
        if end < off or off > len(buf):
            raise ValueError("bad record table at record %d (0x%x..0x%x)" % (i, off, end))
        records.append(buf[off:end])
    hdr["records"] = records
    hdr["blob"] = b"".join(records)
    return hdr


# --------------------------------------------------------------------------- #
# PE sanity checks (no external deps)
# --------------------------------------------------------------------------- #
def pe_info(img: bytes) -> dict:
    if img[:2] != b"MZ":
        raise ValueError("not a PE image (missing MZ)")
    e_lfanew = struct.unpack("<I", img[0x3C:0x40])[0]
    if img[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        raise ValueError("not a PE image (missing PE signature)")
    coff = e_lfanew + 4
    machine, nsec, _ts, _sym, _nsym, optsz, chars = struct.unpack("<HHIIIHH", img[coff:coff + 20])
    opt = coff + 20
    magic = struct.unpack("<H", img[opt:opt + 2])[0]
    ep = struct.unpack("<I", img[opt + 16:opt + 20])[0]
    image_base = struct.unpack("<I", img[opt + 28:opt + 32])[0]
    sect_align, file_align = struct.unpack("<II", img[opt + 32:opt + 40])
    size_image, size_hdr = struct.unpack("<II", img[opt + 56:opt + 64])
    subsystem = struct.unpack("<H", img[opt + 68:opt + 70])[0]
    ndirs = struct.unpack("<I", img[opt + 92:opt + 96])[0]
    dirs = [struct.unpack("<II", img[opt + 96 + 8 * i:opt + 104 + 8 * i]) for i in range(min(ndirs, 16))]
    sections = []
    sec = opt + optsz
    for i in range(nsec):
        s = img[sec + i * 40: sec + (i + 1) * 40]
        name = s[0:8].rstrip(b"\0").decode("latin-1")
        vsize, va, rawsize, rawptr = struct.unpack("<IIII", s[8:24])
        sections.append({"name": name, "vsize": vsize, "va": va, "rawsize": rawsize, "rawptr": rawptr})
    info = {
        "machine": machine,
        "characteristics": chars,
        "magic": magic,
        "entry": ep,
        "image_base": image_base,
        "section_alignment": sect_align,
        "file_alignment": file_align,
        "size_of_image": size_image,
        "size_of_headers": size_hdr,
        "subsystem": subsystem,
        "dirs": dirs,
        "sections": sections,
        "end_of_raw": max(s["rawptr"] + s["rawsize"] for s in sections),
        "imports": dirs[1],
        "exports": dirs[0],
        "relocs": dirs[5],
    }
    if machine != 0x01C0:
        raise ValueError("expected IMAGE_FILE_MACHINE_ARM (0x1C0), got 0x%04X" % machine)
    if img[info["end_of_raw"]:].strip(b"\0"):
        raise ValueError("trailing data after last section")
    return info


# --------------------------------------------------------------------------- #
def main() -> int:
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=os.path.dirname(here))
    ap.add_argument("--out", default=os.path.join("build", "gamedata"))
    args = ap.parse_args()

    root = os.path.abspath(args.root)
    out = os.path.abspath(os.path.join(root, args.out))
    os.makedirs(out, exist_ok=True)

    summary = {}

    # ---- PRC -------------------------------------------------------------- #
    prc_raw = open(os.path.join(root, PRC_NAME), "rb").read()
    prc = read_resource_db(prc_raw)
    prc_dir = os.path.join(out, "prc")
    os.makedirs(prc_dir, exist_ok=True)
    for e in prc["resources"]:
        fn = "%s_%04d.bin" % (e["type"].replace(" ", "_"), e["id"])
        with open(os.path.join(prc_dir, fn), "wb") as f:
            f.write(e["data"])
    code1 = next(e for e in prc["resources"] if e["type"] == "code" and e["id"] == 1)
    summary["prc"] = {
        "name": prc["name"], "type": prc["type"], "creator": prc["creator"],
        "resources": [{"type": e["type"], "id": e["id"], "size": e["size"]} for e in prc["resources"]],
        "code1_sha1": hashlib.sha1(code1["data"]).hexdigest(),
    }

    # ---- CData (ARM PE) --------------------------------------------------- #
    cdata_raw = open(os.path.join(root, CDATA_NAME), "rb").read()
    cdata = read_pdb(cdata_raw)
    engine = cdata["blob"]
    info = pe_info(engine)
    engine = engine[:info["end_of_raw"]]
    with open(os.path.join(out, "engine.bin"), "wb") as f:
        f.write(engine)
    summary["engine"] = {
        "source_records": len(cdata["records"]),
        "blob_size": len(cdata["blob"]), "size": len(engine),
        "sha1": hashlib.sha1(engine).hexdigest(),
        "pe": info,
    }

    # ---- DData (ZIP) ------------------------------------------------------ #
    ddata_raw = open(os.path.join(root, DDATA_NAME), "rb").read()
    ddata = read_pdb(ddata_raw)
    zbytes = ddata["blob"]
    if zbytes[:2] != b"PK":
        raise ValueError("DData blob is not a ZIP")
    with open(os.path.join(out, "data.zip"), "wb") as f:
        f.write(zbytes)
    z = zipfile.ZipFile(io.BytesIO(zbytes))
    assets = {}
    asset_root = os.path.join(out, "assets")
    for zi in z.infolist():
        if zi.is_dir():
            continue
        dest = os.path.join(asset_root, *zi.filename.replace("\\", "/").split("/"))
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        data = z.read(zi)
        with open(dest, "wb") as f:
            f.write(data)
        assets[zi.filename] = {"size": len(data), "method": zi.compress_type,
                               "crc": "%08x" % zi.CRC, "sha1": hashlib.sha1(data).hexdigest()}
    summary["assets"] = {"count": len(assets), "records": len(ddata["records"]),
                         "blob_size": len(zbytes), "files": assets}
    with open(os.path.join(out, "index.json"), "w") as f:
        json.dump(summary, f, indent=1)

    # ---- Report ----------------------------------------------------------- #
    print("PRC  : %s type=%s creator=%s resources=%d"
          % (prc["name"], prc["type"], prc["creator"], len(prc["resources"])))
    print("       " + ", ".join("%s#%d(%d)" % (e["type"], e["id"], e["size"]) for e in prc["resources"]))
    print("ENGINE: %d bytes (from %d records), ARM PE entry 0x%X imagebase 0x%X, "
          "%d sections, %d reloc dir RVA 0x%X"
          % (len(engine), len(cdata["records"]), info["entry"], info["image_base"],
             len(info["sections"]), info["dirs"][5][1], info["dirs"][5][0]))
    print("ASSETS: %d files, %d bytes uncompressed, %d records"
          % (len(assets), sum(a["size"] for a in assets.values()), len(ddata["records"])))
    print("OUT   :", out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
