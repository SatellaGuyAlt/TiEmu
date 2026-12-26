# TiEmu: TiVo Series 1 emulator for QEMU

TiEmu adds a `tivo-s1` machine to QEMU 6.2.0. The machine models a TiVo
Series 1 DVR with an IBM PowerPC 403GCX CPU, 16 MiB RAM, a 128 KiB boot PROM,
the TiVo FPGA/IDE controller, Media Switch registers, video/OSD, serial ports,
S403, and the TiVo disk layout.

The current source boots the Series 1 Linux kernel, `rc.sysinit`, MCP startup,
and the TiVo application up to `ApgManager ... STEADY_STATE`. Several boot
errors and warnings remain. See [docs/CURRENT_STATUS.md](docs/CURRENT_STATUS.md)
for the exact list and analysis notes.

## Files not included in this repository

This repository contains only source code, helper tools, and documentation.
It does **not** include TiVo copyrighted material or large local images:

- the 128 KiB Series 1 boot PROM dump (`bios/prom.bin`);
- the Sony SVR-2000 restore image (`Sony SVR-2000.tbk`);
- extracted firmware, root file system, partitions, or driver objects;
- raw disk images (`*.img`) and qcow2 disk images (`*.qcow2`).

Supply your own legally obtained copies. The tools and tutorials below show
how to extract the TBK and build the disk images on your machine.

## Repository layout

| Path | Contents |
|---|---|
| `qemu/overlay/` | The ten modified QEMU 6.2.0 files. Copy them over a stock QEMU 6.2.0 source tree. |
| `qemu/tivo-s1.patch` | The same changes as a `patch -p1` unified diff against QEMU v6.2.0. |
| `tools/setup_qemu.sh` | Downloads QEMU 6.2.0, checks the archive, and copies the overlay into it. |
| `tools/extract_sony_tbk.py` | Extracts every partition, media record, and rootfs file from a Sony TBK. |
| `tools/build_sony_disk.py` | Builds the sparse 30 GB raw disk image from a Sony TBK. |
| `tools/run_qemu.py` | Starts the emulator, connects the serial sockets, sends `B`, and captures serial output. |
| `tools/tbk_extract.py` | Inspects a TBK and extracts one compressed partition. |
| `tools/ext2ls.py` | Lists files or prints one file from the normal-order ext2 root image. |
| `tools/mk_test_prom.py` | Makes the small test PROM used to check the QEMU machine. |
| `docs/` | Build, TBK, run, hardware, and current-status documentation. |
| `bios/`, `images/` | Local input folders (contents are ignored by Git). |

## Quick start

1. Put your own 128 KiB `prom.bin` at `bios/prom.bin`.
2. Build QEMU. The short version:

   ```sh
   ./tools/setup_qemu.sh
   cd qemu/qemu-6.2.0
   mkdir -p build && cd build
   ../configure --target-list=ppc-softmmu --disable-docs --disable-werror \
     --disable-gtk --disable-sdl --disable-vnc --disable-curses \
     --disable-slirp --disable-opengl --disable-spice
   ninja qemu-system-ppc qemu-img
   ```

   Full Linux/WSL and Windows MSYS2 instructions are in
   [docs/BUILD.md](docs/BUILD.md).

3. Build the Sony disk image from your Sony TBK. The short version:

   ```sh
   python3 tools/extract_sony_tbk.py "Sony SVR-2000 TiVo - Series 1.tbk" extracted/sony
   python3 tools/build_sony_disk.py "Sony SVR-2000 TiVo - Series 1.tbk" images/sony_disk.img
   qemu/qemu-6.2.0/build/qemu-img convert -c -O qcow2 \
     images/sony_disk.img images/sony_disk.qcow2
   ```

   Full details, including how to extract every file, are in
   [docs/SONY_TBK.md](docs/SONY_TBK.md).

4. Run the emulator:

   ```sh
   python3 tools/run_qemu.py --snapshot
   ```

   The launcher sends `B` at the PROM prompt and writes `serial.bin`.
   See [docs/RUN.md](docs/RUN.md).

## Documentation

- [docs/BUILD.md](docs/BUILD.md): requirements, QEMU setup, build commands,
  overlay/patch use, and the test PROM check.
- [docs/SONY_TBK.md](docs/SONY_TBK.md): Sony TBK format, extracting all
  partitions and root files, building `sony_disk.img`, converting to qcow2,
  and checking the image.
- [docs/RUN.md](docs/RUN.md): running QEMU, serial sockets, automatic `B`,
  snapshot mode, and troubleshooting.
- [docs/CURRENT_STATUS.md](docs/CURRENT_STATUS.md): latest baseline boot
  result, remaining error messages, and technical notes for each blocker.
- [docs/HARDWARE.md](docs/HARDWARE.md): memory map, devices, and modified
  QEMU files.

## QEMU source changes

QEMU 6.2.0 is required because it still contains the PowerPC 403GCX CPU model.
QEMU 7.0 and later removed it. The modified files are:

- `configs/devices/ppc-softmmu/default.mak`
- `hw/ppc/Kconfig`
- `hw/ppc/meson.build`
- `hw/ppc/ppc.c`
- `hw/ppc/ppc_booke.c`
- `hw/ppc/tivo_s1.c` (new machine)
- `target/ppc/cpu_init.c`
- `target/ppc/excp_helper.c`
- `target/ppc/mmu_common.c`
- `target/ppc/mmu_helper.c`

The full QEMU tree is not committed here to keep the repository small.
`tools/setup_qemu.sh` downloads the official QEMU 6.2.0 tarball into
`qemu/` (ignored by Git) and copies the overlay files.

## Legal note

The boot PROM, restore images, extracted partitions, and TiVo software are
copyrighted by TiVo and others. Dump and study your own hardware, and check
the law where you live before you share firmware images or tools that bypass
protection. QEMU-derived files in `qemu/` are licensed under the GNU GPL v2
or later; see `COPYING`.
