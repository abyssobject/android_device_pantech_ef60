/*
 * Dynamic RGB illumination for the ef60: the HAL side. See musicled.h and musicled_dsp.h.
 *
 * The buffers the outputs write are converted (musicled_dsp) to one colour per 20 ms, queued
 * with the time they will be heard, and sent to the lights HAL at that time (datagram socket
 * /dev/socket/ef60_musicled, created by init for the lights service). The lights HAL owns the
 * LED: it shows the music colour unless a notification, an attention light or a low battery
 * blink is on, and it goes back to what it showed before when the music colour is released.
 */
#define LOG_TAG "ef60_musicled"

#include "musicled.h"
#include "musicled_dsp.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <log/log.h>

#define PARAM_ON            "dynamic_led"
#define PARAM_MODE          "dynamic_led_mode"
#define PARAM_COLOUR        "dynamic_led_colour"
#define PARAM_BRIGHTNESS    "dynamic_led_brightness"
#define PARAM_SELFTEST      "dynamic_led_selftest"
/* shared with the dynamic vibration (the same media gain, the same Bluetooth offset) */
#define PARAM_GAIN          "dynamic_vibration_audio_gain"
#define PARAM_BT_DELAY      "dynamic_vibration_bt_delay"

#define NS_PER_MS       1000000LL
#define HOP_NS          (MUSICLED_HOP_MS * NS_PER_MS)
/* The LED is set at most every second hop (50 times per second, 6 PWM registers each): the
 * colour of the two hops is their brighter one, so a 10 ms onset is not lost. */
#define HOPS_PER_STEP   2
#define MAX_DELAY_MS    1000
#define BT_DELAY_MIN    0
#define BT_DELAY_MAX    500
#define BT_DELAY_DEFAULT 250
/* A gap this long between two buffers is a new start: forget the signal history. An output
 * that has not been written to for this long no longer owns the light, and the light is
 * released this long after the last colour when nothing follows (pause). */
#define GAP_NS          (250 * NS_PER_MS)
#define DARK_RELEASE_NS (1000 * NS_PER_MS)
#define QUEUE_LEN       128
#define SOCKET_PATH     "/dev/socket/ef60_musicled"

struct item {
    int64_t due;
    bool release;
    struct musicled_rgb rgb;
};

static struct musicled {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t thread;
    bool thread_ok;

    /* settings */
    bool on;                   /* the feature is on and media is playing (framework side) */
    int mode;
    uint32_t colour;
    int brightness;
    bool busy;
    float gain;
    bool gain_set;
    int bt_delay_ms;
    bool selftest;             /* a self test is feeding the conversion */

    bool dsp_ok;
    struct musicled_dsp dsp;
    bool active;               /* the last buffer of the owner was converted */
    int owner;                 /* output the conversion follows */
    int64_t last_write;
    int64_t next_due;
    uint32_t delay_ms;
    struct musicled_rgb step;  /* brighter colour of the hops of the step being filled */
    unsigned int step_fill;

    struct item queue[QUEUE_LEN];
    unsigned int head, count;

    /* worker thread */
    int sock;
    bool shown;                /* the lights HAL holds a music colour */
    struct musicled_rgb sent;
    int64_t sent_at;
    int64_t dark_since;        /* when the shown colour became dark */

    /* for dumpsys */
    uint64_t hops, steps_lit, packets, errors, dropped, ignored;
    int last_errno;
} m = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER,
    .sock = -1,
    .colour = 0xffffff,
    .brightness = 255,
    .bt_delay_ms = BT_DELAY_DEFAULT,
};

static int64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* worker thread, m.lock NOT held. Never blocks: a full or missing socket drops the colour. */
static void send_packet(bool release, struct musicled_rgb rgb)
{
    struct sockaddr_un to = {.sun_family = AF_UNIX};
    const uint8_t pkt[8] = {'E', 'L', 1, release ? 0 : 1, rgb.r, rgb.g, rgb.b, 0};

    if (m.sock < 0) {
        m.sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (m.sock < 0) {
            m.errors++;
            m.last_errno = errno;
            return;
        }
    }
    strlcpy(to.sun_path, SOCKET_PATH, sizeof(to.sun_path));
    if (sendto(m.sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&to, sizeof(to)) != sizeof(pkt)) {
        if (m.errors++ == 0)
            ALOGW("send to the lights HAL: %s", strerror(errno));
        m.last_errno = errno;
        return;
    }
    m.packets++;
}

