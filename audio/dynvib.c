/* Dynamic vibration for the ef60: audio HAL glue. See dynvib.h and dynvib_dsp.h. */
#define LOG_TAG "audio_hw_ef60_dynvib"

#include "dynvib.h"
#include "dynvib_dsp.h"
#include "musicled.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <cutils/str_parms.h>
#include <log/log.h>

#define PARAM_SWITCH    "dynamic_vibration"
#define PARAM_LEVEL     "dynamic_vibration_level"
#define PARAM_GAIN      "dynamic_vibration_audio_gain"
#define PARAM_BT_DELAY  "dynamic_vibration_bt_delay"
#define PARAM_PATH      "dynamic_vibration_path"

/* The motor is on the PM8941 vibrator output (mainline pm8xxx-vibrator). The vibrator HAL plays
 * its own effect on the same input device; the kernel (ff-memless) adds the effects up, so a
 * notification or a call still vibrates while this is active. */
#define FF_NAME         "pm8xxx_vib_ffmemless"

#define NS_PER_MS       1000000LL
#define HOP_NS          (DYNVIB_HOP_MS * NS_PER_MS)
/* An eccentric mass motor needs some tens of ms to spin up: the strength of a hop is applied
 * this much before the hop is heard. Not measured on this motor yet. */
#define MOTOR_LEAD_MS   30
/* Longest time a strength waits for its sound (Bluetooth: delay report + offset). */
#define MAX_DELAY_MS    1000
/* The Xperia setting (somc.media_vibration_bt_delay): how long the vibration is delayed on
 * Bluetooth outputs, used as it is (the Xperia does not ask the stack for its delay). */
#define BT_DELAY_MIN    0
#define BT_DELAY_MAX    500
#define BT_DELAY_DEFAULT 250
/* Each upload lasts this long: if the stream just stops being written (pause), the motor stops
 * by itself. A steady strength is uploaded again every REFRESH. */
#define EFFECT_MS       100
#define REFRESH_NS      (50 * NS_PER_MS)
/* A gap this long between two buffers is a new start: forget the signal history. An output
 * that has not been written to for this long no longer owns the motor. */
#define GAP_NS          (250 * NS_PER_MS)
#define OPEN_RETRY_NS   (5000 * NS_PER_MS)
#define QUEUE_LEN       256

struct item {
    int64_t due;
    uint8_t strength;
};

static struct dynvib {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t thread;
    bool thread_ok;

    /* settings */
    bool enabled;
    int level;                 /* 0..3 */
    bool busy;
    float gain;
    bool gain_set;
    int bt_delay_ms;

    bool dsp_ok;
    struct dynvib_dsp dsp;
    bool active;               /* the last buffer of the owner was converted */
    enum dynvib_source owner;  /* output the conversion follows */
    int64_t last_write;        /* time of the last converted buffer */
    int64_t next_due;
    uint32_t delay_ms;         /* last delay used (for dumpsys) */

    struct item queue[QUEUE_LEN];
    unsigned int head, count;

    /* vibrator (worker thread, except open) */
    int fd;
    bool fd_tried;
    int effect_id;
    int64_t open_failed_at;
    uint8_t applied;           /* strength the motor was last set to */
    int64_t applied_at;

    /* for dumpsys */
    uint64_t hops, hops_on, uploads, errors, dropped, ignored;
} g = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER,
    .fd = -1,
    .effect_id = -1,
    .bt_delay_ms = BT_DELAY_DEFAULT,
};

static int64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* g.lock held */
static bool ff_open(void)
{
    DIR *dir;
    struct dirent *de;

    if (g.fd >= 0)
        return true;
    if (g.open_failed_at && now_ns() - g.open_failed_at < OPEN_RETRY_NS)
        return false;

    dir = opendir("/dev/input");
    while (dir && (de = readdir(dir)) != NULL) {
        char path[64], name[80] = {0};
        int fd;

        if (strncmp(de->d_name, "event", 5) != 0)
            continue;
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && !strcmp(name, FF_NAME)) {
            g.fd = fd;
            ALOGI("vibrator: %s", path);
            break;
        }
        close(fd);
    }
    if (dir)
        closedir(dir);
    if (g.fd < 0) {
        ALOGE("input device %s not found or not accessible (%s)", FF_NAME, strerror(errno));
        g.open_failed_at = now_ns();
        return false;
    }
    g.open_failed_at = 0;
    return true;
}

