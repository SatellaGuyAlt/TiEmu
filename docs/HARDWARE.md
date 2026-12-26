# Hardware and QEMU source map

The machine code is in `qemu/overlay/hw/ppc/tivo_s1.c`. It is built as the
QEMU machine `tivo-s1`. QEMU 6.2.0 is required for the PowerPC 403GCX CPU
model and the 40x DCR bus.

## Memory map used by the machine

| Physical address | Size | Device |
|---|---:|---|
| `0x00000000` | 16 MiB | SDRAM (also mirrored at `0x80000000`). |
| `0xFFFE0000` | 128 KiB | Boot PROM. Reset vector `0xFFFFFFFC` is inside it. |
| `0x40000000` | 4 KiB | S403 serial/control device window. |
| `0x7F000000` | 16 MiB | TiVo FPGA/Media Switch register window. Also aliased at `0x78B00000` and `0xF8B00000`. |
| `0x7FD00400` | small | FPGA IDE task-file registers. Aliased at `0x79800400` and `0xF9800400`. |
| `0x7FB00000` | UART | Console UART (first serial port). |
| `0x7FB80000` | UART | Second UART / S403 serial backend (second serial port). |
| `0xF4000000` | 256 B | ISA expansion window used by ax88796/TiVoNET cards. Not modeled yet. |

The CPU runs at 54 MHz. Use 16 MiB RAM; 32 MiB causes a kernel panic.

## Main modeled pieces

- PowerPC 403GCX CPU, timers, DCR stubs, and external interrupt controller.
- SDRAM and the `0x80000000` address mirror used by the TiVo kernel.
- Boot PROM flash.
- FPGA registers for interrupt status/mask, I2C, OSD/DMA, video, IR micro
  flash SPI, S403, and serial output.
- FPGA IDE controller behind the block layer, including the 16-bit byte swap
  used by Series 1 disks and the DMA completion path.
- Media Switch registers, video/OSD output, and APG frame reader hooks.
- Two serial backends: console and S403 traffic logging/control.
- Partial S403 register model (IR micro version/response and crypto bytes are
  still incomplete; see `docs/CURRENT_STATUS.md`).

## Changed QEMU files

| File | Reason |
|---|---|
| `configs/devices/ppc-softmmu/default.mak` | Enable the new machine in the ppc-softmmu target. |
| `hw/ppc/Kconfig` | Add `TIVO_S1` machine config. |
| `hw/ppc/meson.build` | Build `tivo_s1.c` when `CONFIG_TIVO_S1` is set. |
| `hw/ppc/ppc.c` | 40x / 403GCX platform support used by the machine. |
| `hw/ppc/ppc_booke.c` | Timer and exception fixes for the 40x model. |
| `hw/ppc/tivo_s1.c` | New TiVo Series 1 board model. |
| `target/ppc/cpu_init.c` | 403GCX CPU setup and SPR/timer wiring. |
| `target/ppc/excp_helper.c` | Exception handling fixes needed by the TiVo PROM/kernel. |
| `target/ppc/mmu_common.c` | 403 software TLB / MMU fixes. |
| `target/ppc/mmu_helper.c` | TLB refill/helper fixes. |

The QEMU source files are GPL v2 or later; see `COPYING`.
