# Extracting the Sony TBK and making disk images

This tutorial uses the Sony SVR-2000 Series 1 restore image:

```text
Sony SVR-2000 TiVo - Series 1.tbk
```

The `.tbk` file is copyrighted and is not in this repository. Use a copy you
are allowed to use. Everything below is done on your own machine with the
Python tools in `tools/`.

## 1. What is inside the TBK

The Sony file is a WinMFS `MFSLIVEV002` backup. It has:

- a 1024-byte header at offset `0x000`;
  - `0x0C4`: a 512-byte copy of the TiVo volume header (sector 0 of the disk,
    in Series 1 disk byte order);
  - `0x2C4`: partition records, 40 bytes each. Field 0 is the partition
    number, field 6 is the size in 512-byte sectors, and field 8 is the size
    of the zlib stream;
  - `0x38C`: start of the compressed partition streams;
- one zlib stream for partitions 2, 3, 4, and 10. The decompressed bytes are
  in Series 1 disk order (every 16-bit pair is swapped);
- a tail area with raw partition 11 records. Each record starts with a
  24-byte header (`<6I`: inode, data sectors, two fields, volume sector
  `extsec`, last field), followed by `data sectors * 512` bytes of data.
  The data belongs at volume sector `extsec` inside partition 11.

For the tested Sony image, `python3 tools/tbk_extract.py info` reports:

```text
format: MFSLIVEV002, software version 3.0-01-1-010, TSN field: 'not set in MFS'
volume header boot parameters: b'root=/dev/hda4 '
partitions:
  part 2       4096 sectors (2.0 MiB)  zlib           stream @ 0x38C (12179 bytes)
  part 3       4096 sectors (2.0 MiB)  zlib           stream @ 0x331F (553901 bytes)
  part 4     262144 sectors (128.0 MiB) zlib          stream @ 0x8A6CC (8729891 bytes)
  part 10   1048576 sectors (512.0 MiB) zlib          stream @ 0x8DDBEF (18048241 bytes)
  part 11        64 sectors (32.0 KiB) raw/unknown     (no stream size)
tail area after compressed streams: 46137704 bytes
```

The partition 11 line in the TBK header is not the real media size. The raw
tail records provide the data that goes into the full MFS media partition.

## 2. Inspect a TBK

```sh
python3 tools/tbk_extract.py info "Sony SVR-2000 TiVo - Series 1.tbk"
```

`tbk_extract.py` can also extract one compressed partition. Without `--swap`
the bytes are in Series 1 disk order:

```sh
python3 tools/tbk_extract.py extract "Sony SVR-2000 TiVo - Series 1.tbk" 4 part4_disk_order.bin
python3 tools/tbk_extract.py extract "Sony SVR-2000 TiVo - Series 1.tbk" 4 part4_normal.ext2 --swap
```

Use `part4_normal.ext2` for host tools such as `ext2ls.py` and `debugfs`.
Use the unswapped image when writing bytes back to a raw Series 1 disk.

## 3. Extract every partition and all files

`extract_sony_tbk.py` does the whole extraction in one command:

```sh
python3 tools/extract_sony_tbk.py \
  "Sony SVR-2000 TiVo - Series 1.tbk" extracted/sony
```

If `extracted/sony` already contains files, add `--force` to replace it. Use
`--no-rootfs` to skip unpacking the root file system.

The output directory contains:

| File or directory | What it is |
|---|---|
| `extract_info.txt` | Backup header, partition list, and extraction summary. |
| `volume_header.bin` | 512-byte TiVo volume header (disk sector 0, raw disk order). |
| `part2_bootstrap.bin` | Bootstrap partition 2, raw disk order. |
| `part3_kernel.bin` | Kernel partition 3, raw disk order. |
| `part4_root_raw.bin` | Root partition 4, raw disk order. |
| `part4_root.ext2` | Root partition 4 with the 16-bit pairs unswapped (normal ext2). |
| `part10_mfs_app.bin` | MFS application partition 10, raw disk order. |
| `part11_media_records/` | One `.bin` file for each media record in the tail area. |
| `part11_media_records.csv` | Record number, inode, sector, size, and assigned disk sector. |
| `rootfs/` | The files unpacked from `part4_root.ext2`. |
| `symlinks.csv` | Every symlink path, target, and whether it was created on this host. |
| `special_files.csv` | Device nodes and other special files from `/dev` (not created as devices). |

For the tested Sony image the extraction prints:

```text
  part 2     2097152 bytes -> part2_bootstrap.bin
  part 3     2097152 bytes -> part3_kernel.bin
  part 4   134217728 bytes -> part4_root_raw.bin
  part 10  536870912 bytes -> part10_mfs_app.bin
  part 11 media records: 15 (46137344 bytes) -> part11_media_records/
  rootfs: 435 files, 37 dirs, 30 symlinks, 154 special, 0 errors -> rootfs/
```

Notes:

- The special files are mostly TiVo `/dev` nodes. They are listed in
  `special_files.csv`; on Linux you can recreate them with `mknod` if needed.
- On Windows, some absolute or dangling symlinks cannot be created without
  extra privileges. Their targets are still recorded in `symlinks.csv`.
- `rootfs/sbin/irbmicro.hex` is the stock IR micro firmware hex file. It is
  useful for the IR micro flash work described in `docs/CURRENT_STATUS.md`.

