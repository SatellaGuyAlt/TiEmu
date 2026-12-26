#!/usr/bin/env python3
"""Build a tiny test boot PROM for the QEMU tivo-s1 machine.

The image is 128 KiB (the assumed TiVo Series 1 boot PROM size).  It holds:

  0xFFFE0000:  addi r3, r3, 1      ; 0x38630001
  0xFFFE0004:  b    0xFFFE0000     ; 0x4BFFFFFC  (loop)
  0xFFFFFFFC:  b    0xFFFE0000     ; 0x4BFE0004  (reset vector)

If the machine runs it, QEMU's "-d in_asm,cpu" log shows execution starting
at 0xFFFFFFFC, jumping to 0xFFFE0000, and r3 counting up.

Usage:  python3 tools/mk_test_prom.py [out.bin]
"""

import sys

PROM_SIZE = 128 * 1024
PROM_BASE = 0x100000000 - PROM_SIZE          # 0xFFFE0000
RESET_VECTOR = 0xFFFFFFFC

ADDI_R3_R3_1 = 0x38630001                    # addi r3, r3, 1
BRANCH_SELF = 0x4BFFFFFC                     # b . (offset -4)
BRANCH_TO_START = 0x4BFE0004                 # b 0xFFFE0000 from 0xFFFFFFFC


def main() -> int:
    out = sys.argv[1] if len(sys.argv) > 1 else "tivo_s1_test_prom.bin"

    image = bytearray(PROM_SIZE)             # zero filled
    image[0:4] = ADDI_R3_R3_1.to_bytes(4, "big")
    image[4:8] = BRANCH_SELF.to_bytes(4, "big")
    image[RESET_VECTOR - PROM_BASE:RESET_VECTOR - PROM_BASE + 4] = \
        BRANCH_TO_START.to_bytes(4, "big")

    with open(out, "wb") as f:
        f.write(image)

    print(f"wrote {out}: {PROM_SIZE} bytes, load address 0x{PROM_BASE:08X}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
