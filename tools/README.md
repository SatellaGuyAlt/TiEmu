# Tools

All Python scripts use Python 3 and only the standard library. Run them from
the repository root so the default paths resolve.

## `setup_qemu.sh`

Downloads QEMU 6.2.0, checks the archive, extracts it to
`qemu/qemu-6.2.0`, and copies `qemu/overlay/.` into the tree.

```sh
./tools/setup_qemu.sh
./tools/setup_qemu.sh /path/to/qemu-6.2.0
```

The script needs `curl`, `xz`, `tar`, and `cp`. Set `QEMU_TARBALL` to use an
already downloaded archive:

```sh
QEMU_TARBALL=/path/to/qemu-6.2.0.tar.xz ./tools/setup_qemu.sh
```

## `extract_sony_tbk.py`

Extracts every partition, all partition 11 media records, and the unpacked
rootfs from a Sony SVR-2000 TBK.

```sh
python3 tools/extract_sony_tbk.py "Sony SVR-2000 TiVo - Series 1.tbk" extracted/sony
python3 tools/extract_sony_tbk.py "Sony SVR-2000 TiVo - Series 1.tbk" extracted/sony --force
python3 tools/extract_sony_tbk.py "Sony SVR-2000 TiVo - Series 1.tbk" extracted/sony --no-rootfs
```

Outputs include raw partitions, `part4_root.ext2` (normal byte order),
`part11_media_records/` plus CSV, `rootfs/`, `symlinks.csv`,
`special_files.csv`, and `extract_info.txt`.

## `build_sony_disk.py`

Builds the sparse raw disk image from a Sony TBK.

```sh
python3 tools/build_sony_disk.py "Sony SVR-2000 TiVo - Series 1.tbk" images/sony_disk.img
python3 tools/build_sony_disk.py "Sony SVR-2000 TiVo - Series 1.tbk" images/sony_disk.img --force
```

The output needs a filesystem that supports sparse files (NTFS, ext4, and
similar). FAT32/exFAT does not work for the 30 GB logical image.

## `tbk_extract.py`

Inspects a TBK or extracts one compressed partition.

```sh
python3 tools/tbk_extract.py info "Sony SVR-2000 TiVo - Series 1.tbk"
python3 tools/tbk_extract.py extract "Sony SVR-2000 TiVo - Series 1.tbk" 3 kernel.bin
python3 tools/tbk_extract.py extract "Sony SVR-2000 TiVo - Series 1.tbk" 4 root.ext2 --swap
```

Without `--swap`, bytes stay in Series 1 disk order. Use `--swap` for normal
ext2/kernel inspection tools.

## `ext2ls.py`

Reads the normal-order ext2 root image without root privileges.

```sh
python3 tools/ext2ls.py extracted/sony/part4_root.ext2 ls /
python3 tools/ext2ls.py extracted/sony/part4_root.ext2 ls /tvbin
python3 tools/ext2ls.py extracted/sony/part4_root.ext2 cat /etc/fstab
```

## `run_qemu.py`

Starts QEMU, connects the serial and monitor sockets, sends `B` at the PROM
prompt, and saves `serial.bin`, `qemu.log`, and `qemu_stderr.log`.

```sh
python3 tools/run_qemu.py --snapshot
python3 tools/run_qemu.py --seconds 600 --snapshot
python3 tools/run_qemu.py --qemu /path/to/qemu-system-ppc \
  --bios bios/prom.bin --disk images/sony_disk.qcow2 --snapshot
```

Default inputs are `bios/prom.bin` and `images/sony_disk.qcow2`. See
`docs/RUN.md` for options and direct QEMU commands.

## `mk_test_prom.py`

Builds the small test PROM for checking reset and basic CPU execution.

```sh
python3 tools/mk_test_prom.py /tmp/test_prom.bin
qemu/qemu-6.2.0/build/qemu-system-ppc -M tivo-s1 -bios /tmp/test_prom.bin \
  -display none -d in_asm,cpu -D /tmp/tivo.log
```