### Browse the root image without unpacking

```sh
python3 tools/ext2ls.py extracted/sony/part4_root.ext2 ls /
python3 tools/ext2ls.py extracted/sony/part4_root.ext2 ls /sbin
python3 tools/ext2ls.py extracted/sony/part4_root.ext2 cat /etc/fstab
```

On Linux you can also mount the normal-order ext2 image read-only:

```sh
sudo mount -o loop,ro extracted/sony/part4_root.ext2 /mnt/tivo
```

Do not modify the stock rootfs in the working disk. The initrd autoscan checks
the rootfs against `/signatures` and removes unsigned or changed files.

## 4. Build the raw 30 GB disk image

`build_sony_disk.py` writes the boot page, Apple Partition Map, compressed
partitions, and partition 11 media records into a sparse raw disk image:

```sh
python3 tools/build_sony_disk.py \
  "Sony SVR-2000 TiVo - Series 1.tbk" images/sony_disk.img
```

Add `--force` to overwrite an existing image. The script uses this layout:

| Part | Name | Type | Start sector | Sectors |
|---:|---|---|---:|---:|
| 1 | Apple | Apple_partition_map | 1 | 63 |
| 2 | Bootstrap 1 | Image | 64 | 4096 |
| 3 | Kernel 1 | Image | 4160 | 4096 |
| 4 | Root 1 | Ext2 | 8256 | 262144 |
| 5 | Bootstrap 2 | Image | 270400 | 4096 |
| 6 | Kernel 2 | Image | 274496 | 4096 |
| 7 | Root 2 | Ext2 | 278592 | 262144 |
| 8 | Swap | Linux_Swap | 540736 | 262144 |
| 9 | Var | Ext2 | 802880 | 262144 |
| 10 | MFS app | MFS | 1065024 | 1048576 |
| 11 | MFS media | MFS | 2113600 | 59882496 |

The logical size is `31,742,001,152` bytes (about 29.6 GiB). The image is
sparse: most of the 30 GB is holes.

**Important:** use an output drive that supports sparse files, such as NTFS
on Windows or ext4 on Linux. FAT32/exFAT cannot hold a sparse 30 GB file on
a smaller drive. On Windows the script calls `fsutil sparse setflag` and stops
with an error if the drive does not support it. On Linux the holes are
created automatically.

The script prints each partition as it writes it:

```text
writing partitions:
  p2 bootstrap     2097152 bytes
  p3 kernel        2097152 bytes
  p6 kernel 2      2097152 bytes
  p4 root        134217728 bytes
  p10 MFS app    536870912 bytes
  p11 media       46137344 bytes in 15 records (partition 11)
wrote .../images/sony_disk.img (31742001152 bytes, 61996096 sectors)
```

## 5. Convert raw to qcow2

Use the `qemu-img` built from QEMU 6.2.0, or another `qemu-img`:

```sh
qemu/qemu-6.2.0/build/qemu-img convert -c -O qcow2 \
  images/sony_disk.img images/sony_disk.qcow2
```

On Windows the binary is `qemu\qemu-6.2.0\build\qemu-img.exe`. With `-c`, the
zero holes and repeated data are compressed. The working Sony qcow2 built
this way has a virtual size of 29.6 GiB and was about 79 MiB on disk.

Check the result:

```sh
qemu/qemu-6.2.0/build/qemu-img info images/sony_disk.qcow2
qemu/qemu-6.2.0/build/qemu-img check images/sony_disk.qcow2
```

The check should print `No errors were found on the image.` You can delete
`images/sony_disk.img` after the qcow2 file is checked if you do not need the
raw image. Keep the `.tbk` file so you can rebuild it later.

Without `-c` the qcow2 is larger but copying clusters is faster. Both formats
work with `tools/run_qemu.py`; use `--disk-format raw` if you run directly from
`sony_disk.img`.

## 6. Run the emulator with the new disk

```sh
python3 tools/run_qemu.py --disk images/sony_disk.qcow2 --snapshot
```

The default disk path is already `images/sony_disk.qcow2`, so `--disk` is
optional. See `docs/RUN.md` for details. The launcher sends `B` at the PROM
prompt and writes the serial output to `serial.bin`.

## 7. Rebuild from scratch

```sh
# 1. Build QEMU and qemu-img (docs/BUILD.md)
./tools/setup_qemu.sh
cd qemu/qemu-6.2.0 && mkdir -p build && cd build
../configure --target-list=ppc-softmmu --disable-docs --disable-werror \
  --disable-gtk --disable-sdl --disable-vnc --disable-curses \
  --disable-slirp --disable-opengl --disable-spice
ninja qemu-system-ppc qemu-img
cd ../../..

# 2. Extract and build the disk
python3 tools/extract_sony_tbk.py "Sony SVR-2000 TiVo - Series 1.tbk" extracted/sony
python3 tools/build_sony_disk.py "Sony SVR-2000 TiVo - Series 1.tbk" images/sony_disk.img
qemu/qemu-6.2.0/build/qemu-img convert -c -O qcow2 \
  images/sony_disk.img images/sony_disk.qcow2
qemu/qemu-6.2.0/build/qemu-img check images/sony_disk.qcow2

# 3. Put your own bios/prom.bin in place and run
python3 tools/run_qemu.py --snapshot
```
