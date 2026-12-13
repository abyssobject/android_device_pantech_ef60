/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * zstd -19 of one file. usage: ef60_zstd <input> <output>
 */
#include <stdio.h>
#include <stdlib.h>
#include <zstd.h>

int main(int argc, char** argv) {
    FILE* f;
    long size;

    if (argc != 3 || !(f = fopen(argv[1], "rb")) || fseek(f, 0, SEEK_END) || (size = ftell(f)) <= 0) {
        fprintf(stderr, "usage: %s <input> <output>\n", argv[0]);
        return 1;
    }
    rewind(f);
    size_t bound = ZSTD_compressBound(size);
    void* in = malloc(size);
    void* out = malloc(bound);
    if (!in || !out || fread(in, 1, size, f) != (size_t)size) return 1;
    fclose(f);

    ZSTD_CCtx* ctx = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(ctx, ZSTD_c_compressionLevel, 19);
    /* The kernel allocates the window with vmalloc() and frees it after unpacking: 32 MB of 240 MB */
    ZSTD_CCtx_setParameter(ctx, ZSTD_c_windowLog, 25);
    ZSTD_CCtx_setParameter(ctx, ZSTD_c_enableLongDistanceMatching, 1);
    ZSTD_CCtx_setParameter(ctx, ZSTD_c_checksumFlag, 1);
    size_t n = ZSTD_compress2(ctx, out, bound, in, size);
    if (ZSTD_isError(n)) {
        fprintf(stderr, "%s\n", ZSTD_getErrorName(n));
        return 1;
    }
    f = fopen(argv[2], "wb");
    if (!f || fwrite(out, 1, n, f) != n || fclose(f)) return 1;
    return 0;
}
