# Running the TiVo Series 1 emulator

## Required local files

`tools/run_qemu.py` uses these paths by default:

| Path | What it is |
|---|---|
| `qemu/qemu-6.2.0/build/qemu-system-ppc.exe` (or no `.exe` on Linux) | QEMU built from this repository; see `docs/BUILD.md`. |
| `bios/prom.bin` | Your own 128 KiB TiVo Series 1 boot PROM dump. |
| `images/sony_disk.qcow2` | Disk image built from your Sony TBK; see `docs/SONY_TBK.md`. |

The PROM and disk are not included in this repository. Put your copies in
those folders. Use `--qemu`, `--bios`, and `--disk` to point to other paths.

## Normal run

From the repository root:

```sh
python3 tools/run_qemu.py --snapshot
```

The script:

1. starts QEMU with the `tivo-s1` machine, 16 MiB RAM, the BIOS, and the disk;
2. connects to the PROM serial socket (port 4516) and the S403 socket
   (port 5516);
3. sends `B` when it sees the PROM `->` prompt;
4. writes all serial bytes to `serial.bin` and prints progress every 15 seconds;
5. stops after 450 seconds (enough for the current baseline, which takes about
   423 seconds to reach `STEADY_STATE`).

`--snapshot` uses a temporary overlay and leaves the disk image unchanged.
Leave it off when you want the guest to keep changes.

Other options:

```sh
python3 tools/run_qemu.py --seconds 600
python3 tools/run_qemu.py --disk images/test.img --disk-format raw --snapshot
python3 tools/run_qemu.py --qemu qemu/qemu-6.2.0/build/qemu-system-ppc \
  --bios bios/prom.bin --disk images/sony_disk.qcow2 --snapshot
python3 tools/run_qemu.py --no-send-b
```

The run writes:

- `serial.bin`: captured PROM/console serial output;
- `qemu.log`: QEMU `-d unimp` log;
- `qemu_stderr.log`: QEMU stderr (the "waiting for connection" line is normal).

Stop a run early with Ctrl-C. The launcher closes its sockets, terminates
QEMU, and removes the temporary snapshot folder.

## Expected boot sequence

After the PROM prompt, the serial output should show the 403GCX serial banner,
kernel messages (`Linux version 2.1.24-TiVo-2.5`), IDE disk detection, the
root file system check, `rc.sysinit`, MCP startup, and finally TiVo startup
messages. The latest baseline reaches:

```text
rc.sysinit is complete
MCP startup complete
...
ApgManager Transition from state PREP_SETUP to EXPRESSION_EVALUATION
ApgManager Transition from state EXPRESSION_EVALUATION to STEADY_STATE
```

Some boot errors remain. The exact messages and analysis notes are in
`docs/CURRENT_STATUS.md`.

## Direct QEMU command (manual `B`)

If you do not want the Python launcher, run QEMU directly with a console on
standard input:

```sh
qemu/qemu-6.2.0/build/qemu-system-ppc.exe -M tivo-s1 -m 16M \
  -bios bios/prom.bin \
  -drive if=none,id=tivo-disk,format=qcow2,file=images/sony_disk.qcow2 \
  -display none -serial stdio -serial null
```

Press `B` when the PROM prints `->`. On Linux use `qemu-system-ppc` without
`.exe`. Keep RAM at 16 MiB; 32 MiB causes a Linux kernel panic.

To get the full TCP layout that the launcher uses (including the S403 serial
socket):

```sh
qemu/qemu-6.2.0/build/qemu-system-ppc.exe -M tivo-s1 -m 16M \
  -bios bios/prom.bin \
  -drive if=none,id=tivo-disk,format=qcow2,file=images/sony_disk.qcow2 \
  -display none \
  -monitor tcp:127.0.0.1:12582,server=on,wait=off \
  -serial tcp:127.0.0.1:4516,server=on,wait=on \
  -serial tcp:127.0.0.1:5516,server=on,wait=off
```

Connect to port 4516 to see the console and send `B`. The launcher also
opens a key injection listener on port 5016 (bytes are sent to the console)
and a monitor control listener on port 12583.

## Ports used by the tools

| Port | Purpose |
|---:|---|
| 4516 | PROM / Linux console serial (first serial port). |
| 5516 | S403 serial traffic (second serial port). |
| 5016 | Key injection: bytes received here are written to the console. |
| 12582 | QEMU HMP monitor TCP server. |
| 12583 | Monitor proxy used by the old research scripts. |

If a port is already in use, close the old QEMU or launcher process.

## Troubleshooting

- **`QEMU executable not found`:** finish `docs/BUILD.md` or pass `--qemu`.
  The launcher searches `qemu/qemu-6.2.0/build/` and `build2/`.
- **`BIOS not found`:** put your 128 KiB dump at `bios/prom.bin` or pass
  `--bios`.
- **`Disk not found`:** follow `docs/SONY_TBK.md` to create
  `images/sony_disk.qcow2`, or pass `--disk` and `--disk-format`.
- **QEMU waits forever at `-serial tcp:...,wait=on`:** connect to serial port
  4516, or use `tools/run_qemu.py`, which connects automatically.
- **Guest stops at the PROM prompt:** send `B` (the launcher does this), or
  press `B` in the serial terminal when using `-serial stdio`.
- **Kernel panic / memory errors:** make sure you use 16 MiB RAM, not 32 MiB.
- **`--snapshot` fails with a temporary filename error on MSYS:** the launcher
  sets a Windows-friendly temporary directory; use the latest launcher rather
  than running QEMU with `-snapshot` under an MSYS `/tmp` path.
