#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
#
# Make the CJK font of the recovery (wqy-microhei, of TW_EXTRA_LANGUAGES) small enough for the
# 18 MiB ramdisk of ef60: keep the first face of the collection, and of the ideographs only those of
# the national character sets (GB 2312, Big5, KS X 1001, JIS X 0208); keep every other character
# (Latin, Greek, Cyrillic, symbols, all 11172 Hangul syllables and the jamo, kana, CJK punctuation).
# The translations of the recovery use only ideographs of these sets (checked below).
#
# usage: subset-cjk-font.py <wqy-microhei.ttf> <output.ttf> <languages dir>...
# needs fontTools (pip install fonttools)

import glob
import os
import sys

from fontTools import subset
from fontTools.ttLib import TTCollection


def is_ideograph(cp):
    return (0x3400 <= cp <= 0x4DBF or 0x4E00 <= cp <= 0x9FFF or 0xF900 <= cp <= 0xFAFF
            or 0x20000 <= cp <= 0x3FFFF)


def national_ideographs():
    keep = set()
    for codec in os.environ.get('CJK_CODECS', 'gb2312 big5 euc_kr euc_jp').split():
        for cp in range(0x3400, 0xFB00):
            if not is_ideograph(cp):
                continue
            try:
                chr(cp).encode(codec)
            except UnicodeEncodeError:
                continue
            keep.add(cp)
    return keep


def main():
    src, dst, lang_dirs = sys.argv[1], sys.argv[2], sys.argv[3:]
    coll = TTCollection(src)
    font = coll.fonts[0]
    cmap = font.getBestCmap()
    nat = national_ideographs()
    used = set()
    for d in lang_dirs:
        for f in glob.glob(d + '/*.xml'):
            used |= {ord(c) for c in open(f, encoding='utf-8').read() if is_ideograph(ord(c))}
    missing = sorted(cp for cp in used if cp in cmap and cp not in nat)
    keep = {cp for cp in cmap if not is_ideograph(cp) or cp in nat} | set(missing)
    opts = subset.Options()
    opts.layout_features = ['*']
    opts.name_IDs = ['*']
    opts.name_languages = ['*']
    opts.notdef_outline = True
    opts.glyph_names = False
    opts.hinting = os.environ.get('CJK_HINTING', '1') == '1'
    sub = subset.Subsetter(opts)
    sub.populate(unicodes=keep)
    sub.subset(font)
    font.save(dst)
    print('kept %d of %d characters (%d ideographs of the translations outside the sets, kept)'
          % (len(keep), len(cmap), len(missing)))


if __name__ == '__main__':
    main()