static void *worker(void *arg __unused)
{
    pthread_mutex_lock(&m.lock);
    for (;;) {
        struct item it;
        struct timespec ts;
        int64_t now, until;

        if (m.count == 0) {
            if (!m.shown) {
                pthread_cond_wait(&m.cond, &m.lock);
                continue;
            }
            /* a colour is shown and nothing follows: the stream was paused (an output that is
             * paused is not written to any more, its standby comes seconds later) */
            until = m.sent_at + GAP_NS;
            if (now_ns() < until) {
                ts.tv_sec = until / 1000000000LL;
                ts.tv_nsec = until % 1000000000LL;
                pthread_cond_timedwait(&m.cond, &m.lock, &ts);
                continue;
            }
            m.shown = false;
            pthread_mutex_unlock(&m.lock);
            send_packet(true, (struct musicled_rgb){0, 0, 0});
            pthread_mutex_lock(&m.lock);
            continue;
        }
        it = m.queue[m.head];
        now = now_ns();
        if (it.due > now) {
            ts.tv_sec = it.due / 1000000000LL;
            ts.tv_nsec = it.due % 1000000000LL;
            pthread_cond_timedwait(&m.cond, &m.lock, &ts);
            continue;
        }
        m.head = (m.head + 1) % QUEUE_LEN;
        m.count--;

        if (it.release) {
            const bool was = m.shown;

            m.shown = false;
            pthread_mutex_unlock(&m.lock);
            if (was)
                send_packet(true, (struct musicled_rgb){0, 0, 0});
            pthread_mutex_lock(&m.lock);
            continue;
        }
        /* Dark for DARK_RELEASE_NS (a silent passage, or a player that keeps writing silence):
         * the light is given back, so that what the lights HAL showed before (a charging
         * light) is not hidden by nothing. The next colour takes it again. */
        if (!(it.rgb.r | it.rgb.g | it.rgb.b)) {
            if (!m.shown)
                continue;
            if (!(m.sent.r | m.sent.g | m.sent.b) && now - m.dark_since >= DARK_RELEASE_NS) {
                m.shown = false;
                pthread_mutex_unlock(&m.lock);
                send_packet(true, (struct musicled_rgb){0, 0, 0});
                pthread_mutex_lock(&m.lock);
                continue;
            }
            if (m.sent.r | m.sent.g | m.sent.b)
                m.dark_since = now;
        }
        /* the same colour again is only a keep-alive for the lights HAL (it releases a colour
         * that is not confirmed for 500 ms): every 100 ms */
        if (m.shown && it.rgb.r == m.sent.r && it.rgb.g == m.sent.g && it.rgb.b == m.sent.b &&
            now - m.sent_at < 100 * NS_PER_MS)
            continue;
        m.shown = true;
        m.sent = it.rgb;
        m.sent_at = now;
        pthread_mutex_unlock(&m.lock);
        send_packet(false, it.rgb);
        pthread_mutex_lock(&m.lock);
    }
    return NULL;
}

/* m.lock held */
static bool worker_start(void)
{
    pthread_condattr_t attr;

    if (m.thread_ok)
        return true;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&m.cond, &attr);
    pthread_condattr_destroy(&attr);
    if (pthread_create(&m.thread, NULL, worker, NULL) != 0)
        return false;
    pthread_setname_np(m.thread, "musicled");
    m.thread_ok = true;
    return true;
}

/* m.lock held */
static void enqueue(int64_t due, bool release, struct musicled_rgb rgb)
{
    if (m.count == QUEUE_LEN) {
        m.dropped++;
        return;
    }
    m.queue[(m.head + m.count) % QUEUE_LEN] = (struct item){due, release, rgb};
    m.count++;
}

/* m.lock held: the owner stopped or the light may not follow the music any more */
static void deactivate(void)
{
    if (!m.active)
        return;
    m.active = false;
    m.count = 0;
    enqueue(now_ns(), true, (struct musicled_rgb){0, 0, 0});
    pthread_cond_signal(&m.cond);
}

/* m.lock held */
static bool allowed(void)
{
    return (m.on || m.selftest) && !m.busy;
}

