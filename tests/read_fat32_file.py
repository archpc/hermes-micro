#!/usr/bin/env python3
"""Minimal pure-Python FAT32 file extractor for Dolphin WiiSD.raw verification.

Reads actual files by name from a FAT32 image (MBR or superfloppy) without
mounting, sudo, or raw-image string scanning.
"""

import struct
import sys


def read_fat32_file(img_path, filename):
    with open(img_path, "rb") as f:
        mbr = f.read(512)
        # Check for MBR partition table vs superfloppy FAT32 BPB
        if mbr[82:90] == b"FAT32   ":
            part_lba = 0
            bpb = mbr
        else:
            part_lba = struct.unpack_from("<I", mbr, 446 + 8)[0]
            f.seek(part_lba * 512)
            bpb = f.read(512)

        bps = struct.unpack_from("<H", bpb, 11)[0]
        spc = bpb[13]
        rsvd = struct.unpack_from("<H", bpb, 14)[0]
        nfats = bpb[16]
        fatsz = struct.unpack_from("<I", bpb, 36)[0]
        root_clus = struct.unpack_from("<I", bpb, 44)[0]

        fat_off = (part_lba * 512) + (rsvd * bps)
        data_off = fat_off + (nfats * fatsz * bps)
        clus_bytes = spc * bps

        def read_cluster(c):
            f.seek(data_off + (c - 2) * clus_bytes)
            return f.read(clus_bytes)

        def next_cluster(c):
            f.seek(fat_off + c * 4)
            val = struct.unpack("<I", f.read(4))[0] & 0x0FFFFFFF
            return None if val >= 0x0FFFFFF8 or val < 2 else val

        def read_chain(start_c, size=None):
            buf = bytearray()
            c = start_c
            while c is not None:
                buf.extend(read_cluster(c))
                if size is not None and len(buf) >= size:
                    return bytes(buf[:size])
                c = next_cluster(c)
            return bytes(buf)

        # Scan root directory (supports both LFN and 8.3 names)
        root_data = read_chain(root_clus)
        target = filename.upper()
        lfn_parts = []
        for off in range(0, len(root_data), 32):
            ent = root_data[off:off + 32]
            if ent[0] == 0x00:
                break
            if ent[0] == 0xE5:
                lfn_parts.clear()
                continue
            attr = ent[11]
            if attr == 0x0F:  # LFN entry
                chars = ent[1:11] + ent[14:26] + ent[28:32]
                part = chars.decode("utf-16le", errors="ignore").split("\x00")[0]
                lfn_parts.insert(0, part)
                continue
            if attr & 0x08:  # Volume label
                lfn_parts.clear()
                continue
            name8 = ent[0:8].decode("ascii", errors="ignore").rstrip()
            ext3 = ent[8:11].decode("ascii", errors="ignore").rstrip()
            short_name = f"{name8}.{ext3}" if ext3 else name8
            long_name = "".join(lfn_parts)
            lfn_parts.clear()

            if short_name.upper() == target or long_name.upper() == target:
                hi = struct.unpack_from("<H", ent, 20)[0]
                lo = struct.unpack_from("<H", ent, 26)[0]
                start_c = (hi << 16) | lo
                fsize = struct.unpack_from("<I", ent, 28)[0]
                return read_chain(start_c, fsize)

    raise FileNotFoundError(f"{filename} not found in {img_path}")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        print("usage: read_fat32_file.py <WiiSD.raw> <filename>", file=sys.stderr)
        sys.exit(2)
    data = read_fat32_file(sys.argv[1], sys.argv[2])
    sys.stdout.buffer.write(data)
