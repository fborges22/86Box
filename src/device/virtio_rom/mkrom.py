#!/usr/bin/env python3
#
# 86Box    A hypervisor and IBM PC system emulator that specializes in
#          running old operating systems and software designed for IBM
#          PC systems and compatibles from 1981 through fairly recent
#          system designs based on the PCI bus.
#
#          This file is part of the 86Box distribution.
#
#          Builds the VirtIO boot ROMs from virtio_rom.asm with NASM.
#          86Box loads them from its ROM directory, as hdd/virtio/*.bin
#          (they are in the roms repository); write them there with:
#
#              python3 src/device/virtio_rom/mkrom.py <roms directory>
#
# Authors: Felipe Andrade Allemand Borges
#
#          Copyright 2026 Felipe Andrade Allemand Borges.
#
import os
import subprocess
import sys
import tempfile

HERE   = os.path.dirname(os.path.abspath(__file__))
SOURCE = os.path.join(HERE, "virtio_rom.asm")

ROMS = [
    ("virtio_blk",  []),
    ("virtio_scsi", ["-DSCSI"]),
]


def build(defines):
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "rom.bin")
        subprocess.run(["nasm", "-f", "bin", "-Werror", *defines, "-o", out, SOURCE], check=True)
        data = bytearray(open(out, "rb").read())

    if data[0:2] != b"\x55\xaa":
        sys.exit("mkrom: no ROM signature")

    # Whole 512-byte blocks, with a spare last byte for the checksum.
    size = (len(data) + 1 + 511) // 512 * 512
    if size > 0x10000:
        sys.exit("mkrom: the ROM is larger than 64 KB")
    data += bytes(size - len(data))
    blocks = size // 512
    data[2] = blocks

    pcir = data[0x18] | (data[0x19] << 8)
    if data[pcir:pcir + 4] != b"PCIR":
        sys.exit("mkrom: no PCI data structure")
    data[pcir + 0x10] = blocks & 0xff
    data[pcir + 0x11] = blocks >> 8

    pnp = data[0x1a] | (data[0x1b] << 8)
    if data[pnp:pnp + 4] != b"$PnP":
        sys.exit("mkrom: no PnP header")
    pnp_len = data[pnp + 5] * 16
    data[pnp + 9] = 0
    data[pnp + 9] = (-sum(data[pnp:pnp + pnp_len])) & 0xff

    data[-1] = 0
    data[-1] = (-sum(data)) & 0xff
    assert sum(data) & 0xff == 0
    return bytes(data)


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: mkrom.py <roms directory>")
    outdir = os.path.join(sys.argv[1], "hdd", "virtio")
    os.makedirs(outdir, exist_ok=True)

    for name, defines in ROMS:
        data = build(defines)
        out  = os.path.join(outdir, name + ".bin")
        with open(out, "wb") as f:
            f.write(data)
        print(f"{out}: {len(data)} bytes")


if __name__ == "__main__":
    main()
