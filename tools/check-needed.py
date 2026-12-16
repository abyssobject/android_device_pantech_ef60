#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check a recovery ramdisk: check-needed.py RAMDISK.cpio

Every shared library that an ELF file of the ramdisk names (DT_NEEDED) must be in the ramdisk, in a
directory the linker searches. A missing one stops the program at start: recovery itself, when
libtar needed libboot_control_client.so (not in the list of bootable/recovery/prebuilt/Android.mk),
exited with status 1 at once and the screen stayed black. Exits 1 with the list of missing ones.
"""
import struct
import sys

LIB_DIRS = ('system/lib/', 'system/lib64/', 'vendor/lib/', 'vendor/lib64/', 'odm/lib/', 'odm/lib64/',
            'system/apex/', 'apex/')


def read_cpio(data):
    pos, out = 0, []
    while True:
        if data[pos:pos + 6] != b'070701':
            sys.exit('not a newc archive at %d' % pos)
        h = [int(data[pos + 6 + 8 * i:pos + 14 + 8 * i], 16) for i in range(13)]
        name = data[pos + 110:pos + 110 + h[11] - 1].decode()
        p = (pos + 110 + h[11] + 3) & ~3
        body = data[p:p + h[6]]
        pos = (p + h[6] + 3) & ~3
        if name == 'TRAILER!!!':
            return out
        out.append((name[2:] if name.startswith('./') else name, h[1], body))


def needed(elf):
    if elf[:4] != b'\x7fELF' or elf[5] != 1:
        return []
    is64 = elf[4] == 2
    if is64:
        phoff, = struct.unpack_from('<Q', elf, 32)
        phentsize, phnum = struct.unpack_from('<HH', elf, 54)
    else:
        phoff, = struct.unpack_from('<I', elf, 28)
        phentsize, phnum = struct.unpack_from('<HH', elf, 42)
    loads, dyn = [], None
    for i in range(phnum):
        o = phoff + i * phentsize
        if is64:
            ptype, _, off, vaddr, _, filesz = struct.unpack_from('<IIQQQQ', elf, o)
        else:
            ptype, off, vaddr, _, filesz = struct.unpack_from('<IIIII', elf, o)
        if ptype == 1:
            loads.append((vaddr, off, filesz))
        elif ptype == 2:
            dyn = (off, filesz)
    if not dyn:
        return []
    fmt, size = ('<qQ', 16) if is64 else ('<iI', 8)
    names, strtab = [], None
    for o in range(dyn[0], dyn[0] + dyn[1], size):
        tag, val = struct.unpack_from(fmt, elf, o)
        if tag == 0:
            break
        if tag == 1:
            names.append(val)
        elif tag == 5:
            strtab = val
    if strtab is None:
        return []
    for vaddr, off, filesz in loads:
        if vaddr <= strtab < vaddr + filesz:
            base = strtab - vaddr + off
            break
    else:
        return []
    return [elf[base + n:elf.index(b'\0', base + n)].decode() for n in names]


def main():
    files = read_cpio(open(sys.argv[1], 'rb').read())
    present = {n.rsplit('/', 1)[-1] for n, mode, _ in files
               if n.startswith(LIB_DIRS) and (mode & 0o170000) in (0o100000, 0o120000)}
    missing = {}
    for name, mode, body in files:
        if (mode & 0o170000) != 0o100000:
            continue
        for lib in needed(body):
            if lib not in present:
                missing.setdefault(lib, []).append(name)
    for lib in sorted(missing):
        print('error: %s needed by %s is not in the ramdisk' % (lib, ', '.join(sorted(missing[lib]))))
    sys.exit(1 if missing else 0)


if __name__ == '__main__':
    main()
