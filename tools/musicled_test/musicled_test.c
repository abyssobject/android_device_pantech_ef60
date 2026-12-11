/*
 * PC test of the dynamic RGB illumination conversion (audio/musicled_dsp.c): synthetic signals
 * as data, nothing is played. Build and run: tools/musicled_test/run.sh
 */
#include "musicled_dsp.h"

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
static struct musicled_rgb hops[MAXHOPS];
static size_t nhops;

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

static void sig_scale(double g)
{
    for (size_t i = 0; i < buf_frames * 2; i++)
        buf[i] = (int16_t)lrint(buf[i] * g);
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

/* a snare-like hit: 900 Hz, decaying with 40 ms */
static void add_snare(double at, double amp)
{
    for (size_t k = 0; k < RATE / 4; k++) {
        double t = (double)k / RATE;

        sig_add((size_t)(at * RATE) + k, amp * exp(-t / 0.040) * sin(2.0 * M_PI * 900.0 * t));
    }
}

/* a hi-hat: 9 kHz, decaying with 15 ms */
static void add_hat(double at, double amp)
{
    for (size_t k = 0; k < RATE / 10; k++) {
        double t = (double)k / RATE;

        sig_add((size_t)(at * RATE) + k, amp * exp(-t / 0.015) * sin(2.0 * M_PI * 9000.0 * t));
    }
}

static void run(struct musicled_dsp *d, size_t chunk)
{
    size_t done = 0;

    nhops = 0;
    while (done < buf_frames) {
        size_t n = buf_frames - done < chunk ? buf_frames - done : chunk;

        nhops += musicled_dsp_process(d, buf + 2 * done, n, hops + nhops, MAXHOPS - nhops);
        done += n;
    }
}

static int peak(int ch, double from, double to)
{
    int m = 0;

    for (size_t h = (size_t)(from * 100); h < (size_t)(to * 100) && h < nhops; h++) {
        int v = ch == 0 ? hops[h].r : ch == 1 ? hops[h].g : hops[h].b;

        if (v > m)
            m = v;
    }
    return m;
}

/* first hop at or after "from" where the channel is at least "level"; -1 if none before "to" */
static double first_at(int ch, int level, double from, double to)
{
    for (size_t h = (size_t)(from * 100); h < (size_t)(to * 100) && h < nhops; h++) {
        int v = ch == 0 ? hops[h].r : ch == 1 ? hops[h].g : hops[h].b;

        if (v >= level)
            return (double)h / 100.0;
    }
    return -1.0;
}

int main(void)
{
    struct musicled_dsp d;
    double t;
    int i;

    printf("1. silence is dark\n");
    musicled_dsp_init(&d, RATE);
    sig_new(2.0);
    run(&d, 1440);
    CHECK(nhops == 200, "hops %zu, expected 200", nhops);
    CHECK(peak(0, 0, 2) == 0 && peak(1, 0, 2) == 0 && peak(2, 0, 2) == 0, "light in silence");

    printf("2. 120 bpm kick: a red pulse with every beat, dark again before the next\n");
    musicled_dsp_init(&d, RATE);
    sig_new(4.0);
    for (i = 0; i < 8; i++)
        add_kick(0.5 * i, 0.5);
    run(&d, 1440);
    for (i = 1; i < 8; i++) {
        t = first_at(0, 120, 0.5 * i, 0.5 * i + 0.2);
        CHECK(t >= 0 && t - 0.5 * i <= 0.03, "beat %d: red >= 120 at %.2f s (beat at %.2f)", i, t, 0.5 * i);
        CHECK(peak(0, 0.5 * i + 0.40, 0.5 * i + 0.49) <= 20, "beat %d: red %d just before the next beat", i,
              peak(0, 0.5 * i + 0.40, 0.5 * i + 0.49));
    }
    /* from the second beat on: the very first sample out of digital silence is a click in every
     * band and the bass has no level yet to mask it with (one dim hop) */
    CHECK(peak(1, 0.1, 4) <= 10 && peak(2, 0.1, 4) <= 10, "kick lights green %d / blue %d", peak(1, 0.1, 4), peak(2, 0.1, 4));
    printf("   first hop out of silence: green %d\n", peak(1, 0, 0.1));
    printf("   red peak %d, between beats %d\n", peak(0, 1, 4), peak(0, 1.40, 1.49));

    printf("3. snare: green, hi-hat: blue\n");
    musicled_dsp_init(&d, RATE);
    sig_new(4.0);
    for (i = 0; i < 4; i++) {
        add_snare(0.5 + i, 0.4);
        add_hat(1.0 + i, 0.15);
    }
    run(&d, 1440);
    CHECK(peak(1, 1.5, 1.6) >= 120, "snare: green %d", peak(1, 1.5, 1.6));
    CHECK(peak(0, 1.5, 1.6) <= 15 && peak(2, 1.5, 1.6) <= 15, "snare: red %d blue %d", peak(0, 1.5, 1.6), peak(2, 1.5, 1.6));
    CHECK(peak(2, 2.0, 2.1) >= 120, "hat: blue %d", peak(2, 2.0, 2.1));
    CHECK(peak(0, 2.0, 2.1) <= 15 && peak(1, 2.0, 2.1) <= 30, "hat: red %d green %d", peak(0, 2.0, 2.1), peak(1, 2.0, 2.1));

    printf("4. kick and hi-hat together: red and blue (purple)\n");
    musicled_dsp_init(&d, RATE);
    sig_new(3.0);
    for (i = 0; i < 6; i++) {
        add_kick(0.5 * i, 0.5);
        add_hat(0.5 * i, 0.15);
    }
    run(&d, 1440);
    CHECK(peak(0, 2.0, 2.1) >= 120 && peak(2, 2.0, 2.1) >= 120 && peak(1, 2.0, 2.1) <= 30,
          "r %d g %d b %d", peak(0, 2.0, 2.1), peak(1, 2.0, 2.1), peak(2, 2.0, 2.1));

    printf("5. the media volume does not change the light (gain 0.05 told to the conversion)\n");
    musicled_dsp_init(&d, RATE);
    sig_new(4.0);
    for (i = 0; i < 8; i++)
        add_kick(0.5 * i, 0.5);
    sig_scale(0.05);
    musicled_dsp_set_media_gain(&d, 0.05f);
    run(&d, 1440);
    CHECK(peak(0, 2.0, 2.1) >= 120, "red %d at volume 0.05", peak(0, 2.0, 2.1));

    printf("6. a held note: a little light, no pulse; dark when it ends\n");
    musicled_dsp_init(&d, RATE);
    sig_new(6.0);
    add_tone(1000.0, 0.3, 0.0, 5.0);
    run(&d, 1440);
    CHECK(peak(1, 3.0, 5.0) >= 1 && peak(1, 3.0, 5.0) <= 40, "held 1 kHz: green %d", peak(1, 3.0, 5.0));
    CHECK(peak(1, 5.3, 6.0) == 0 && peak(0, 5.3, 6.0) == 0 && peak(2, 5.3, 6.0) == 0, "light %d 0.3 s after the end",
          peak(1, 5.3, 6.0));

    printf("7. one colour (0xFF8000), brightness 128: colour kept, limit kept\n");
    musicled_dsp_init(&d, RATE);
    musicled_dsp_set_look(&d, MUSICLED_MODE_ONE_COLOUR, 0xFF8000, 128);
    sig_new(4.0);
    for (i = 0; i < 8; i++) {
        add_kick(0.5 * i, 0.5);
        add_hat(0.5 * i + 0.25, 0.15);
    }
    run(&d, 1440);
    CHECK(peak(2, 0, 4) == 0, "blue %d in an orange light", peak(2, 0, 4));
    CHECK(peak(0, 0, 4) <= 128 && peak(0, 0, 4) >= 100, "red peak %d, limit 128", peak(0, 0, 4));
    for (i = 0; i < (int)nhops; i++)
        if (hops[i].r >= 40)
            CHECK(abs(hops[i].g * 255 - hops[i].r * 128) <= 3 * 255, "hop %d: r %d g %d is not orange", i, hops[i].r, hops[i].g);
    CHECK(peak(0, 2.25, 2.30) >= 60, "hi-hat between the kicks: light %d", peak(0, 2.25, 2.30));

    printf("8. RGB brightness 60: nothing above 60\n");
    musicled_dsp_init(&d, RATE);
    musicled_dsp_set_look(&d, MUSICLED_MODE_RGB, 0, 60);
    run(&d, 1440);
    CHECK(peak(0, 0, 4) <= 60 && peak(2, 0, 4) <= 60 && peak(0, 0, 4) >= 45, "red %d blue %d", peak(0, 0, 4), peak(2, 0, 4));

    printf("9. the buffer size does not change the result\n");
    {
        static struct musicled_rgb ref[MAXHOPS];
        size_t nref;

        musicled_dsp_init(&d, RATE);
        run(&d, 1440);
        memcpy(ref, hops, sizeof(ref));
        nref = nhops;
        musicled_dsp_init(&d, RATE);
        run(&d, 333);
        CHECK(nhops == nref && !memcmp(ref, hops, nref * sizeof(ref[0])), "hops differ (%zu / %zu)", nhops, nref);
    }

    printf("10. loud and quiet: a quiet passage is dimmer, not dark\n");
    musicled_dsp_init(&d, RATE);
    sig_new(12.0);
    for (i = 0; i < 12; i++)
        add_kick(0.5 * i, 0.6);
    for (i = 12; i < 24; i++)
        add_kick(0.5 * i, 0.03);
    run(&d, 1440);
    {
        int loud = peak(0, 4.0, 5.9), quiet = peak(0, 10.0, 11.9);

        printf("   loud %d, quiet %d\n", loud, quiet);
        CHECK(quiet >= 8 && quiet < loud / 2, "loud %d quiet %d", loud, quiet);
    }

    printf("11. fast music (180 bpm): every beat is a separate pulse\n");
    musicled_dsp_init(&d, RATE);
    sig_new(4.0);
    for (i = 0; i < 12; i++)
        add_kick(i / 3.0, 0.5);
    run(&d, 1440);
    for (i = 3; i < 11; i++) {
        int top = peak(0, i / 3.0, i / 3.0 + 0.08), low = peak(0, i / 3.0 + 0.25, i / 3.0 + 0.32);

        CHECK(top >= 120 && low <= top / 4, "beat %d: pulse %d, before the next %d", i, top, low);
    }

    printf(failures ? "RESULT MUSICLED_TEST FAIL %d\n" : "RESULT MUSICLED_TEST OK\n", failures);
    return failures ? 1 : 0;
}