/*
 * Start (1) or stop (0) the uploaded effect. The input core passes EV_FF events written to the
 * device on to its readers too (InputReader has it open) and queues them until a SYN_REPORT: without
 * one they went out only when the queue was full, with the stale timestamp of its first event
 * ("Slow read detected for device 'pm8xxx_vib_ffmemless'"). End each request with SYN_REPORT.
 */
static bool ff_playback(int value)
{
    struct input_event ev[2];

    memset(ev, 0, sizeof(ev));
    ev[0].type = EV_FF;
    ev[0].code = g.effect_id;
    ev[0].value = value;
    ev[1].type = EV_SYN;
    ev[1].code = SYN_REPORT;
    return write(g.fd, ev, sizeof(ev)) == (ssize_t)sizeof(ev);
}

/* worker thread, no lock held: fd, effect_id, applied* are only used here once the fd is open */
static void ff_apply(uint8_t strength, int64_t now)
{
    if (g.fd < 0)
        return;
    if (strength == g.applied && (strength == 0 || now - g.applied_at < REFRESH_NS))
        return;

    if (strength == 0) {
        if (g.effect_id >= 0) {
            if (!ff_playback(0))
                g.errors++;
        }
    } else {
        struct ff_effect ff;
        /* pm8xxx-vibrator: speed = magnitude >> 8; 254 is the highest voltage step (3.1 V) */
        unsigned int speed = strength > 254 ? 254 : strength;

        memset(&ff, 0, sizeof(ff));
        ff.type = FF_RUMBLE;
        ff.id = g.effect_id;
        ff.u.rumble.strong_magnitude = (speed << 8) | 0xff;
        ff.replay.length = EFFECT_MS;
        if (ioctl(g.fd, EVIOCSFF, &ff) < 0) {
            if (g.errors++ % 500 == 0)
                ALOGE("EVIOCSFF: %s", strerror(errno));
            return;
        }
        g.effect_id = ff.id;
        if (!ff_playback(1))
            g.errors++;
        g.uploads++;
    }
    g.applied = strength;
    g.applied_at = now;
}

static void *worker(void *arg __unused)
{
    pthread_mutex_lock(&g.lock);
    for (;;) {
        struct item it;
        struct timespec ts;
        int64_t now;

        if (g.count == 0) {
            pthread_cond_wait(&g.cond, &g.lock);
            continue;
        }
        it = g.queue[g.head];
        now = now_ns();
        if (it.due > now) {
            /* woken early when the queue is replaced (a stop must not wait behind a strength
             * that is due later) */
            ts.tv_sec = it.due / 1000000000LL;
            ts.tv_nsec = it.due % 1000000000LL;
            pthread_cond_timedwait(&g.cond, &g.lock, &ts);
            continue;
        }
        g.head = (g.head + 1) % QUEUE_LEN;
        g.count--;
        pthread_mutex_unlock(&g.lock);

        /* a strength that is far too late is not applied (a stop always is) */
        if (it.strength == 0 || now - it.due < EFFECT_MS * NS_PER_MS)
            ff_apply(it.strength, now);

        pthread_mutex_lock(&g.lock);
    }
    return NULL;
}

/* g.lock held */
static bool worker_start(void)
{
    pthread_condattr_t attr;

    if (g.thread_ok)
        return true;
    /* the worker waits on CLOCK_MONOTONIC */
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&g.cond, &attr);
    pthread_condattr_destroy(&attr);
    if (pthread_create(&g.thread, NULL, worker, NULL) != 0)
        return false;
    pthread_setname_np(g.thread, "dynvib");
    g.thread_ok = true;
    return true;
}

