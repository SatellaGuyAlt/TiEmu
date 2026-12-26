#!/usr/bin/env python3
"""Build a raw 30 GB TiVo Series 1 disk image from a Sony SVR-2000 TBK.

Layout (standard Series 1 Apple Partition Map):
  sector 0        TiVo volume header from the TBK header
  sectors 1..63   Apple Partition Map entries, one per sector
  1..11           Bootstrap, Kernel, Root, backup copies, Swap, Var,
                  MFS application region, MFS media region

The TBK stores partitions 2, 3, 4 and 10 as zlib streams in Series 1 disk
order.  Partition 11 data is stored as records in the tail area; each record
is placed at its MFS volume sector inside partition 11.

Usage:
  python3 tools/build_sony_disk.py SONY.tbk sony_disk.img [--force]

The output is a sparse file with a logical size of 31,742,001,152 bytes
(about 29.6 GiB).  On Windows the script runs "fsutil sparse setflag" so the
empty areas do not use physical disk space.  On Linux holes stay sparse.
Convert it to qcow2 afterwards with qemu-img:

  qemu-img convert -c -O qcow2 sony_disk.img sony_disk.qcow2
"""

import argparse
import os
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

from tbk_extract import FIRST_STREAM_OFFSET, partition_info, read_header, swap16

SECTOR = 512
P11_START = 2113600
P11_FIRST_VOL = 1048576
P11_SECTORS = 59882496

PARTITIONS = [
    (1,  "Apple",        "Apple_partition_map", 1,          63),
    (2,  "Bootstrap 1",  "Image",               64,         4096),
    (3,  "Kernel 1",     "Image",               4160,       4096),
    (4,  "Root 1",       "Ext2",                8256,       262144),
    (5,  "Bootstrap 2",  "Image",               270400,     4096),
    (6,  "Kernel 2",     "Image",               274496,     4096),
    (7,  "Root 2",       "Ext2",                278592,     262144),
    (8,  "Swap",         "Linux_Swap",          540736,     262144),
    (9,  "Var",          "Ext2",                802880,     262144),
    (10, "MFS app",      "MFS",                 1065024,    1048576),
    (11, "MFS media",    "MFS",                 2113600,    59882496),
]
MAP_BLOCKS = 63
TOTAL_SECTORS = PARTITIONS[-1][3] + PARTITIONS[-1][4]


def apm_entry(map_blocks, start, count, name, ptype):
    e = bytearray(SECTOR)
    struct.pack_into(">HHIII", e, 0, 0x504D, 0, map_blocks, start, count)
    e[16:48] = name.encode("ascii").ljust(32, b"\0")
    e[48:80] = ptype.encode("ascii").ljust(32, b"\0")
    struct.pack_into(">IIIII", e, 80, 0, count, 0x33, 0, 0)
    e[120:128] = b"PowerPC\0"
    return bytes(e)


def write_sparse(f, off, data):
    """Write nonzero 4 KiB runs and leave zero runs as holes."""
    pos = 0
    n = len(data)
    blk = 4096
    while pos < n:
        while pos < n:
            chunk = data[pos:pos + blk]
            if chunk.count(0) != len(chunk):
                break
            pos += len(chunk)
        start = pos
        while pos < n:
            chunk = data[pos:pos + blk]
            if chunk.count(0) == len(chunk):
                break
            pos += len(chunk)
        if pos > start:
            f.seek(off + start)
            f.write(data[start:pos])


def inflate_to_disk(tbk_f, stream_off, comp_size, out_f, out_off, label):
    tbk_f.seek(stream_off)
    do = zlib.decompressobj()
    left = comp_size
    total = 0
    while left:
        chunk = tbk_f.read(min(1 << 20, left))
        if not chunk:
            raise SystemExit("short compressed stream: %s" % label)
        left -= len(chunk)
        data = do.decompress(chunk)
        if data:
            write_sparse(out_f, out_off, data)
            out_off += len(data)
            total += len(data)
        if do.eof:
            break
    if left or not do.eof:
        raise SystemExit("incomplete compressed stream: %s" % label)
    print("  %-15s %10d bytes" % (label, total), flush=True)
    return total


def resolve_arg(p):
    s = os.fspath(p)
    if len(s) >= 3 and s[1] == ":" and s[2] in "/\\":
        return Path(s.replace("\\", "/"))
    return Path(s).resolve()


def native_path(path):
    s = path.as_posix()
    if os.name == "nt":
        return s
    if sys.platform.startswith("cygwin") or "MSYSTEM" in os.environ:
        if len(s) >= 3 and s[0] == "/" and s[2] == "/":
            return s[1].upper() + ":" + s[2:]
    return s