/* m.lock held */
static void convert(int source, unsigned int rate, unsigned int channels, const int16_t *pcm,
                    size_t frames, bool usable, uint32_t delay_ms)
{
    struct musicled_rgb hops[MUSICLED_MAX_HOPS];
    int16_t stereo[2 * 512];
    int64_t now = now_ns(), delay_ns;
    int delay;

    /* The Bluetooth output wins while it is being written to (media is routed there; what the
     * speaker plays at the same time is a notification or an alarm). */
    if (source != m.owner && m.active && now - m.last_write <= GAP_NS && source < m.owner) {
        m.ignored++;
        return;
    }
    if (!usable || !allowed() || !worker_start()) {
        if (source == m.owner)
            deactivate();
        return;
    }
    if (source != m.owner || !m.dsp_ok || m.dsp.rate != rate) {
        deactivate();
        musicled_dsp_init(&m.dsp, rate);
        m.dsp_ok = true;
        m.owner = source;
    }

    /* Bluetooth: the offset of the dynamic vibration setting (the same latency is being
     * compensated) */
    delay = source == MUSICLED_SRC_BLUETOOTH ? m.bt_delay_ms : (int)delay_ms;
    if (delay < 0)
        delay = 0;
    if (delay > MAX_DELAY_MS)
        delay = MAX_DELAY_MS;
    m.delay_ms = (uint32_t)delay;
    delay_ns = delay * NS_PER_MS;

    if (!m.active || now - m.last_write > GAP_NS) {
        musicled_dsp_reset(&m.dsp);
        m.next_due = now + delay_ns;
        m.step_fill = 0;
        m.active = true;
    }
    m.last_write = now;
    musicled_dsp_set_media_gain(&m.dsp, m.gain_set ? m.gain : 1.0f);
    musicled_dsp_set_look(&m.dsp, m.mode, m.colour, m.brightness);

    /* The timeline follows the writes and the reported delay; small differences are left alone
     * (jitter of the writes), larger ones are followed. */
    if (m.next_due < now + delay_ns - 4 * HOP_NS || m.next_due > now + delay_ns + 12 * HOP_NS)
        m.next_due = now + delay_ns;

    while (frames > 0) {
        size_t chunk = frames > 512 ? 512 : frames;
        const int16_t *in = pcm;
        size_t n, i;

        if (channels == 1) {
            for (i = 0; i < chunk; i++)
                stereo[2 * i] = stereo[2 * i + 1] = pcm[i];
            in = stereo;
        }
        n = musicled_dsp_process(&m.dsp, in, chunk, hops, MUSICLED_MAX_HOPS);
        for (i = 0; i < n; i++) {
            if (m.step_fill == 0 || hops[i].r > m.step.r)
                m.step.r = hops[i].r;
            if (m.step_fill == 0 || hops[i].g > m.step.g)
                m.step.g = hops[i].g;
            if (m.step_fill == 0 || hops[i].b > m.step.b)
                m.step.b = hops[i].b;
            m.hops++;
            if (++m.step_fill == HOPS_PER_STEP) {
                enqueue(m.next_due, false, m.step);
                if (m.step.r || m.step.g || m.step.b)
                    m.steps_lit++;
                m.next_due += HOPS_PER_STEP * HOP_NS;
                m.step_fill = 0;
            }
        }
        pcm += channels * chunk;
        frames -= chunk;
    }
    pthread_cond_signal(&m.cond);
}

void musicled_write(int source, unsigned int rate, unsigned int channels, const int16_t *pcm,
                    size_t frames, bool usable, uint32_t delay_ms)
{
    if (source < 0 || source >= MUSICLED_SRC_COUNT || (channels != 1 && channels != 2) || !rate)
        return;
    pthread_mutex_lock(&m.lock);
    /* off: nothing but this test (no clock read, no conversion) */
    if (!m.on && !m.active) {
        pthread_mutex_unlock(&m.lock);
        return;
    }
    if (!m.selftest)
        convert(source, rate, channels, pcm, frames, usable, delay_ms);
    pthread_mutex_unlock(&m.lock);
}

void musicled_stop(int source)
{
    pthread_mutex_lock(&m.lock);
    if (source == m.owner && !m.selftest)
        deactivate();
    pthread_mutex_unlock(&m.lock);
}

void musicled_set_busy(bool busy)
{
    pthread_mutex_lock(&m.lock);
    m.busy = busy;
    if (busy)
        deactivate();
    pthread_mutex_unlock(&m.lock);
}

/*
 * Self test (debuggable builds): 3 s of a generated signal - 120 bpm kick drum, a snare on
 * every second beat, hi-hats between - goes through the conversion, the queue and the socket in
 * real time, as if an output had written it. Nothing is played and the vibrator is not involved;
 * the LED lights as it would with music.
 */
