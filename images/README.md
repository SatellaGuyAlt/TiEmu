# images folder

Put your Sony restore image and generated disk images here. The contents of
this folder are ignored by Git.

Expected local files after following `docs/SONY_TBK.md`:

```text
images/sony_disk.img       raw sparse disk image (about 29.6 GiB logical)
images/sony_disk.qcow2     compressed qcow2 disk image (about 79 MiB)
```

The default disk for `tools/run_qemu.py` is `images/sony_disk.qcow2`.

The original restore image can also be stored here, for example:

```text
images/Sony SVR-2000 TiVo - Series 1.tbk
```

Do not commit `.tbk`, `.img`, or `.qcow2` files to the repository.
