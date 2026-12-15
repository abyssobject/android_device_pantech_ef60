#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Smaller recovery ramdisk with the same files: cpiostrip.py LLVM_STRIP IN.cpio OUT.cpio

Drops the sections of ELF files that only debuggers read (.gnu_debugdata, the symbol table) and
puts files of the same kind next to each other, which compresses better. Names, modes, owners,
links and the content of every other file stay as they are.
"""
import hashlib, os, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

def read(data):
    pos, out = 0, []
    while True:
        if data[pos:pos + 6] != b'070701':
            sys.exit('not a newc archive at %d' % pos)
        h = [int(data[pos + 6 + 8 * i:pos + 14 + 8 * i], 16) for i in range(13)]
        n = data[pos + 110:pos + 110 + h[11] - 1]
        p = (pos + 110 + h[11] + 3) & ~3
        body = data[p:p + h[6]]
        pos = (p + h[6] + 3) & ~3
        if n == b'TRAILER!!!':
            return out, h
        out.append((h, n, body))

def entry(h, name, body):
    h = list(h); h[6] = len(body)
    r = b'070701' + b''.join(b'%08x' % v for v in h) + name + b'\0'
    r += b'\0' * (-len(r) % 4) + body
    return r + b'\0' * (-len(r) % 4)

def main():
    strip, src, dst = sys.argv[1:]
    files, trailer = read(open(src, 'rb').read())
    with tempfile.TemporaryDirectory() as tmp:
        def one(i):
            h, name, body = files[i]
            # the linker keeps its symbols, debuggerd and the unwinder look them up by name
            if (h[1] & 0o170000) != 0o100000 or body[:4] != b'\x7fELF' or name.endswith(b'/linker'):
                return files[i]
            p = os.path.join(tmp, str(i))
            open(p, 'wb').write(body)
            subprocess.run([strip, '--strip-all', '--remove-section=.gnu_debugdata', p], check=True)
            new = open(p, 'rb').read(); os.unlink(p)
            return (h, name, new) if len(new) < len(body) else files[i]
        with ThreadPoolExecutor(os.cpu_count()) as ex:
            files = list(ex.map(one, range(len(files))))
    # the build lists the hashes of the files in the ramdisk
    new = {n: hashlib.sha256(b).hexdigest().encode() for _, n, b in files}
    def relist(body):
        out = []
        for l in body.splitlines(True):
            h, _, n = l.rstrip(b'\n').partition(b'  ')
            k = n[2:] if n.startswith(b'./') else n
            out.append(new[k] + l[len(h):] if k in new and k != b'ramdisk-files.sha256sum' else l)
        return b''.join(out)
    files = [(h, n, relist(b)) if n == b'ramdisk-files.sha256sum' else (h, n, b) for h, n, b in files]

    def kind(f):
        h, name, body = f
        if (h[1] & 0o170000) != 0o100000:
            return (0, b'', b'')              # directories and links first, in their order
        base = name.rsplit(b'/', 1)[-1]
        ext = b'elf' if body[:4] == b'\x7fELF' else base.rsplit(b'.', 1)[-1]
        return (1, ext, b'' if ext == b'elf' else base)
    files.sort(key=kind)
    out = b''.join(entry(*f) for f in files) + entry(trailer, b'TRAILER!!!', b'')
    out += b'\0' * (-len(out) % 256)
    open(dst, 'wb').write(out)

if __name__ == '__main__':
    main()