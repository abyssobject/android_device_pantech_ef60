#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
#
# Make the CJK font of the recovery (wqy-microhei, of TW_EXTRA_LANGUAGES) small enough for the
# 18 MiB ramdisk of ef60 (patch 0031 of bootable/recovery was made with it). It keeps:
#  - the first face of the collection (the one FreeType loads),
#  - every character that is not an ideograph: Latin, Greek, Cyrillic, symbols, all 11172 Hangul
#    syllables and the jamo, kana, CJK punctuation,
#  - the ideographs of KS X 1001 (the 4888 hanja of Korean),
#  - every ideograph that a translation of the recovery uses (Chinese, Japanese).
# The other ideographs (unicode has 20000 more of them) are only in file names: these are drawn
# as empty boxes.
#
# usage: subset-cjk-font.py <wqy-microhei.ttf> <output.ttf> <languages dir>...
# CJK_CODECS (default "euc_kr"): the national sets whose ideographs are kept, as python codecs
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
    for codec in os.environ.get('CJK_CODECS', 'euc_kr').split():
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
    unknown = sorted(cp for cp in used if cp not in cmap)
    if unknown:
        print('not in the font: ' + ' '.join('U+%04X' % cp for cp in unknown))
    extra = {cp for cp in used if cp in cmap and cp not in nat}
    keep = {cp for cp in cmap if not is_ideograph(cp) or cp in nat} | extra
    opts = subset.Options()
    opts.layout_features = ['*']
    opts.name_IDs = ['*']
    opts.name_languages = ['*']
    opts.notdef_outline = True
    opts.glyph_names = False
    opts.hinting = True
    sub = subset.Subsetter(opts)
    sub.populate(unicodes=keep)
    sub.subset(font)
    font.save(dst)
    print('kept %d of %d characters (%d ideographs of the translations outside the sets)'
          % (len(keep), len(cmap), len(extra)))


if __name__ == '__main__':
    main()
