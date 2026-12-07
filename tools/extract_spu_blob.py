#!/usr/bin/env python3
"""Cut a raw SPU program out of a PPU ELF and wrap it as an SPU ELF.

Some SPU code is embedded in the game's PPU executable as a raw blob rather
than an ELF (e.g. a SPURS policy module handed to cellSpursAddWorkload as
pm/size). extract_spu_images.py only finds embedded ELFs, so such blobs are
never lifted. This tool extracts one by guest virtual address and wraps it with
ps3recomp's wrap_spu_elf, so the normal SPU pipeline (build_spu_workloads
--input) lifts and registers it. The wrapped ELF has a single PT_LOAD holding
exactly the blob, so the pipeline's text fingerprint equals the runtime's
fingerprint of the raw bytes.

Usage:
  python -I extract_spu_blob.py --ps3recomp-tools DIR --elf EBOOT.elf \\
      --vaddr 0x6F7380 --size 11648 --base 0xA00 [--entry 0xA00] --out pm.elf
"""
import argparse
import struct
import sys


def read_segment_bytes(elf: bytes, vaddr: int, size: int) -> bytes:
    if elf[:4] != b"\x7fELF" or elf[4] != 2 or elf[5] != 2:
        sys.exit("expected a 64-bit big-endian (PPU) ELF")
    phoff, = struct.unpack_from(">Q", elf, 0x20)
    phentsize, phnum = struct.unpack_from(">HH", elf, 0x36)
    for i in range(phnum):
        p_type, _, p_offset, p_vaddr, _, p_filesz, _, _ = struct.unpack_from(
            ">IIQQQQQQ", elf, phoff + i * phentsize)
        if p_type == 1 and p_vaddr <= vaddr and vaddr + size <= p_vaddr + p_filesz:
            start = p_offset + (vaddr - p_vaddr)
            return elf[start:start + size]
    sys.exit(f"0x{vaddr:X}+{size} is not inside any PT_LOAD file image")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--ps3recomp-tools", required=True, help="ps3recomp tools/ directory")
    ap.add_argument("--elf", required=True)
    ap.add_argument("--vaddr", type=lambda x: int(x, 0), required=True)
    ap.add_argument("--size", type=lambda x: int(x, 0), required=True)
    ap.add_argument("--base", type=lambda x: int(x, 0), required=True,
                    help="local-store address the runtime loads the blob at")
    ap.add_argument("--entry", type=lambda x: int(x, 0), default=None,
                    help="entry point (default: --base)")
    ap.add_argument("--out", required=True)
    ap.add_argument("--scrub-elf-magic", action="store_true",
                    help="zero any ELF magic inside the payload (after its first 16 bytes): a code "
                         "window that spans packed SPU ELF files would otherwise be taken for "
                         "embedded images by the lift's scanner. Those headers are never executed.")
    args = ap.parse_args()

    sys.path.insert(0, args.ps3recomp_tools)
    from wrap_spu_elf import wrap  # noqa: E402

    blob = read_segment_bytes(open(args.elf, "rb").read(), args.vaddr, args.size)
    if args.scrub_elf_magic:
        b = bytearray(blob)
        at = b.find(b"\x7fELF", 16)
        while at >= 0:
            b[at:at + 4] = b"\0\0\0\0"
            at = b.find(b"\x7fELF", at + 4)
        blob = bytes(b)
    entry = args.base if args.entry is None else args.entry
    with open(args.out, "wb") as f:
        f.write(wrap(blob, base=args.base, entry=entry))
    print(f"extracted 0x{args.vaddr:X}+{args.size} -> {args.out} (base 0x{args.base:X}, entry 0x{entry:X})")


if __name__ == "__main__":
    main()