/* g.lock held */
static void enqueue(int64_t due, uint8_t strength)
{
    if (g.count == QUEUE_LEN) {
        g.dropped++;
        return;
    }
    g.queue[(g.head + g.count) % QUEUE_LEN] = (struct item){due, strength};
    g.count++;
}

/* g.lock held: the owner stopped or may not vibrate any more */
static void deactivate(void)
{
    if (!g.active)
        return;
    g.active = false;
    /* drop what is still waiting, then stop the motor */
    g.count = 0;
    enqueue(now_ns(), 0);
    pthread_cond_signal(&g.cond);
}

/* g.lock held. The screen state is not a condition (2026-12-10, owner's request: music with the
 * screen off vibrates too); the Xperia original stops on screen_state=off. */
static bool allowed(void)
{
    return g.enabled && g.level > 0 && !g.busy;
}

void dynvib_set_parameters(struct str_parms *parms)
{
    int v;
    float f;

    musicled_set_parameters(parms);
    pthread_mutex_lock(&g.lock);
    if (str_parms_get_int(parms, PARAM_SWITCH, &v) >= 0) {
        if (g.enabled != (v != 0))
            ALOGI("switch %d", v != 0);
        g.enabled = v != 0;
    }
    if (str_parms_get_int(parms, PARAM_LEVEL, &v) >= 0) {
        if (v < 0)
            v = 0;
        if (v > DYNVIB_MAX_LEVEL)
            v = DYNVIB_MAX_LEVEL;
        if (g.level != v)
            ALOGI("level %d -> %d", g.level, v);
        g.level = v;
    }
    if (str_parms_get_float(parms, PARAM_GAIN, &f) >= 0) {
        g.gain = f;
        g.gain_set = true;
    }
    if (str_parms_get_int(parms, PARAM_BT_DELAY, &v) >= 0) {
        if (v < BT_DELAY_MIN)
            v = BT_DELAY_MIN;
        if (v > BT_DELAY_MAX)
            v = BT_DELAY_MAX;
        g.bt_delay_ms = v;
    }
    if (!allowed())
        deactivate();
    pthread_mutex_unlock(&g.lock);
}

void dynvib_get_parameters(struct str_parms *query, struct str_parms *reply)
{
    musicled_get_parameters(query, reply);
    pthread_mutex_lock(&g.lock);
    if (str_parms_has_key(query, PARAM_PATH))
        str_parms_add_int(reply, PARAM_PATH, g.enabled && ff_open());
    if (str_parms_has_key(query, PARAM_LEVEL))
        str_parms_add_int(reply, PARAM_LEVEL, g.level);
    if (str_parms_has_key(query, PARAM_BT_DELAY))
        str_parms_add_int(reply, PARAM_BT_DELAY, g.bt_delay_ms);
    pthread_mutex_unlock(&g.lock);
}

void dynvib_set_busy(bool busy)
{
    musicled_set_busy(busy);
    pthread_mutex_lock(&g.lock);
    g.busy = busy;
    if (busy)
        deactivate();
    pthread_mutex_unlock(&g.lock);
}

