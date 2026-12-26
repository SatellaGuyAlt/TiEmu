#!/usr/bin/env python3
"""Tiny read-only ext2 reader for the TiVo root partition (p4.bin).

Usage:
  python3 tools/ext2ls.py IMG ls [path]
  python3 tools/ext2ls.py IMG cat path > outfile
"""
import struct
import sys

class Ext2:
    def __init__(self, data):
        self.d = data
        sb = data[1024:2048]
        self.inodes, self.blocks = struct.unpack_from('<II', sb, 0)
        self.log_bs, = struct.unpack_from('<I', sb, 24)
        self.bs = 1024 << self.log_bs
        self.bpg, = struct.unpack_from('<I', sb, 32)
        self.ipg, = struct.unpack_from('<I', sb, 40)
        self.rev, = struct.unpack_from('<I', sb, 76)
        self.isz = struct.unpack_from('<H', sb, 88)[0] if self.rev else 128
        self.gdt = (2 if self.bs == 1024 else 1) * self.bs
        self.groups = (self.blocks + self.bpg - 1) // self.bpg
        self.itabs = []
        for g in range(self.groups):
            self.itabs.append(struct.unpack_from('<I', data, self.gdt + g * 32 + 8)[0])

    def inode(self, n):
        g = (n - 1) // self.ipg
        i = (n - 1) % self.ipg
        off = self.itabs[g] * self.bs + i * self.isz
        return self.d[off:off + self.isz]

    def blocks_of(self, n):
        b = self.inode(n)
        mode, = struct.unpack_from('<H', b, 0)
        size, = struct.unpack_from('<I', b, 4)
        if (mode & 0xF000) == 0x8000 and self.rev:
            hi, = struct.unpack_from('<I', b, 108)
            size |= hi << 32
        ptrs = struct.unpack_from('<15I', b, 40)
        out = [p for p in ptrs[:12] if p]
        if ptrs[12]:
            out += [x for x in struct.unpack_from('<%dI' % (self.bs // 4), self.d, ptrs[12] * self.bs) if x]
        if ptrs[13]:
            for q in struct.unpack_from('<%dI' % (self.bs // 4), self.d, ptrs[13] * self.bs):
                if q:
                    out += [x for x in struct.unpack_from('<%dI' % (self.bs // 4), self.d, q * self.bs) if x]
        return mode, size, out

    def read(self, n):
        m, s, bl = self.blocks_of(n)
        return b''.join(self.d[p * self.bs:(p + 1) * self.bs] for p in bl)[:s]

    def entries(self, n):
        data = self.read(n)
        off = 0
        res = []
        while off + 8 <= len(data):
            ino, reclen, nl, ft = struct.unpack_from('<IHBB', data, off)
            if reclen < 8:
                break
            if ino:
                res.append((ino, data[off + 8:off + 8 + nl].decode('latin1')))
            off += reclen
        return res

    def lookup(self, path):
        ino = 2
        for part in [p for p in path.split('/') if p]:
            found = None
            for i, name in self.entries(ino):
                if name == part:
                    found = i
                    break
            if found is None:
                raise KeyError(path)
            ino = found
        return ino

def main():
    img, cmd = sys.argv[1], sys.argv[2]
    fs = Ext2(open(img, 'rb').read())
    if cmd == 'ls':
        path = sys.argv[3] if len(sys.argv) > 3 else '/'
        ino = fs.lookup(path)
        for i, name in fs.entries(ino):
            m, s, _ = fs.blocks_of(i)
            kind = 'd' if (m & 0xF000) == 0x4000 else ('l' if (m & 0xF000) == 0xA000 else '-')
            print('%s %10d %s' % (kind, s, name))
    elif cmd == 'cat':
        sys.stdout.buffer.write(fs.read(fs.lookup(sys.argv[3])))

if __name__ == '__main__':
    main()
