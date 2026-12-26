# Current boot status

The latest baseline boot was made from the source in this repository with the
Sony SVR-2000 disk. The run took about 423 seconds and ended with:

```text
rc.sysinit is complete
MCP startup complete
Calling Run...
...
ApgManager Transition from state PREP_SETUP to EXPRESSION_EVALUATION
ApgManager Transition from state EXPRESSION_EVALUATION to STEADY_STATE
```

The boot is not clean yet. The remaining errors and warnings from that run
are listed below. No fixes for these items are in the current source yet.
The notes come from source analysis and disassembly of the TiVo binaries.

## IR micro flash

```text
MicroVeriry: bad=990, GetFpaRegCnt=0, AndFpgaCnt=0, OrFpgaCnt=0
Irprog: compare error: 990 mismatches
MicroVeriry: bad=0, GetFpaRegCnt=0, AndFpgaCnt=0, OrFpgaCnt=0
```

The emulated micro flash starts as `0xff` bytes. `irprog` reports a mismatch,
erases, programs the AT90S2313 for about 85 seconds, and then verifies.

The stock hex file is in the extracted rootfs at
`rootfs/sbin/irbmicro.hex`. The parsed firmware image is 2048 bytes; the first
1980 bytes are valid and the rest are `0xff`. Preloading that image into
`tivo_s1.c` at init should remove both the compare error and the programming
delay. The flash is bit-banged through `regs[0]` bit 14 and `regs[1]` bits
`0x20000000` (SCK), `0x40000000` (MOSI), and `0x80000000` (MISO).

## Crypto chip

```text
Unable to get crypto chip's attention!
```

Notes from the crypto disassembly:

- The attention wait loops until it reads `'.'`. On timeout it writes `0x0a`
  through the echoplex byte-write helper.
- The echoplex helper expects the written byte to be echoed and prints
  `Echoplex error` if it is not.
- `crypto -gsn` sends a single byte `'V'` and expects a response beginning
  with `':'`, followed by lowercase hex serial digits and `'\n'`.
- The mswitch register 0 bits 14 and 15 select IR micro/crypto. The current
  `irmicro_enabled` use of bit 14 overlaps with crypto selection. Plan:
  identify crypto from traffic (`0x0a`, `'V'`) or the mode bits.

## Network (ax88796)

```text
 not found (no reset ack).
ax88796: updated tlb entry 2 to 1M
ax88796: NIC not found at 0xf4000000
ax88796: driver installation failed
/lib/modules/ax88796.o: init_module: Device or resource busy
SIOCSIFHWADDR: Operation not supported by device
SIOCSIFADDR: Operation not supported by device
eth0: unknown interface.
```

The ax88796 driver maps the NIC at physical `0xf4000000`. Its probe checks
byte reads: `base+0x3e & 0x80` set, `base+0x96 == 0x0c`, and
`base+0x9e == 0x12`. It writes reset to `base+0x7e` and also reads
`base+0xfe`. No ax88796 MMIO device is implemented in `tivo_s1.c` yet.

## Modem and second serial port

```text
fixmodem: no patcher: /tvlib/modem/patches/UNKNOWN/ram/expect_script
```

`modempatch` opens `/dev/cua1`; if the open fails it exits immediately, so
`fixmodem` gets `UNKNOWN`. The kernel registers only one S403 UART:
`tty00 at 0xf4100000 (irq = 6) is a S403`. The rootfs contains a `/dev/cua1`
node, but it does not open. `modempatch` probes the modem with `Z`, `I`,
`ATI3`, `^T`, and `Q`. The kernel serial configuration table is near file
offset `0xcf180` in the kernel partition image.

## Rootfs config and fan control

```text
cat: /etccombo/boot199.btl: No such file or directory
cat: /etccombo/boot199.btl: No such file or directory
Couldn't open /dev/tivoconfig
```

The stock rootfs `/etccombo` directory is empty. Keep the rootfs stock: the
initrd autoscan checks it against `/signatures` and removes unsigned or
changed files. The `/dev/tivoconfig` node exists, but fan control cannot open
it.

## Other boot warnings

```text
warning: can't open /var/mtab: No such file or directory
ext2fs_check_if_mount: No such file or directory while determining whether /dev/hda9 is mounted.
Check iic error, reg=0x79800018, val=0x0, return 0x0
```

The mount warning appears twice. The IIC check is one line in the baseline
serial log.

## IDE DMA and unsupported commands

```text
IDE: Can not use DMA for drive hda
IDE: Can not use DMA for drive hdb
```

The QEMU log also has `ide command 0xf0 unsupported` and
`ide command 0xfa unsupported`. The IDE IDENTIFY word 49 currently advertises
`0x0200`; the planned value is `0x0300` (add the DMA bit, keep LBA). Commands
`0xf0` and `0xfa` should complete as no-op success instead of aborting and
logging an error.

## S403 version info queries

```text
No response when asking version info
```

This line appears ten times. The decoded S403 traffic contains groups of
16 bytes `0x41` followed by `0x43`, and one earlier group ending
`0x60 0x51 0x62 0x63`. The planned IR micro version response is six bytes:
`{0xb0, '1', 'E', '9', '1', '0'}` after the 16x `0x41` + `0x43` query.
The earlier 16x `0x41` + `0x60 0x51 0x62 0x63` group does not log an error
and can be ignored.

## Suggested order of work

1. Preload the IR micro flash image to remove the compare error and 85-second
   programming delay.
2. Add the S403/crypto chip responses and identify crypto by its traffic.
3. Add the ax88796 MMIO device at `0xf4000000`.
4. Fix the IDE IDENTIFY DMA bit and make commands `0xf0`/`0xfa` no-op success.
5. Solve `/dev/cua1` and the modem patcher path.
6. Handle `/dev/tivoconfig`, `/etccombo/boot199.btl`, and the mount warnings.
