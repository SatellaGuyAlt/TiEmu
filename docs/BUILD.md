# Building QEMU with the TiVo Series 1 machine

QEMU 6.2.0 is required. QEMU 7.0 removed the PowerPC 401/403 CPU models, and
the `tivo-s1` machine uses the 403GCX CPU. Do not use a newer QEMU release.

The build works on Linux, WSL2, and Windows MSYS2 MinGW-w64. The prebuilt
Windows executable used during development was built with MSYS2 MinGW-w64
using the flags below.

## 1. Install build dependencies

### Linux / WSL2

For Debian or Ubuntu:

```sh
sudo apt update
sudo apt install -y build-essential git ninja-build python3-venv python3-pip \
  libglib2.0-dev libpixman-1-dev flex bison pkg-config curl xz-utils
```

### Windows MSYS2

Install MSYS2, open the **MSYS2 MinGW 64-bit** shell, and install:

```sh
pacman -S --needed git make mingw-w64-x86_64-gcc mingw-w64-x86_64-ninja \
  mingw-w64-x86_64-python mingw-w64-x86_64-pkgconf \
  mingw-w64-x86_64-glib2 mingw-w64-x86_64-pixman curl xz tar patch
```

Run the commands below in that MSYS2 shell. Git Bash can also be used for the
Python disk tools, but MSYS2 MinGW 64-bit is the tested compiler environment.

## 2. Get QEMU 6.2.0 and add the TiVo files

From the repository root:

```sh
./tools/setup_qemu.sh
```

The script downloads `https://download.qemu.org/qemu-6.2.0.tar.xz` to
`qemu/qemu-6.2.0.tar.xz` if it is missing, checks the xz archive, extracts it
to `qemu/qemu-6.2.0`, and copies `qemu/overlay/.` into the tree. Re-running
the script is safe: it copies the overlay again into an existing tree.

If you already have a QEMU 6.2.0 tree, give its path:

```sh
./tools/setup_qemu.sh /path/to/qemu-6.2.0
```

The script needs `curl`, `xz`, `tar`, and `cp`. If you prefer to apply the
patch instead of copying the overlay:

```sh
curl -LO https://download.qemu.org/qemu-6.2.0.tar.xz
tar -xJf qemu-6.2.0.tar.xz
cd qemu-6.2.0
patch -p1 < /path/to/TiEmu/qemu/tivo-s1.patch
```

The overlay and the patch contain the same changes. The patch adds
`hw/ppc/tivo_s1.c` and edits the other nine files listed in the README.

## 3. Configure and build

```sh
cd qemu/qemu-6.2.0
mkdir -p build
cd build
../configure --target-list=ppc-softmmu --disable-docs --disable-werror \
  --disable-gtk --disable-sdl --disable-vnc --disable-curses \
  --disable-slirp --disable-opengl --disable-spice
ninja qemu-system-ppc qemu-img
```

On Linux or WSL the result is `qemu-system-ppc` and `qemu-img`. On Windows
MSYS2 the result is `qemu-system-ppc.exe` and `qemu-img.exe`; the DLLs are
beside them in the build directory. Ninja adds `.exe` automatically, so the
same command works.

`tools/run_qemu.py` looks for the executable in:
`qemu/qemu-6.2.0/build/qemu-system-ppc` (or `.exe`), then `build2/`.
Use `--qemu /path/to/qemu-system-ppc` for any other build location.

Warnings from the MinGW linker about `__defaultmatherr` overriding a common
symbol are normal and do not stop the build.

## 4. Quick machine check with the test PROM

This check does not need the TiVo boot PROM or a disk:

```sh
cd /path/to/TiEmu
python3 tools/mk_test_prom.py /tmp/test_prom.bin
qemu/qemu-6.2.0/build/qemu-system-ppc -M tivo-s1 -bios /tmp/test_prom.bin \
  -display none -d in_asm,cpu -D /tmp/tivo.log
```

Stop QEMU after a few seconds with Ctrl-C. `/tmp/tivo.log` should contain a
translation block at `0xfffffffc` with instruction `4bfe0004`, then blocks at
`0xfffe0000` with `38630001` and `4bfffffc`. If you see those blocks, the
machine reset, branch, and RAM-less execution work.

On Windows, replace `/tmp` with a local path and use `qemu-system-ppc.exe`.

## 5. Add the real boot PROM

The real Series 1 boot PROM is a 128 KiB image. It is not in this repository.
Put it at:

```text
bios/prom.bin
```

`docs/RUN.md` explains how to boot with it. You also need a disk image made
from your own Sony TBK; see `docs/SONY_TBK.md`.

## Common build problems

- **`403gcx` CPU not found or property errors:** you are building a QEMU
  version other than 6.2.0. Use the 6.2.0 tarball from the script.
- **Configure cannot find GLib or pixman:** install the development packages
  listed above. On MSYS2 use the MinGW 64-bit shell, not the MSYS shell.
- **`xz` reports a damaged archive:** delete `qemu/qemu-6.2.0.tar.xz` and
  run `./tools/setup_qemu.sh` again. The script checks the archive before
  extraction.
- **`qemu-img` missing:** run `ninja qemu-img` in the build directory. It is
  needed to convert the raw disk image to qcow2.
