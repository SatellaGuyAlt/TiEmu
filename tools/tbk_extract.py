#!/usr/bin/env python3
"""Inspect and extract the WinMFS "MFSLIVEV002" backup used by TiVo Series 1.

Findings from UK Series 1 Thomson TiVo v2.5.5 (AltEPG).tbk (see RESTORE_IMAGE.md):

  header (little-endian, written by WinMFS on a PC):
    0x000  magic  "MFSLIVEV002\\0"
    0x020  TiVo service number field, here the text "not set in MFS"
    0x040  software version string, here "2.5.5-01-1-023"
    0x0C4  512-byte copy of the TiVo volume header (block 0), in Series 1
           byte order (16-bit pairs swapped on the drive)
    0x2C4  partition records, 10 x uint32 little-endian each:
             field 0  partition number
             field 3  flag (1)
             field 6  size in 512-byte sectors
             field 8  size of the zlib stream in bytes (parts 2, 3, 4, 10)
   0x38C  start of the first zlib stream; one stream per partition, back to
           back.  The decompressed data is in Series 1 disk byte order, so
           every 16-bit pair is swapped; use --swap to undo that.

Partition 11 has a different record layout (fields 4 and 6 set) and its data
area (from the last header offset) is not a zlib stream.  This tool reports it
but does not decode it.

Usage:
  python3 tools/tbk_extract.py info BACKUP.tbk
  python3 tools/tbk_extract.py extract BACKUP.tbk PARTNUM OUT [--swap]
"""

import argparse
import os
import struct
import sys
import zlib

MAGIC = b"MFSLIVEV002\x00"
RECORD_TABLE_OFFSET = 0x2C4
RECORD_SIZE = 40
FIRST_STREAM_OFFSET = 0x38C
MAX_PARTITIONS = 16

# Record layout exceptions seen in the sample backup.
# partition -> (uncompressed_size_field, stored_size_field, compressed_field)
LAYOUT_STANDARD = (6, None, 8)


def swap16(data: bytes) -> bytes:
    out = bytearray(len(data))
    out[0::2] = data[1::2]
    out[1::2] = data[0::2]
    return bytes(out)


def read_header(path: str):
    with open(path, "rb") as f:
        head = f.read(1024)
    if not head.startswith(MAGIC):
        raise SystemExit("not an MFSLIVEV002 backup")
    version = head[0x40:0x40 + 32].split(b"\0")[0].decode("ascii", "replace")
    tsn = head[0x20:0x20 + 20].split(b"\0")[0].decode("ascii", "replace")
    volhdr = swap16(head[0xC4:0xC4 + 512])
    boot_params = b""
    start = volhdr.find(b"root=")
    if start >= 0:
        boot_params = volhdr[start:].split(b"\0")[0]

    records = []
    for i in range(MAX_PARTITIONS):
        off = RECORD_TABLE_OFFSET + i * RECORD_SIZE
        rec = struct.unpack("<10I", head[off:off + RECORD_SIZE])
        if rec[0] == 0 or rec[0] > 64:
            break
        records.append(rec)
    return version, tsn, boot_params, records


def partition_info(rec):
    """Return (partnum, size_sectors, compressed_size_or_None, format_name)."""
    part = rec[0]
    if rec[6] and rec[8]:
        return part, rec[6], rec[8], "zlib"
    if rec[4] and rec[6] and not rec[8]:
        # Partition 11 style record: no compressed size; data is not a zlib
        # stream at the start of the tail area.
        return part, rec[4], None, "raw/unknown"
    return part, rec[6], rec[8] or None, "unknown"


def decompress_stream(f, offset, comp_size, out=None, swap=False):
    """Inflate one zlib stream.  Returns (bytes_written, error_or_None)."""
    f.seek(offset)
    remaining = comp_size
    do = zlib.decompressobj()
    written = 0
    pending = b""
    try:
        while remaining > 0:
            chunk = f.read(min(1 << 20, remaining))
            if not chunk:
                return written, "archive ends before stream end"
            remaining -= len(chunk)
            data = do.decompress(chunk)
            if swap:
                data = pending + data
                if len(data) & 1:
                    pending, data = data[-1:], data[:-1]
                else:
                    pending = b""
                data = swap16(data)
            if out is not None:
                out.write(data)
            written += len(data)
            if do.eof:
                break
    except zlib.error as e:
        return written, "damaged stream: %s" % e
    if swap and pending:
        if out is not None:
            out.write(pending)
        written += len(pending)
    if not do.eof:
        return written, "compressed data ends before end-of-stream marker"
    return written, None


def cmd_info(args):
    version, tsn, boot_params, records = read_header(args.backup)
    size = os.path.getsize(args.backup)
    print("backup: %s (%d bytes)" % (args.backup, size))
    print("format: MFSLIVEV002, software version %s, TSN field: %r"
          % (version, tsn))
    print("volume header boot parameters: %r" % boot_params)
    print("partitions:")
    stream_off = FIRST_STREAM_OFFSET
    for rec in records:
        part, sectors, comp, kind = partition_info(rec)
        print("  part %-2d  %8d sectors (%s)  %-14s"
              % (part, sectors, human(sectors * 512), kind), end="")
        if kind == "zlib":
            print(" stream @ 0x%X (%d bytes)" % (stream_off, comp))
            stream_off += comp
        else:
            print(" (no stream size)")
    print("tail area after compressed streams: %d bytes" % (size - stream_off))


def human(n):
    for unit in ("B", "KiB", "MiB", "GiB"):
        if n < 1024 or unit == "GiB":
            return "%.1f %s" % (n, unit)
        n /= 1024.0
    return str(n)


def cmd_extract(args):
    version, tsn, boot_params, records = read_header(args.backup)
    stream_off = FIRST_STREAM_OFFSET
    target = None
    for rec in records:
        part, sectors, comp, kind = partition_info(rec)
        if part == args.partnum:
            target = (part, sectors, comp, kind, stream_off)
            break
        if kind == "zlib":
            stream_off += comp
    if target is None:
        raise SystemExit("partition %d not found in backup" % args.partnum)
    part, sectors, comp, kind, stream_off = target
    if kind != "zlib":
        raise SystemExit("partition %d is stored as %s; not supported by this "
                         "tool yet" % (part, kind))
    whole = sectors * 512
    with open(args.backup, "rb") as f, open(args.out, "wb") as out:
        written, err = decompress_stream(f, stream_off, comp, out, args.swap)
    print("partition %d: wrote %d of %d bytes to %s%s"
          % (part, written, whole, args.out,
             " (16-bit pairs swapped back)" if args.swap else ""))
    if err:
        print("WARNING: %s; output is incomplete" % err)
    if not args.swap:
        print("note: data is in Series 1 disk order (16-bit pairs swapped); "
              "use --swap for the normal byte order")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    pi = sub.add_parser("info", help="show the header and partition table")
    pi.add_argument("backup")
    pi.set_defaults(func=cmd_info)
    pe = sub.add_parser("extract", help="extract one partition stream")
    pe.add_argument("backup")
    pe.add_argument("partnum", type=int)
    pe.add_argument("out")
    pe.add_argument("--swap", action="store_true",
                    help="swap each 16-bit pair back to normal order")
    pe.set_defaults(func=cmd_extract)
    args = ap.parse_args()
    args.func(args)


if __name__ == "__main__":
    sys.exit(main())
