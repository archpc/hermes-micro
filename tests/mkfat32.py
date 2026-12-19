#!/usr/bin/env python3
"""Create a fresh, deterministic FAT32 superfloppy image (for Dolphin WiiSD.raw).

Pure Python, standard library only, zero sudo/hdiutil/external tools.
Compatible with Dolphin Wii SD emulation, libfat, and tests/read_fat32_file.py.
"""

import argparse
import os
import struct
import sys


def write_fat32_image(out_path, size_mib=64, volume_label="WIISD", volume_id=0x484D5245):
    if size_mib < 36:
        raise ValueError("FAT32 requires at least 36 MiB with 512 B sectors/1 sec per cluster")

    bps = 512
    total_sectors = (size_mib * 1024 * 1024) // bps
    # 1 sector/cluster for <= 128 MiB guarantees > 65,525 clusters cleanly.
    spc = 1 if size_mib <= 128 else 8
    rsvd = 32
    nfats = 2
    root_clus = 2
    fsinfo_sec = 1
    backup_boot_sec = 6

    # Choose the smallest FAT large enough for all data clusters. Fixed-point
    # iteration can oscillate between adjacent sizes, so stop at the first fit.
    fatsz = 1
    while True:
        data_sectors = total_sectors - rsvd - nfats * fatsz
        total_clusters = data_sectors // spc
        needed = ((total_clusters + 2) * 4 + bps - 1) // bps
        if fatsz >= needed:
            break
        fatsz += 1

    data_sectors = total_sectors - rsvd - nfats * fatsz
    total_clusters = data_sectors // spc
    if total_clusters < 65525 or total_clusters >= 0x0FFFFFF5:
        raise ValueError(f"cluster count {total_clusters} out of FAT32 range")

    label = volume_label.upper().encode("ascii")[:11].ljust(11, b" ")

    # Boot sector (sector 0)
    bpb = bytearray(bps)
    bpb[0:3] = b"\xEB\x58\x90"          # jmpBoot
    bpb[3:11] = b"MSDOS5.0"             # OEMName
    struct.pack_into("<H", bpb, 11, bps)
    bpb[13] = spc
    struct.pack_into("<H", bpb, 14, rsvd)
    bpb[16] = nfats
    struct.pack_into("<H", bpb, 17, 0)  # RootEntCnt (0 for FAT32)
    struct.pack_into("<H", bpb, 19, 0)  # TotSec16 (0 for FAT32)
    bpb[21] = 0xF8                      # Media (fixed/SD)
    struct.pack_into("<H", bpb, 22, 0)  # FATSz16 (0 for FAT32)
    struct.pack_into("<H", bpb, 24, 63) # SecPerTrk
    struct.pack_into("<H", bpb, 26, 255) # NumHeads
    struct.pack_into("<I", bpb, 28, 0)  # HiddSec (superfloppy)
    struct.pack_into("<I", bpb, 32, total_sectors)
    struct.pack_into("<I", bpb, 36, fatsz)
    struct.pack_into("<H", bpb, 40, 0)  # ExtFlags
    struct.pack_into("<H", bpb, 42, 0)  # FSVer
    struct.pack_into("<I", bpb, 44, root_clus)
    struct.pack_into("<H", bpb, 48, fsinfo_sec)
    struct.pack_into("<H", bpb, 50, backup_boot_sec)
    bpb[64] = 0x80                      # DrvNum
    bpb[66] = 0x29                      # BootSig
    struct.pack_into("<I", bpb, 67, volume_id)
    bpb[71:82] = label
    bpb[82:90] = b"FAT32   "
    bpb[510:512] = b"\x55\xAA"

    # FSInfo sector (sector 1)
    fsinfo = bytearray(bps)
    struct.pack_into("<I", fsinfo, 0, 0x41615252)    # LeadSig
    struct.pack_into("<I", fsinfo, 484, 0x61417272)  # StrucSig
    struct.pack_into("<I", fsinfo, 488, total_clusters - 1)  # Free_Count (root uses clus 2)
    struct.pack_into("<I", fsinfo, 492, 3)           # Nxt_Free
    struct.pack_into("<I", fsinfo, 508, 0xAA550000)  # TrailSig

    # First sector of each FAT: reserved entries 0, 1, and EOC for root cluster 2
    fat_head = struct.pack("<III", 0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF)

    parent = os.path.dirname(os.path.abspath(out_path))
    if parent:
        os.makedirs(parent, exist_ok=True)

    image_bytes = total_sectors * bps
    with open(out_path, "wb") as f:
        # Allocate sparse file quickly, then populate metadata sectors
        f.truncate(image_bytes)
        f.seek(0)
        f.write(bpb)
        f.seek(fsinfo_sec * bps)
        f.write(fsinfo)
        f.seek(backup_boot_sec * bps)
        f.write(bpb)
        f.seek((backup_boot_sec + 1) * bps)
        f.write(fsinfo)
        for idx in range(nfats):
            f.seek((rsvd + idx * fatsz) * bps)
            f.write(fat_head)

    return {
        "path": out_path,
        "bytes": image_bytes,
        "total_sectors": total_sectors,
        "sectors_per_cluster": spc,
        "fat_sectors": fatsz,
        "data_clusters": total_clusters,
        "volume_label": label.decode("ascii").rstrip(),
    }


def main():
    ap = argparse.ArgumentParser(description="Create a fresh FAT32 superfloppy image")
    ap.add_argument("out_path", help="Destination image path (e.g., WiiSD.raw)")
    ap.add_argument("--size-mib", type=int, default=64, help="Image size in MiB (default: 64)")
    ap.add_argument("--label", default="WIISD", help="FAT32 volume label (default: WIISD)")
    args = ap.parse_args()

    info = write_fat32_image(args.out_path, size_mib=args.size_mib, volume_label=args.label)
    print(f"FAT32_READY path={info['path']} bytes={info['bytes']} clusters={info['data_clusters']}")


if __name__ == "__main__":
    main()