def make_sparse(path):
    windows = (os.name == "nt" or sys.platform.startswith("cygwin")
               or "MSYSTEM" in os.environ)
    if not windows:
        return
    fsutil = shutil.which("fsutil") or r"C:\Windows\System32\fsutil.exe"
    r = subprocess.run([fsutil, "sparse", "setflag", native_path(path)],
                       capture_output=True, text=True)
    if r.returncode != 0:
        path.unlink(missing_ok=True)
        raise SystemExit(
            "could not mark output sparse with fsutil: %s %s\n"
            "Use an output drive that supports sparse files (NTFS, ext4, ...)." %
            (r.stdout.strip(), r.stderr.strip()))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("backup", help="Sony SVR-2000 .tbk restore image")
    ap.add_argument("out", help="output raw disk image")
    ap.add_argument("--force", action="store_true",
                    help="overwrite output file if it exists")
    args = ap.parse_args()

    backup = resolve_arg(args.backup)
    out = resolve_arg(args.out)
    if not backup.is_file():
        raise SystemExit("backup not found: %s" % backup)
    if out.exists():
        if not args.force:
            raise SystemExit("output exists: %s (use --force)" % out)
        out.unlink()

    version, tsn, boot_params, records = read_header(str(backup))
    with open(backup, "rb") as f:
        head = f.read(0x400)
    streams = {}
    off = FIRST_STREAM_OFFSET
    for rec in records:
        part, sectors, comp, kind = partition_info(rec)
        if kind == "zlib":
            streams[part] = (off, comp)
            off += comp
    tail_off = off
    if not all(p in streams for p in (2, 3, 4, 10)):
        raise SystemExit("backup is missing a Sony partition stream: %s" %
                         sorted(streams))

    total = TOTAL_SECTORS * SECTOR
    open(out, "wb").close()
    make_sparse(out)
    with open(backup, "rb") as tf, open(out, "r+b") as of:
        of.truncate(total)
        of.seek(0)
        of.write(head[0xC4:0xC4 + SECTOR])  # sector 0, raw disk order
        for num, name, ptype, start, count in PARTITIONS:
            of.seek(num * SECTOR)
            of.write(swap16(apm_entry(MAP_BLOCKS, start, count, name, ptype)))

        print("writing partitions:", flush=True)
        p2_off = PARTITIONS[1][3] * SECTOR
        p3_off = PARTITIONS[2][3] * SECTOR
        p4_off = PARTITIONS[3][3] * SECTOR
        p6_off = PARTITIONS[5][3] * SECTOR
        p10_off = PARTITIONS[9][3] * SECTOR
        inflate_to_disk(tf, *streams[2], of, p2_off, "p2 bootstrap")
        inflate_to_disk(tf, *streams[3], of, p3_off, "p3 kernel")
        inflate_to_disk(tf, *streams[3], of, p6_off, "p6 kernel 2")
        inflate_to_disk(tf, *streams[4], of, p4_off, "p4 root")
        inflate_to_disk(tf, *streams[10], of, p10_off, "p10 MFS app")

        size = os.path.getsize(backup)
        pos = tail_off
        count = 0
        media_bytes = 0
        while pos < size:
            if pos + 24 > size:
                raise SystemExit("short tail header at 0x%X" % pos)
            tf.seek(pos)
            hdr = tf.read(24)
            ino, dsectors, z2, z3, extsec, z5 = struct.unpack("<6I", hdr)
            dbytes = dsectors * 512
            if extsec < P11_FIRST_VOL:
                raise SystemExit("bad tail extsec %d at 0x%X" % (extsec, pos))
            rel = extsec - P11_FIRST_VOL
            if rel + dsectors > P11_SECTORS:
                raise SystemExit("tail record outside partition 11 at 0x%X" % pos)
            if pos + 24 + dbytes > size:
                raise SystemExit("tail record past end of backup at 0x%X" % pos)
            tf.seek(pos + 24)
            of.seek((P11_START + rel) * SECTOR)
            left = dbytes
            while left:
                chunk = tf.read(min(4 << 20, left))
                if not chunk:
                    raise SystemExit("short tail data at 0x%X" % pos)
                of.write(chunk)
                left -= len(chunk)
            pos += 24 + dbytes
            count += 1
            media_bytes += dbytes
        if pos != size:
            raise SystemExit("tail area was not fully consumed")
        print("  %-15s %10d bytes in %d records (partition 11)" %
              ("p11 media", media_bytes, count), flush=True)
        of.flush()
        os.fsync(of.fileno())

    print("wrote %s (%d bytes, %d sectors)" % (out, total, TOTAL_SECTORS))


if __name__ == "__main__":
    main()
