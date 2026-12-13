#!/usr/bin/env python3
"""Make a CAF-LK style boot image with a QCDT block from an AOSP header-v0 boot.img.

CAF boot_img_hdr (msm LK):           AOSP v0 boot_img_hdr:
  ... u32 page_size                    ... u32 page_size
  u32 dt_size        (offset 40)       u32 header_version (=0)
  u32 unused         (offset 44)       u32 os_version
  u8 name[16] ...                      u8 name[16] ...
The QCDT image is appended after kernel/ramdisk/second, page aligned, and dt_size
records its length. The image id (SHA1) is recomputed the way CAF mkbootimg does
(kernel, ramdisk, second, dt with their sizes).
"""
import hashlib, struct, sys

def pad(n, p):
    return (p - n % p) % p

def main(src, dtimg, out):
    b = bytearray(open(src, "rb").read())
    dt = open(dtimg, "rb").read()
    assert b[:8] == b"ANDROID!", "not an Android boot image"
    ksz, kaddr, rsz, raddr, ssz, saddr, taddr, page, hver = struct.unpack_from("<9I", b, 8)
    assert hver == 0, "only header v0 is supported"
    off = page
    k = b[off:off + ksz]; off += ksz + pad(ksz, page)
    r = b[off:off + rsz]; off += rsz + pad(rsz, page)
    s = b[off:off + ssz]; off += ssz + pad(ssz, page)
    body_end = off
    struct.pack_into("<I", b, 40, len(dt))       # dt_size (CAF) in the header_version slot
    sha = hashlib.sha1()
    for blob in (k, r, s, dt):
        sha.update(blob); sha.update(struct.pack("<I", len(blob)))
    idoff = 8 + 10 * 4 + 16 + 512                  # after name[16] and cmdline[512]
    b[idoff:idoff + 32] = sha.digest() + b"\0" * 12
    img = bytes(b[:body_end]) + dt + b"\0" * pad(len(dt), page)
    open(out, "wb").write(img)
    print("kernel %d ramdisk %d second %d dt %d page %d -> %s (%d bytes)" % (ksz, rsz, ssz, len(dt), page, out, len(img)))

if __name__ == "__main__":
    main(*sys.argv[1:4])