void dynvib_write(enum dynvib_source source, unsigned int rate, unsigned int channels,
                  const int16_t *pcm, size_t frames, bool usable, uint32_t delay_ms)
{
    uint8_t hops[DYNVIB_MAX_HOPS];
    int16_t stereo[2 * 512];
    int64_t now, delay_ns;
    int delay;

    if (source >= DYNVIB_SRC_COUNT || (channels != 1 && channels != 2) || !rate)
        return;
    /* dynamic RGB illumination: the same buffer, its own switch and conversion */
    musicled_write((int)source, rate, channels, pcm, frames, usable, delay_ms);
    pthread_mutex_lock(&g.lock);
    now = now_ns();

    /* One motor: the Bluetooth output wins while it is being written to (media is routed there;
     * what the speaker plays at the same time is a notification or an alarm). */
    if (source != g.owner && g.active && now - g.last_write <= GAP_NS && source < g.owner) {
        g.ignored++;
        pthread_mutex_unlock(&g.lock);
        return;
    }
    if (!usable || !allowed() || !ff_open() || !worker_start()) {
        if (source == g.owner)
            deactivate();
        pthread_mutex_unlock(&g.lock);
        return;
    }

    if (source != g.owner || !g.dsp_ok || g.dsp.rate != rate) {
        deactivate();
        dynvib_dsp_init(&g.dsp, rate);
        g.dsp_ok = true;
        g.owner = source;
    }

    /* Bluetooth: the Xperia setting alone (not the delay the stack reports); the motor needs its
     * lead in both cases */
    delay = (source == DYNVIB_SRC_BLUETOOTH ? g.bt_delay_ms : (int)delay_ms) - MOTOR_LEAD_MS;
    if (delay < 0)
        delay = 0;
    if (delay > MAX_DELAY_MS)
        delay = MAX_DELAY_MS;
    g.delay_ms = (uint32_t)delay;
    delay_ns = delay * NS_PER_MS;

    if (!g.active || now - g.last_write > GAP_NS) {
        dynvib_dsp_reset(&g.dsp);
        g.next_due = now + delay_ns;
        g.active = true;
    }
    g.last_write = now;
    dynvib_dsp_set_level(&g.dsp, g.level);
    dynvib_dsp_set_media_gain(&g.dsp, g.gain_set ? g.gain : 1.0f);

    /* The timeline follows the writes and the reported delay; small differences are left alone
     * (jitter of the writes), larger ones are followed. */
    if (g.next_due < now + delay_ns - 4 * HOP_NS || g.next_due > now + delay_ns + 12 * HOP_NS)
        g.next_due = now + delay_ns;

    while (frames > 0) {
        size_t chunk = frames > 512 ? 512 : frames;
        const int16_t *in = pcm;
        size_t n, i;

        if (channels == 1) {
            for (i = 0; i < chunk; i++)
                stereo[2 * i] = stereo[2 * i + 1] = pcm[i];
            in = stereo;
        }
        n = dynvib_dsp_process(&g.dsp, in, chunk, hops, DYNVIB_MAX_HOPS);
        for (i = 0; i < n; i++) {
            enqueue(g.next_due, hops[i]);
            g.next_due += HOP_NS;
            g.hops++;
            if (hops[i])
                g.hops_on++;
        }
        pcm += channels * chunk;
        frames -= chunk;
    }
    pthread_cond_signal(&g.cond);
    pthread_mutex_unlock(&g.lock);
}

void dynvib_stop(enum dynvib_source source)
{
    musicled_stop((int)source);
    pthread_mutex_lock(&g.lock);
    if (source == g.owner)
        deactivate();
    pthread_mutex_unlock(&g.lock);
}

void dynvib_dump(int fd)
{
    musicled_dump(fd);
    pthread_mutex_lock(&g.lock);
    dprintf(fd, "  dynamic vibration: switch %d level %d busy %d gain %.4f bt offset %d ms, "
            "vibrator %s, %s (%s output, delay %u ms), hops %" PRIu64 " (on %" PRIu64
            "), uploads %" PRIu64 ", errors %" PRIu64 ", dropped %" PRIu64 ", ignored %" PRIu64 "\n",
            g.enabled, g.level, g.busy, g.gain_set ? g.gain : 1.0f,
            g.bt_delay_ms,
            g.fd >= 0 ? "open" : (g.open_failed_at ? "not accessible" : "not opened"),
            g.active ? "active" : "idle",
            g.owner == DYNVIB_SRC_BLUETOOTH ? "bluetooth" : "primary", g.delay_ms,
            g.hops, g.hops_on, g.uploads, g.errors, g.dropped, g.ignored);
    pthread_mutex_unlock(&g.lock);
}
