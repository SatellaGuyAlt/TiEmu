#!/usr/bin/env python3
"""Run the TiVo Series 1 QEMU machine and capture its serial console.

Default inputs:
  qemu/qemu-6.2.0/build/qemu-system-ppc[.exe]
  bios/prom.bin
  images/sony_disk.qcow2

The script connects to the PROM serial socket and the S403 socket, sends "B"
at the PROM "->" prompt, and writes the serial output to serial.bin.

Usage:
  python3 tools/run_qemu.py --snapshot
  python3 tools/run_qemu.py --qemu /path/to/qemu-system-ppc --disk disk.img --disk-format raw
"""

import argparse
import os
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SERIAL_PORT = 4516
S403_PORT = 5516
KEY_PORT = 5016
MON_PORT = 12582
CTL_PORT = 12583


def resolve_arg(p):
    s = os.fspath(p)
    if len(s) >= 3 and s[1] == ":" and s[2] in "/\\":
        return Path(s.replace("\\", "/"))
    return Path(s).resolve()


def native_path(path):
    """Use a Windows drive path when running under MSYS/Cygwin."""
    s = resolve_arg(path).as_posix()
    msys = (os.name == "nt" or sys.platform.startswith("cygwin")
            or "MSYSTEM" in os.environ)
    if msys and len(s) >= 3 and s[0] == "/" and s[2] == "/":
        s = s[1].upper() + ":" + s[2:]
    return s


def find_qemu():
    names = ["qemu-system-ppc.exe", "qemu-system-ppc"]
    dirs = [
        ROOT / "qemu" / "qemu-6.2.0" / "build",
        ROOT / "qemu" / "qemu-6.2.0" / "build2",
    ]
    for d in dirs:
        for name in names:
            p = d / name
            if p.is_file():
                return p
    return None


