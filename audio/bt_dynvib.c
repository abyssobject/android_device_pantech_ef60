/*
 * audio.bluetooth.ef60: the Bluetooth audio HAL module (audio.bluetooth.default) with dynamic
 * vibration.
 *
 * Bluetooth A2DP / LE audio is a different audio HAL module than the primary one: the PCM of that
 * output never reaches audio_hw.c. The audio HAL service looks for audio.bluetooth.<ro.hardware>
 * before audio.bluetooth.default, so this module is loaded in its place; it loads the real one,
 * hands out its device unchanged and only looks at what is written to its output streams (the
 * PCM before it is encoded) and at the latency the Bluetooth stack reports for it.
 * Everything else is the AOSP module; if anything here fails, the streams are left as they are.
 */
#define LOG_TAG "audio_bt_ef60_dynvib"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include <log/log.h>

#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <system/audio.h>

#include "dynvib.h"

#define INNER_PATH      "/vendor/lib/hw/audio.bluetooth.default.so"
#define MAX_STREAMS     8
/* The latency comes from the Bluetooth stack (a binder call): asked again this often. */
#define LATENCY_EVERY_NS 500000000LL

struct wrapped {
    struct audio_stream_out *stream;   /* NULL = free slot */
    ssize_t (*write)(struct audio_stream_out *, const void *, size_t);
    int (*standby)(struct audio_stream *);
    uint32_t latency_ms;
    int64_t latency_at;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct wrapped g_streams[MAX_STREAMS];
static int (*g_open_output_stream)(struct audio_hw_device *, audio_io_handle_t, audio_devices_t,
                                   audio_output_flags_t, struct audio_config *,
                                   struct audio_stream_out **, const char *);
static void (*g_close_output_stream)(struct audio_hw_device *, struct audio_stream_out *);

static int64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* g_lock held */
static struct wrapped *find(const struct audio_stream_out *stream)
{
    for (int i = 0; i < MAX_STREAMS; i++)
        if (g_streams[i].stream == stream)
            return &g_streams[i];
    return NULL;
}

static ssize_t wrap_write(struct audio_stream_out *stream, const void *buffer, size_t bytes)
{
    ssize_t (*write)(struct audio_stream_out *, const void *, size_t) = NULL;
    struct wrapped *w;
    uint32_t latency_ms = 0;
    bool ask = false;
    ssize_t ret;

    pthread_mutex_lock(&g_lock);
    w = find(stream);
    if (w) {
        write = w->write;
        latency_ms = w->latency_ms;
        ask = now_ns() - w->latency_at > LATENCY_EVERY_NS;
    }
    pthread_mutex_unlock(&g_lock);
    if (!write)
        return -ENODEV; /* not ours: cannot happen, the pointer is only set on wrapped streams */

    ret = write(stream, buffer, bytes);

    /* What was accepted (the rest is written again by the caller) is on its way now. */
    if (ret > 0 && stream->common.get_format(&stream->common) == AUDIO_FORMAT_PCM_16_BIT) {
        const unsigned int channels =
                audio_channel_count_from_out_mask(stream->common.get_channels(&stream->common));
        const uint32_t rate = stream->common.get_sample_rate(&stream->common);

        if (ask) {
            latency_ms = stream->get_latency(stream);
            pthread_mutex_lock(&g_lock);
            w = find(stream);
            if (w) {
                w->latency_ms = latency_ms;
                w->latency_at = now_ns();
            }
            pthread_mutex_unlock(&g_lock);
        }
        if ((channels == 1 || channels == 2) && rate >= 8000 && rate <= 96000)
            dynvib_write(DYNVIB_SRC_BLUETOOTH, rate, channels, (const int16_t *)buffer,
                         (size_t)ret / (channels * sizeof(int16_t)), true, latency_ms);
    }
    return ret;
}

static int wrap_standby(struct audio_stream *stream)
{
    int (*standby)(struct audio_stream *) = NULL;
    struct wrapped *w;

    pthread_mutex_lock(&g_lock);
    w = find((struct audio_stream_out *)stream);
    if (w)
        standby = w->standby;
    pthread_mutex_unlock(&g_lock);
    dynvib_stop(DYNVIB_SRC_BLUETOOTH);
    return standby ? standby(stream) : 0;
}

static int wrap_open_output_stream(struct audio_hw_device *dev, audio_io_handle_t handle,
                                   audio_devices_t devices, audio_output_flags_t flags,
                                   struct audio_config *config,
                                   struct audio_stream_out **stream_out, const char *address)
{
    int ret = g_open_output_stream(dev, handle, devices, flags, config, stream_out, address);

    if (ret == 0 && stream_out && *stream_out) {
        struct audio_stream_out *s = *stream_out;

        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < MAX_STREAMS; i++) {
            if (g_streams[i].stream)
                continue;
            g_streams[i] = (struct wrapped){
                .stream = s, .write = s->write, .standby = s->common.standby,
            };
            s->write = wrap_write;
            s->common.standby = wrap_standby;
            ALOGI("output stream %d (device 0x%x): dynamic vibration attached", handle, devices);
            break;
        }
        pthread_mutex_unlock(&g_lock);
    }
    return ret;
}

static void wrap_close_output_stream(struct audio_hw_device *dev, struct audio_stream_out *stream)
{
    struct wrapped *w;

    pthread_mutex_lock(&g_lock);
    w = find(stream);
    if (w) {
        /* the module closes the stream through its own functions */
        stream->write = w->write;
        stream->common.standby = w->standby;
        w->stream = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    dynvib_stop(DYNVIB_SRC_BLUETOOTH);
    g_close_output_stream(dev, stream);
}

static int wrap_open(const hw_module_t *module __unused, const char *name, hw_device_t **device)
{
    static struct hw_module_t *inner;
    struct audio_hw_device *adev;
    int ret;

    pthread_mutex_lock(&g_lock);
    if (!inner) {
        void *handle = dlopen(INNER_PATH, RTLD_NOW);

        inner = handle ? dlsym(handle, HAL_MODULE_INFO_SYM_AS_STR) : NULL;
        if (!inner)
            ALOGE("cannot load %s: %s", INNER_PATH, dlerror());
    }
    pthread_mutex_unlock(&g_lock);
    if (!inner || !inner->methods || !inner->methods->open)
        return -ENOENT;

    ret = inner->methods->open(inner, name, device);
    if (ret != 0 || !device || !*device)
        return ret;

    adev = (struct audio_hw_device *)*device;
    pthread_mutex_lock(&g_lock);
    if (adev->open_output_stream != wrap_open_output_stream) {
        g_open_output_stream = adev->open_output_stream;
        g_close_output_stream = adev->close_output_stream;
        adev->open_output_stream = wrap_open_output_stream;
        adev->close_output_stream = wrap_close_output_stream;
    }
    pthread_mutex_unlock(&g_lock);
    ALOGI("%s opened, output streams are watched for dynamic vibration", INNER_PATH);
    return 0;
}

static struct hw_module_methods_t hal_module_methods = {
    .open = wrap_open,
};

struct audio_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = AUDIO_HARDWARE_MODULE_ID,
        .name = "ef60 Bluetooth audio HAL (AOSP module + dynamic vibration)",
        .author = "ef60-port",
        .methods = &hal_module_methods,
    },
};
