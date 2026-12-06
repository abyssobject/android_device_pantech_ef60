/*
 * PC test of the dynamic vibration conversion (audio/dynvib_dsp.c): synthetic signals as data,
 * nothing is played. Build and run: tools/dynvib_test/run.sh
 */
#include "dynvib_dsp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RATE 48000
#define MAXHOPS 2000

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { failures++; printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static int16_t *buf;
static size_t buf_frames;

static void sig_new(double seconds)
{
    free(buf);
    buf_frames = (size_t)(seconds * RATE);
    buf = calloc(buf_frames * 2, sizeof(int16_t));
}

static void sig_add(size_t i, double v)
{
    double s;

    if (i >= buf_frames)
        return;
    s = buf[2 * i] + v * 32767.0;
    if (s > 32767.0) s = 32767.0;
    if (s < -32768.0) s = -32768.0;
    buf[2 * i] = buf[2 * i + 1] = (int16_t)lrint(s);
}

static void add_tone(double hz, double amp, double from, double to)
{
    for (size_t i = (size_t)(from * RATE); i < (size_t)(to * RATE); i++)
        sig_add(i, amp * sin(2.0 * M_PI * hz * (double)i / RATE));
}

/* a kick drum: 60 Hz, decaying with 60 ms */
static void add_kick(double at, double amp)
{
    for (size_t k = 0; k < RATE / 2; k++) {
        double t = (double)k / RATE;

        sig_add((size_t)(at * RATE) + k, amp * exp(-t / 0.060) * sin(2.0 * M_PI * 60.0 * t));
    }
}

static void add_noise_midband(double amp, unsigned int seed)
{
    /* white noise through a crude 300 Hz high pass: speech/treble-like content */
    double prev_x = 0.0, prev_y = 0.0;
    const double a = 1.0 / (1.0 + 2.0 * M_PI * 300.0 / RATE);

    srand(seed);
    for (size_t i = 0; i < buf_frames; i++) {
        double x = (double)rand() / RAND_MAX * 2.0 - 1.0;
        double y = a * (prev_y + x - prev_x);

        prev_x = x;
        prev_y = y;
        sig_add(i, amp * y);
    }
}

static void scale(double g)
{
    for (size_t i = 0; i < buf_frames * 2; i++)
        buf[i] = (int16_t)lrint(buf[i] * g);
}

static size_t run(int level, float gain, size_t chunk, uint8_t *hops)
{
    struct dynvib_dsp d;
    size_t n = 0;

    dynvib_dsp_init(&d, RATE);
    dynvib_dsp_set_level(&d, level);
    dynvib_dsp_set_media_gain(&d, gain);
    for (size_t off = 0; off < buf_frames; off += chunk) {
        size_t c = buf_frames - off < chunk ? buf_frames - off : chunk;

        n += dynvib_dsp_process(&d, buf + 2 * off, c, hops + n, MAXHOPS - n);
    }
    return n;
}

struct stats {
    size_t on, runs, first_on, last_on;
    unsigned int max, sum;
};

static struct stats stat(const uint8_t *h, size_t n)
{
    struct stats s = {0, 0, (size_t)-1, 0, 0, 0};

    for (size_t i = 0; i < n; i++) {
        if (!h[i])
            continue;
        s.on++;
        s.sum += h[i];
        if (h[i] > s.max) s.max = h[i];
        if (i == 0 || !h[i - 1]) s.runs++;
        if (s.first_on == (size_t)-1) s.first_on = i;
        s.last_on = i;
    }
    return s;
}

int main(void)
{
    static uint8_t h[MAXHOPS], h2[MAXHOPS];
    size_t n, n2;
    struct stats s, s2;

    printf("1. silence\n");
    sig_new(2.0);
    n = run(2, 1.0f, 1440, h);
    s = stat(h, n);
    CHECK(n == 200, "hops %zu", n);
    CHECK(s.on == 0, "on hops %zu", s.on);

    printf("2. treble only (1 kHz tone, 300 Hz+ noise): no vibration\n");
    sig_new(2.0);
    add_tone(1000.0, 0.5, 0.0, 2.0);
    add_noise_midband(0.3, 1);
    n = run(3, 1.0f, 1440, h);
    s = stat(h, n);
    CHECK(s.on == 0, "on hops %zu (max %u)", s.on, s.max);

    printf("3. kick drum at 120 bpm under a 1 kHz tone: one pulse per beat\n");
    sig_new(4.0);
    add_tone(1000.0, 0.25, 0.0, 4.0);
    for (int k = 0; k < 7; k++)
        add_kick(0.5 + 0.5 * k, 0.5);
    n = run(2, 1.0f, 1440, h);
    s = stat(h, n);
    printf("   pulses %zu, on hops %zu, first at %zu ms, strongest %u\n", s.runs, s.on,
           s.first_on * DYNVIB_HOP_MS, s.max);
    CHECK(s.runs == 7, "pulses %zu, expected 7", s.runs);
    CHECK(s.first_on * DYNVIB_HOP_MS >= 500 && s.first_on * DYNVIB_HOP_MS <= 530,
          "first pulse at %zu ms, kick at 500 ms", s.first_on * DYNVIB_HOP_MS);
    CHECK(s.on >= 7 * 4 && s.on <= 7 * 25, "pulse length: %zu hops for 7 kicks", s.on);
    for (int k = 0; k < 7; k++) {
        size_t at = (size_t)(500 + 500 * k) / DYNVIB_HOP_MS;

        CHECK(h[at + 1] || h[at + 2], "no vibration 10..20 ms after kick %d", k);
        CHECK(!h[at - 5], "vibration 50 ms before kick %d", k);
    }

    printf("4. the same at media gain 0.05 (told to the conversion): same pulses\n");
    scale(0.05);
    n2 = run(2, 0.05f, 1440, h2);
    s2 = stat(h2, n2);
    printf("   pulses %zu, on hops %zu, strongest %u\n", s2.runs, s2.on, s2.max);
    CHECK(s2.runs == 7, "pulses %zu, expected 7", s2.runs);
    CHECK(labs((long)s2.on - (long)s.on) <= 7, "on hops %zu vs %zu at full gain", s2.on, s.on);
    CHECK(abs((int)s2.max - (int)s.max) <= 12, "strongest %u vs %u", s2.max, s.max);

    printf("5. levels: 1 < 2 < 3 in strength for the same signal (ef60 voltage steps)\n");
    sig_new(3.0);
    add_tone(50.0, 0.3, 0.2, 3.0);
    {
        unsigned int top[4] = {0};

        for (int level = 1; level <= 3; level++) {
            n = run(level, 1.0f, 1440, h);
            s = stat(h, n);
            /* after the spin-up kick: the steady strength */
            top[level] = h[n - 1];
            printf("   level %d: on %zu of %zu hops, steady strength %u\n", level, s.on, n, top[level]);
            CHECK(s.on >= 270, "held bass note: on only %zu hops", s.on);
            CHECK(s.runs == 1, "held bass note: %zu runs", s.runs);
        }
        /* ef60 level steps (kTop): clearly different, level 1 weak, level 3 full range */
        CHECK(top[1] < top[2] && top[2] < top[3], "steady strengths %u %u %u", top[1], top[2], top[3]);
        CHECK(top[2] - top[1] >= 40 && top[3] - top[2] >= 40, "steps too small %u %u %u", top[1], top[2], top[3]);
        CHECK(top[1] >= 56 && top[1] <= 80, "level 1 strength %u", top[1]);
        CHECK(top[3] == 255, "steady strength %u", top[3]);
    }

    printf("6. quiet bass (0.02 full scale): only level 3 reacts\n");
    sig_new(2.0);
    add_tone(50.0, 0.02, 0.2, 2.0);
    for (int level = 1; level <= 3; level++) {
        n = run(level, 1.0f, 1440, h);
        s = stat(h, n);
        printf("   level %d: on %zu hops\n", level, s.on);
        if (level < 3)
            CHECK(s.on == 0, "level %d reacts to quiet bass (%zu hops)", level, s.on);
        else
            CHECK(s.on > 100, "level 3 does not react to quiet bass (%zu hops)", s.on);
    }

    printf("7. the bass stops: vibration off within 100 ms\n");
    sig_new(2.0);
    add_tone(50.0, 0.3, 0.0, 1.0);
    n = run(2, 1.0f, 1440, h);
    s = stat(h, n);
    printf("   last on hop ends at %zu ms (bass ends at 1000 ms)\n", (s.last_on + 1) * DYNVIB_HOP_MS);
    CHECK((s.last_on + 1) * DYNVIB_HOP_MS <= 1100, "still on at %zu ms", (s.last_on + 1) * DYNVIB_HOP_MS);

    printf("8. buffer size does not matter (1440 frames vs 7 vs 1)\n");
    sig_new(3.0);
    for (int k = 0; k < 5; k++)
        add_kick(0.3 + 0.5 * k, 0.4);
    add_tone(80.0, 0.1, 1.0, 2.0);
    n = run(2, 1.0f, 1440, h);
    n2 = run(2, 1.0f, 7, h2);
    CHECK(n == n2 && !memcmp(h, h2, n), "1440 vs 7 frames differ");
    n2 = run(2, 1.0f, 1, h2);
    CHECK(n == n2 && !memcmp(h, h2, n), "1440 vs 1 frame differ");

    printf("9. loud wide-band music-like mix: strength follows the bass, not the level\n");
    sig_new(4.0);
    add_noise_midband(0.25, 7);
    add_tone(440.0, 0.2, 0.0, 4.0);
    for (int k = 0; k < 8; k++)
        add_kick(0.25 + 0.5 * k, k % 2 ? 0.15 : 0.6); /* strong and weak beats */
    n = run(2, 1.0f, 1440, h);
    s = stat(h, n);
    {
        unsigned int strong = 0, weak = 0;

        for (int k = 0; k < 8; k++) {
            size_t at = (size_t)(250 + 500 * k) / DYNVIB_HOP_MS;
            unsigned int m = 0;

            /* after the two spin-up hops */
            for (size_t i = at + 3; i < at + 12; i++)
                if (h[i] > m) m = h[i];
            if (k % 2) weak += m; else strong += m;
        }
        printf("   pulses %zu, strong beats %u, weak beats %u (average strength)\n", s.runs,
               strong / 4, weak / 4);
        CHECK(s.runs >= 4 && s.runs <= 8, "pulses %zu", s.runs);
        CHECK(strong > weak, "strong beats %u not above weak beats %u", strong / 4, weak / 4);
    }

    printf("RESULT DYNVIB_TEST %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
    return failures != 0;
}
