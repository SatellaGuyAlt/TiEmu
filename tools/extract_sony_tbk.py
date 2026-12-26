#!/usr/bin/env python3
"""Extract every partition, media record, and root file from a Sony TBK.

The Sony SVR-2000 restore image is a WinMFS MFSLIVEV002 backup.  This tool
reads its header and writes:

  volume_header.bin        sector 0 in Series 1 disk order
  part2_bootstrap.bin      partition 2, raw disk order
  part3_kernel.bin         partition 3, raw disk order
  part4_root_raw.bin       partition 4, raw disk order
  part4_root.ext2          partition 4 with 16-bit pairs unswapped
  part10_mfs_app.bin       partition 10, raw disk order
  part11_media_records/    partition 11 data records from the tail area
  part11_media_records.csv record -> inode / sector / size map
  rootfs/                  unpacked files from part4_root.ext2
  symlinks.csv             symlinks found in the root file system
  extract_info.txt         summary of the backup and its partitions

Usage:
  python3 tools/extract_sony_tbk.py SONY.tbk OUTDIR [--force] [--no-rootfs]
"""

import argparse
import csv
import os
import shutil
import struct
import sys
import zlib
from pathlib import Path

from tbk_extract import (FIRST_STREAM_OFFSET, RECORD_SIZE, partition_info,
                         read_header, swap16, decompress_stream)
from ext2ls import Ext2

def resolve_arg(p):
    s = os.fspath(p)
    if len(s) >= 3 and s[1] == ":" and s[2] in "/\\":
        return Path(s.replace("\\", "/"))
    return Path(s).resolve()


SECTOR = 512
P11_START = 2113600
P11_FIRST_VOL = 1048576
P11_SECTORS = 59882496


def tail_records(backup, records, tail_off):
    """Parse the partition 11 tail area.  Returns (rows, file_size)."""
    size = os.path.getsize(backup)
    rows = []
    pos = tail_off
    with open(backup, "rb") as f:
        while pos < size:
            if pos + 24 > size:
                raise SystemExit("short tail header at 0x%X" % pos)
            f.seek(pos)
            hdr = f.read(24)
            ino, dsectors, z2, z3, extsec, z5 = struct.unpack("<6I", hdr)
            dbytes = dsectors * 512
            if extsec < P11_FIRST_VOL:
                raise SystemExit("bad tail extsec %d at 0x%X" % (extsec, pos))
            rel = extsec - P11_FIRST_VOL
            if rel + dsectors > P11_SECTORS:
                raise SystemExit("tail record outside partition 11 at 0x%X" % pos)
            if pos + 24 + dbytes > size:
                raise SystemExit("tail record past end of backup at 0x%X" % pos)
            rows.append({
                "record": len(rows),
                "inode": ino,
                "sectors": dsectors,
                "bytes": dbytes,
                "extsec": extsec,
                "disk_sector": P11_START + rel,
                "data_offset": pos + 24,
            })
            pos += 24 + dbytes
    if pos != size:
        raise SystemExit("tail area was not fully consumed (pos=%d size=%d)" % (pos, size))
    return rows


