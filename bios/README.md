# bios folder

Put your own 128 KiB TiVo Series 1 boot PROM dump here as:

```text
bios/prom.bin
```

The PROM and other ROM files are copyrighted and are not included in this
repository. Files with a `.bin` extension in this folder are ignored by Git.

Optional PROM variants used during development:

- `prom_pal.bin`
- `prom_184.bin`

`tools/run_qemu.py --bios path/to/prom.bin` can load a PROM from any path.

The small test PROM from `tools/mk_test_prom.py` can also be placed here as
`test_prom.bin`; it only tests reset and basic CPU execution, not TiVo boot.
