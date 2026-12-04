/*
 * libfpc1080bmp: stands in for libjnigraphics in the stock CrucialTec matcher
 * (libfpc1080_jni.so). The matcher imports AndroidBitmap_* only for its JNI
 * capture functions (CaptureAndEnrol / CaptureAndVerify / CaptureAndSwipeTest),
 * which the fingerprint HAL never calls. The stubs fail like libjnigraphics does
 * without a Java VM, so a wrong caller gets an error instead of a bitmap.
 */
#include <stddef.h>

#define ANDROID_BITMAP_RESULT_JNI_EXCEPTION (-3)

struct AndroidBitmapInfo;

int AndroidBitmap_getInfo(void* env, void* bitmap, struct AndroidBitmapInfo* info) {
    (void)env;
    (void)bitmap;
    (void)info;
    return ANDROID_BITMAP_RESULT_JNI_EXCEPTION;
}

int AndroidBitmap_lockPixels(void* env, void* bitmap, void** addr) {
    (void)env;
    (void)bitmap;
    if (addr != NULL)
        *addr = NULL;
    return ANDROID_BITMAP_RESULT_JNI_EXCEPTION;
}

int AndroidBitmap_unlockPixels(void* env, void* bitmap) {
    (void)env;
    (void)bitmap;
    return ANDROID_BITMAP_RESULT_JNI_EXCEPTION;
}