def connect_port(port, timeout, proc):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc.poll() is not None:
            return None
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=1)
            s.setblocking(False)
            return s
        except OSError:
            time.sleep(0.1)
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--qemu", help="qemu-system-ppc executable")
    ap.add_argument("--bios", default=str(ROOT / "bios" / "prom.bin"),
                    help="boot PROM image (default: bios/prom.bin)")
    ap.add_argument("--disk", default=str(ROOT / "images" / "sony_disk.qcow2"),
                    help="disk image (default: images/sony_disk.qcow2)")
    ap.add_argument("--disk-format", choices=("qcow2", "raw"), default=None,
                    help="disk format (default: from the filename extension)")
    ap.add_argument("--seconds", type=int, default=450,
                    help="maximum run time in seconds (default: 450)")
    ap.add_argument("--snapshot", action="store_true",
                    help="use a temporary snapshot and leave the disk unchanged")
    ap.add_argument("--no-send-b", action="store_true",
                    help="do not send B at the PROM menu")
    ap.add_argument("--serial-out", default="serial.bin",
                    help="serial capture file (default: serial.bin)")
    ap.add_argument("--qemu-log", default="qemu.log",
                    help="QEMU -d unimp log file (default: qemu.log)")
    ap.add_argument("--stderr-out", default="qemu_stderr.log",
                    help="QEMU stderr file (default: qemu_stderr.log)")
    args = ap.parse_args()

    qemu = resolve_arg(args.qemu) if args.qemu else find_qemu()
    if qemu is None or not qemu.is_file():
        raise SystemExit(
            "QEMU executable not found. Build it with docs/BUILD.md or pass --qemu.")
    bios = resolve_arg(args.bios)
    disk = resolve_arg(args.disk)
    if not bios.is_file():
        raise SystemExit(
            "BIOS not found: %s\nPlace your own 128 KiB Series 1 PROM dump at bios/prom.bin." % bios)
    if not disk.is_file():
        raise SystemExit(
            "Disk not found: %s\nBuild it with docs/SONY_TBK.md." % disk)
    fmt = args.disk_format or ("qcow2" if disk.suffix.lower() == ".qcow2" else "raw")

    cmd = [
        native_path(qemu), "-M", "tivo-s1", "-m", "16M",
        "-bios", native_path(bios),
        "-drive", "if=none,id=tivo-disk,format=%s,file=%s" %
                  (fmt, native_path(disk)),
        "-display", "none",
        "-monitor", "tcp:127.0.0.1:%d,server=on,wait=off" % MON_PORT,
        "-d", "unimp", "-D", native_path(Path(args.qemu_log)),
        "-serial", "tcp:127.0.0.1:%d,server=on,wait=on" % SERIAL_PORT,
        "-serial", "tcp:127.0.0.1:%d,server=on,wait=off" % S403_PORT,
    ]
    if args.snapshot:
        cmd.insert(1, "-snapshot")

    env = os.environ.copy()
    env["PATH"] = str(qemu.parent) + os.pathsep + env.get("PATH", "")
    snap_dir = None
    if args.snapshot:
        snap_dir = tempfile.mkdtemp(prefix="tiemu_snap_", dir=str(ROOT))
        snap_native = native_path(snap_dir)
        env["TMPDIR"] = snap_native
        env["TMP"] = snap_native
        env["TEMP"] = snap_native
    errf = open(args.stderr_out, "wb")
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=errf, env=env)
    print("qemu pid=%d disk=%s (%s)" % (proc.pid, disk, fmt), flush=True)

    s = connect_port(SERIAL_PORT, 30, proc)
    if s is None:
        print("no serial connection", flush=True)
        proc.kill()
        errf.close()
        raise SystemExit(1)
    mon = connect_port(MON_PORT, 10, proc)
    if mon is None:
        print("no monitor connection", flush=True)
        s.close()
        proc.kill()
        errf.close()
        raise SystemExit(1)
    print("serial+monitor connected", flush=True)

    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("127.0.0.1", KEY_PORT))
    ls.listen(5)
    ls.setblocking(False)
    clients = []

    cs = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    cs.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    cs.bind(("127.0.0.1", CTL_PORT))
    cs.listen(5)
    cs.setblocking(False)
    ctl_clients = {}

    buf = bytearray()
    monbuf = bytearray()
    sent_b = False
    start = time.time()
    last_report = start
    try:
        with open(args.serial_out, "wb") as f:
            while True:
                now = time.time()
                if now - start >= args.seconds:
                    print("max wait reached", flush=True)
                    break
                if proc.poll() is not None:
                    print("qemu exited rc=%s at %.1fs" %
                          (proc.returncode, now - start), flush=True)
                    break
                rlist = [ls, cs, s, mon] + list(clients) + list(ctl_clients)
                try:
                    r, _, _ = select.select(rlist, [], [], 0.5)
                except OSError:
                    r = []
                if ls in r:
                    c, _ = ls.accept()
                    c.setblocking(False)
                    clients.append(c)
                for c in list(clients):
                    if c in r:
                        try:
                            data = c.recv(4096)
                        except OSError:
                            data = b""
                        if not data:
                            clients.remove(c)
                            c.close()
                        else:
                            try:
                                s.sendall(data)
                            except OSError as e:
                                print("key send fail", e, flush=True)
                if cs in r:
                    c, _ = cs.accept()
                    c.setblocking(False)
                    monbuf.clear()
                    ctl_clients[c] = bytearray()
                for c, cbuf in list(ctl_clients.items()):
                    if c in r:
                        try:
                            data = c.recv(4096)
                        except OSError:
                            data = b""
                        if not data:
                            del ctl_clients[c]
                            c.close()
                        else:
                            cbuf.extend(data)
                            if b"\n" in cbuf:
                                try:
                                    mon.sendall(bytes(cbuf))
                                except OSError as e:
                                    print("mon send fail", e, flush=True)
                                cbuf.clear()
                if s in r:
                    try:
                        data = s.recv(65536)
                    except (BlockingIOError, ConnectionResetError):
                        data = b""
                    if not data:
                        print("serial EOF at %.1fs" % (now - start), flush=True)
                    else:
                        buf += data
                        f.write(data)
                        f.flush()
                        if not sent_b and not args.no_send_b and b"->" in buf:
                            try:
                                s.sendall(b"B")
                                sent_b = True
                                print("SENT B at %.1fs" % (now - start), flush=True)
                            except OSError as e:
                                print("B fail", e, flush=True)
                if mon in r:
                    try:
                        d = mon.recv(65536)
                    except (BlockingIOError, ConnectionResetError):
                        d = b""
                    if not d:
                        print("monitor EOF", flush=True)
                    else:
                        monbuf += d
                        if ctl_clients:
                            out = bytes(monbuf)
                            monbuf.clear()
                            for c in list(ctl_clients):
                                try:
                                    c.sendall(out)
                                except OSError:
                                    pass
                                if b"(qemu)" in out:
                                    try:
                                        c.close()
                                    except OSError:
                                        pass
                                    del ctl_clients[c]
                if now - last_report >= 15:
                    tail = bytes(buf[-80:]).decode("latin1", "replace").replace("\r", "")
                    print("t=%.0fs sent=%s bytes=%d mon=%d ctl=%d tail=%r" %
                          (now - start, sent_b, len(buf), len(monbuf),
                           len(ctl_clients), tail), flush=True)
                    last_report = now
    finally:
        for c in clients:
            c.close()
        for c in ctl_clients:
            c.close()
        ls.close()
        cs.close()
        s.close()
        mon.close()
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        errf.close()
        if snap_dir is not None:
            shutil.rmtree(snap_dir, ignore_errors=True)
        print("done elapsed=%.1fs bytes=%d" % (time.time() - start, len(buf)), flush=True)


if __name__ == "__main__":
    main()