static void *selftest(void *arg __unused)
{
    enum { RATE = 48000, CHUNK = 1440, SECONDS = 3 };
    int16_t *pcm = calloc(RATE * SECONDS * 2, sizeof(int16_t));
    struct timespec ts;
    int64_t t0;
    size_t i, k;
    int beat;

    if (pcm) {
        for (beat = 0; beat < SECONDS * 2; beat++) {
            const size_t at = (size_t)beat * RATE / 2;

            for (k = 0; k < RATE / 4 && at + k < RATE * SECONDS; k++) {
                const double t = (double)k / RATE;
                double v = 0.5 * exp(-t / 0.060) * sin(2.0 * M_PI * 60.0 * t);

                if (beat & 1)
                    v += 0.3 * exp(-t / 0.040) * sin(2.0 * M_PI * 900.0 * t);
                pcm[2 * (at + k)] = pcm[2 * (at + k) + 1] = (int16_t)(v * 32767.0);
            }
            for (k = 0; k < RATE / 10; k++) {
                const double t = (double)k / RATE;
                const size_t j = at + RATE / 4 + k;

                if (j < RATE * SECONDS)
                    pcm[2 * j] = pcm[2 * j + 1] =
                        (int16_t)(0.15 * exp(-t / 0.015) * sin(2.0 * M_PI * 9000.0 * t) * 32767.0);
            }
        }
        t0 = now_ns();
        for (i = 0; i + CHUNK <= RATE * SECONDS; i += CHUNK) {
            const int64_t due = t0 + (int64_t)i * 1000000000LL / RATE;

            ts.tv_sec = due / 1000000000LL;
            ts.tv_nsec = due % 1000000000LL;
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
            pthread_mutex_lock(&m.lock);
            convert(MUSICLED_SRC_PRIMARY, RATE, 2, pcm + 2 * i, CHUNK, true, 30);
            pthread_mutex_unlock(&m.lock);
        }
        free(pcm);
    }
    pthread_mutex_lock(&m.lock);
    m.selftest = false;
    deactivate();
    pthread_mutex_unlock(&m.lock);
    ALOGI("self test done");
    return NULL;
}

void musicled_set_parameters(struct str_parms *parms)
{
    int v;
    float f;

    pthread_mutex_lock(&m.lock);
    if (str_parms_get_int(parms, PARAM_ON, &v) >= 0) {
        if (m.on != (v != 0))
            ALOGI("on %d", v != 0);
        m.on = v != 0;
    }
    if (str_parms_get_int(parms, PARAM_MODE, &v) >= 0)
        m.mode = v == MUSICLED_MODE_ONE_COLOUR ? MUSICLED_MODE_ONE_COLOUR : MUSICLED_MODE_RGB;
    if (str_parms_get_int(parms, PARAM_COLOUR, &v) >= 0)
        m.colour = (uint32_t)v & 0xffffff;
    if (str_parms_get_int(parms, PARAM_BRIGHTNESS, &v) >= 0)
        m.brightness = v < 1 ? 1 : v > 255 ? 255 : v;
    if (str_parms_get_float(parms, PARAM_GAIN, &f) >= 0) {
        m.gain = f;
        m.gain_set = true;
    }
    if (str_parms_get_int(parms, PARAM_BT_DELAY, &v) >= 0)
        m.bt_delay_ms = v < BT_DELAY_MIN ? BT_DELAY_MIN : v > BT_DELAY_MAX ? BT_DELAY_MAX : v;
    if (str_parms_get_int(parms, PARAM_SELFTEST, &v) >= 0 && v == 1 && !m.selftest &&
        property_get_bool("ro.debuggable", false) && worker_start()) {
        pthread_t t;

        deactivate();
        m.selftest = true;
        if (pthread_create(&t, NULL, selftest, NULL) == 0)
            pthread_detach(t);
        else
            m.selftest = false;
    }
    if (!allowed())
        deactivate();
    pthread_mutex_unlock(&m.lock);
}

void musicled_get_parameters(struct str_parms *query, struct str_parms *reply)
{
    pthread_mutex_lock(&m.lock);
    if (str_parms_has_key(query, PARAM_ON))
        str_parms_add_int(reply, PARAM_ON, m.on);
    pthread_mutex_unlock(&m.lock);
}

void musicled_dump(int fd)
{
    pthread_mutex_lock(&m.lock);
    dprintf(fd, "  dynamic rgb illumination: on %d mode %d colour %06x brightness %d busy %d "
            "gain %.4f, %s (%s output, delay %u ms), shown %d (%u,%u,%u), hops %" PRIu64
            ", lit steps %" PRIu64 ", packets %" PRIu64 ", errors %" PRIu64 " (errno %d), dropped %"
            PRIu64 ", ignored %" PRIu64 "\n",
            m.on, m.mode, m.colour, m.brightness, m.busy, m.gain_set ? m.gain : 1.0f,
            m.active ? "active" : "idle",
            m.owner == MUSICLED_SRC_BLUETOOTH ? "bluetooth" : "primary", m.delay_ms,
            m.shown, m.sent.r, m.sent.g, m.sent.b, m.hops, m.steps_lit, m.packets, m.errors,
            m.last_errno, m.dropped, m.ignored);
    pthread_mutex_unlock(&m.lock);
}