def unpack_rootfs(fs, dest):
    """Unpack a normal-order ext2 image into dest.  Returns counts/errors."""
    dest.mkdir(parents=True, exist_ok=True)
    counts = {"files": 0, "dirs": 0, "symlinks": 0, "special": 0, "errors": 0}
    symlink_rows = []
    pending_symlinks = []
    special_rows = []
    error_rows = []
    visited_dirs = set()

    def walk(ino, rel):
        if ino in visited_dirs:
            return
        visited_dirs.add(ino)
        for child_ino, name in fs.entries(ino):
            if name in (".", ".."):
                continue
            safe = name.replace("\\", "_").replace("/", "_")
            if not safe or safe in (".", ".."):
                continue
            child_rel = rel / safe
            try:
                inode = fs.inode(child_ino)
                mode = struct.unpack_from("<H", inode, 0)[0]
                size = struct.unpack_from("<I", inode, 4)[0]
                if fs.rev:
                    hi = struct.unpack_from("<I", inode, 108)[0]
                    size |= hi << 32
                ftype = mode & 0xF000
                out = dest / child_rel
                if ftype == 0x4000:
                    out.mkdir(parents=True, exist_ok=True)
                    counts["dirs"] += 1
                    walk(child_ino, child_rel)
                elif ftype == 0x8000:
                    out.parent.mkdir(parents=True, exist_ok=True)
                    with open(out, "wb") as w:
                        w.write(fs.read(child_ino))
                    if os.name != "nt":
                        try:
                            os.chmod(out, mode & 0o777)
                        except OSError:
                            pass
                    counts["files"] += 1
                elif ftype == 0xA000:
                    if size <= 60:
                        target = inode[40:40 + size].decode("latin1")
                    else:
                        target = fs.read(child_ino).decode("latin1")
                    pending_symlinks.append((child_rel, target))
                    counts["symlinks"] += 1
                else:
                    special_rows.append((child_rel.as_posix(), oct(mode)))
                    counts["special"] += 1
            except Exception as e:
                counts["errors"] += 1
                error_rows.append((child_rel.as_posix(), repr(e)))

    walk(2, Path())
    # Create symlinks after all files exist so relative targets are present.
    for child_rel, target in pending_symlinks:
        out = dest / child_rel
        status = "ok"
        try:
            out.parent.mkdir(parents=True, exist_ok=True)
            os.symlink(target, out)
        except (OSError, NotImplementedError) as e:
            status = "not_created: %s" % e
        symlink_rows.append((child_rel.as_posix(), target, status))
    with open(dest.parent / "symlinks.csv", "w", newline="") as w:
        wr = csv.writer(w)
        wr.writerow(["path", "target", "status"])
        wr.writerows(symlink_rows)
    if special_rows:
        with open(dest.parent / "special_files.csv", "w", newline="") as w:
            wr = csv.writer(w)
            wr.writerow(["path", "mode"])
            wr.writerows(special_rows)
    if error_rows:
        with open(dest.parent / "unpack_errors.txt", "w") as w:
            for path, err in error_rows:
                w.write("%s\t%s\n" % (path, err))
    return counts


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("backup", help="Sony SVR-2000 .tbk restore image")
    ap.add_argument("outdir", help="output directory")
    ap.add_argument("--force", action="store_true",
                    help="remove a non-empty output directory first")
    ap.add_argument("--no-rootfs", action="store_true",
                    help="do not unpack the ext2 root file system")
    args = ap.parse_args()

    backup = resolve_arg(args.backup)
    outdir = resolve_arg(args.outdir)
    if not backup.is_file():
        raise SystemExit("backup not found: %s" % backup)
    if outdir == outdir.parent or outdir == Path.cwd().resolve():
        raise SystemExit("refusing to use this output directory: %s" % outdir)
    if outdir.exists() and any(outdir.iterdir()):
        if not args.force:
            raise SystemExit("output directory is not empty: %s (use --force)" % outdir)
        shutil.rmtree(outdir)
    outdir.mkdir(parents=True, exist_ok=True)

    version, tsn, boot_params, records = read_header(str(backup))
    size = os.path.getsize(backup)
    streams = {}
    stream_off = FIRST_STREAM_OFFSET
    for rec in records:
        part, sectors, comp, kind = partition_info(rec)
        if kind == "zlib":
            streams[part] = (stream_off, comp, sectors)
            stream_off += comp
    tail_off = stream_off
    rows = tail_records(backup, records, tail_off)

    with open(backup, "rb") as tf:
        tf.seek(0xC4)
        boot_page = tf.read(SECTOR)
    (outdir / "volume_header.bin").write_bytes(boot_page)

    names = {
        2: "part2_bootstrap.bin",
        3: "part3_kernel.bin",
        4: "part4_root_raw.bin",
        10: "part10_mfs_app.bin",
    }
    written = {}
    with open(backup, "rb") as tf:
        for part in sorted(streams):
            off, comp, sectors = streams[part]
            out = outdir / names.get(part, "part%d.bin" % part)
            with open(out, "wb") as w:
                n, err = decompress_stream(tf, off, comp, w, swap=False)
            if err:
                raise SystemExit("partition %d: %s" % (part, err))
            written[part] = n

    # Partition 4 is needed both in disk order and normal ext2 order.
    rootfs_counts = None
    root_raw = outdir / "part4_root_raw.bin"
    root_ext2 = outdir / "part4_root.ext2"
    if root_raw.is_file():
        raw = root_raw.read_bytes()
        normal = swap16(raw)
        root_ext2.write_bytes(normal)
        if not args.no_rootfs:
            rootfs_counts = unpack_rootfs(Ext2(normal), outdir / "rootfs")

    media_dir = outdir / "part11_media_records"
    media_dir.mkdir(exist_ok=True)
    csv_path = outdir / "part11_media_records.csv"
    with open(backup, "rb") as tf, open(csv_path, "w", newline="") as cf:
        cw = csv.writer(cf)
        cw.writerow(["record", "file", "inode", "data_sectors", "data_bytes",
                     "extsec", "disk_sector"])
        for row in rows:
            fn = "record_%04d.bin" % row["record"]
            tf.seek(row["data_offset"])
            left = row["bytes"]
            with open(media_dir / fn, "wb") as w:
                while left:
                    chunk = tf.read(min(1 << 20, left))
                    if not chunk:
                        raise SystemExit("short tail data in record %d" % row["record"])
                    w.write(chunk)
                    left -= len(chunk)
            cw.writerow([row["record"], fn, row["inode"], row["sectors"],
                         row["bytes"], row["extsec"], row["disk_sector"]])

    info = []
    info.append("backup: %s" % backup)
    info.append("size: %d bytes" % size)
    info.append("format: MFSLIVEV002")
    info.append("software version: %s" % version)
    info.append("TSN field: %r" % tsn)
    info.append("volume header boot parameters: %r" % boot_params)
    info.append("partitions:")
    for rec in records:
        part, sectors, comp, kind = partition_info(rec)
        if comp:
            info.append("  part %-2d %8d sectors, zlib stream %d bytes" %
                        (part, sectors, comp))
        else:
            info.append("  part %-2d %8d sectors, %s" % (part, sectors, kind))
    info.append("extracted streams:")
    for part in sorted(written):
        info.append("  part %-2d -> %s (%d bytes)" %
                    (part, names.get(part, "part%d.bin" % part), written[part]))
    info.append("partition 11 tail records: %d, data bytes: %d" %
                (len(rows), sum(r["bytes"] for r in rows)))
    info.append("partition 11 record directory: %s" % media_dir.name)
    if rootfs_counts is not None:
        info.append("rootfs unpacked: %s" % rootfs_counts)
    (outdir / "extract_info.txt").write_text("\n".join(info) + "\n")

    print("backup: %s (%d bytes)" % (backup, size))
    print("software version: %s" % version)
    for part in sorted(written):
        print("  part %-2d %10d bytes -> %s" %
              (part, written[part], names.get(part, "part%d.bin" % part)))
    print("  part 11 media records: %d (%d bytes) -> %s/ + %s" %
          (len(rows), sum(r["bytes"] for r in rows), media_dir.name, csv_path.name))
    if rootfs_counts is not None:
        print("  rootfs: %d files, %d dirs, %d symlinks, %d special, %d errors -> rootfs/" %
              (rootfs_counts["files"], rootfs_counts["dirs"],
               rootfs_counts["symlinks"], rootfs_counts["special"],
               rootfs_counts["errors"]))
    print("wrote %s" % outdir)


if __name__ == "__main__":
    main()
