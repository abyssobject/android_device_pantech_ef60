/* Dynamic RGB illumination for the ef60: audio -> LED colour. See musicled_dsp.h. */
#include "musicled_dsp.h"

#include <math.h>
#include <string.h>

/* Bands (2nd order Butterworth sections): bass 30..150 Hz (kick, bass), mid 300..2000 Hz
 * (snare, voice, most instruments), treble above 5 kHz (hi-hat, cymbals). The gaps keep one
 * instrument from lighting two colours. */
#define BASS_LO_HZ      30.0f
#define BASS_HI_HZ      150.0f
#define MID_LO_HZ       300.0f
#define MID_HI_HZ       2000.0f
#define TREBLE_LO_HZ    5000.0f

/* Below this band envelope (full scale = 1, media gain taken out) a band is dark: 42 LSB of
 * 16 bit, the silence threshold the dynamic vibration uses. */
#define SILENCE_LEVEL   (42.0f / 32768.0f)

/* Envelope followers. The fast one is the level now (as in the dynamic vibration). The slow one
 * is the average of the fast one over about the last second: a beat is several times above it,
 * a held note is at it. (The dynamic vibration's slow follower rises in 150 ms: right for a
 * motor that should also run on a held bass note, but with it steady beats are only 1.5 to 2
 * times above the reference.) The third one remembers the highest level of the last seconds:
 * how loud the music is. */
#define FAST_ATTACK_MS  3.0f
#define FAST_RELEASE_MS 40.0f
#define REF_MS          1000.0f
#define TOP_ATTACK_MS   10.0f
#define TOP_RELEASE_MS  3000.0f
/* The slow envelope is not taken below this: something very quiet next to silence is not a
 * beat (dynamic vibration, levels 1 and 2: 0.100; lower here because mid and treble carry less
 * level than the bass). */
static const float kFloor[MUSICLED_BANDS] = {0.010f, 0.006f, 0.003f};

/* fast / slow: a held note settles at 1, an onset goes above. The pulse starts above ON_AT and
 * is full at FULL_AT. */
#define ON_AT           1.30f
#define FULL_AT         2.50f
/* Pulse decay per 10 ms hop: 0.80 is a time constant of 45 ms, dark again about 0.15 s after a
 * single hit - short enough to separate the beats of fast music. */
#define PULSE_DECAY     0.80f
/* A held note keeps this much light (of what its level allows), so that sustained music is not
 * dark between the beats, and the beat still stands out. */
#define SUSTAIN         0.12f
/* How loud the band is (slow envelope against this level) scales the brightness: quiet passages
 * are dimmer than loud ones. Not below LOUD_MIN, so that quiet music is still visible. */
static const float kLoudFull[MUSICLED_BANDS] = {0.15f, 0.08f, 0.03f};
#define LOUD_MIN        0.35f
/* A band this far below the loudest one (each against its own full level) stays dark: the click
 * of a kick drum reaches into the mid band, and LOUD_MIN would make that a visible green. */
#define MASK_BELOW      0.10f

#define MAX_INV_GAIN    60.0f

static float coef_ms(float ms, unsigned int rate)
{
    return 1.0f - expf(-1.0f / (ms * 0.001f * (float)rate));
}

/* Butterworth sections (RBJ cookbook, Q = 1/sqrt(2)) */
static void biquad_set(struct musicled_biquad *q, int highpass, float hz, unsigned int rate)
{
    const float w = 2.0f * (float)M_PI * hz / (float)rate;
    const float cs = cosf(w), alpha = sinf(w) / (2.0f * 0.70710678f);
    const float a0 = 1.0f + alpha;

    if (highpass) {
        q->b0 = (1.0f + cs) / 2.0f / a0;
        q->b1 = -(1.0f + cs) / a0;
        q->b2 = q->b0;
    } else {
        q->b0 = (1.0f - cs) / 2.0f / a0;
        q->b1 = (1.0f - cs) / a0;
        q->b2 = q->b0;
    }
    q->a1 = -2.0f * cs / a0;
    q->a2 = (1.0f - alpha) / a0;
}

static inline float biquad_run(struct musicled_biquad *q, float x)
{
    const float y = q->b0 * x + q->b1 * q->x1 + q->b2 * q->x2 - q->a1 * q->y1 - q->a2 * q->y2;

    q->x2 = q->x1;
    q->x1 = x;
    q->y2 = q->y1;
    q->y1 = y;
    return y;
}

void musicled_dsp_reset(struct musicled_dsp *d)
{
    int b;

    for (b = 0; b < MUSICLED_BANDS; b++) {
        struct musicled_band *n = &d->band[b];

        n->f1.x1 = n->f1.x2 = n->f1.y1 = n->f1.y2 = 0.0f;
        n->f2.x1 = n->f2.x2 = n->f2.y1 = n->f2.y2 = 0.0f;
        n->fast = n->ref = n->top = 0.0f;
        n->hop_peak = n->hop_level = 0.0f;
        d->pulse[b] = 0.0f;
    }
    d->hop_fill = 0;
}

void musicled_dsp_init(struct musicled_dsp *d, unsigned int rate)
{
    memset(d, 0, sizeof(*d));
    d->rate = rate;
    d->hop_frames = rate * MUSICLED_HOP_MS / 1000;
    d->inv_gain = 1.0f;
    d->mode = MUSICLED_MODE_RGB;
    d->colour[0] = d->colour[1] = d->colour[2] = 1.0f;
    d->brightness = 1.0f;
    biquad_set(&d->band[0].f1, 1, BASS_LO_HZ, rate);
    biquad_set(&d->band[0].f2, 0, BASS_HI_HZ, rate);
    biquad_set(&d->band[1].f1, 1, MID_LO_HZ, rate);
    biquad_set(&d->band[1].f2, 0, MID_HI_HZ, rate);
    /* treble: the high pass twice (the bass of loud music is 40 dB above the hi-hat) */
    biquad_set(&d->band[2].f1, 1, TREBLE_LO_HZ, rate);
    biquad_set(&d->band[2].f2, 1, TREBLE_LO_HZ, rate);
    d->fast_atk = coef_ms(FAST_ATTACK_MS, rate);
    d->fast_rel = coef_ms(FAST_RELEASE_MS, rate);
    d->ref_k = coef_ms(REF_MS, rate);
    d->top_atk = coef_ms(TOP_ATTACK_MS, rate);
    d->top_rel = coef_ms(TOP_RELEASE_MS, rate);
    musicled_dsp_reset(d);
}

void musicled_dsp_set_media_gain(struct musicled_dsp *d, float gain)
{
    float inv = 1.0f;

    if (gain > 0.0f && gain < 1.0f) {
        inv = 1.0f / gain;
        if (inv > MAX_INV_GAIN)
            inv = MAX_INV_GAIN;
    }
    d->inv_gain = inv;
}

void musicled_dsp_set_look(struct musicled_dsp *d, int mode, uint32_t rgb, int brightness)
{
    d->mode = mode == MUSICLED_MODE_ONE_COLOUR ? MUSICLED_MODE_ONE_COLOUR : MUSICLED_MODE_RGB;
    d->colour[0] = (float)((rgb >> 16) & 0xff) / 255.0f;
    d->colour[1] = (float)((rgb >> 8) & 0xff) / 255.0f;
    d->colour[2] = (float)(rgb & 0xff) / 255.0f;
    if (brightness < 1)
        brightness = 1;
    if (brightness > 255)
        brightness = 255;
    d->brightness = (float)brightness / 255.0f;
}

static uint8_t to_led(float v, float top)
{
    int i;

    if (v <= 0.0f)
        return 0;
    if (v > 1.0f)
        v = 1.0f;
    /* the eye is not linear: the square makes the decay of a pulse look even */
    i = (int)(v * v * top * 255.0f + 0.5f);
    return (uint8_t)(i > 255 ? 255 : i);
}

/* One hop is complete: the light of each band, then the colour. */
static struct musicled_rgb hop_colour(struct musicled_dsp *d)
{
    struct musicled_rgb out = {0, 0, 0};
    float light[MUSICLED_BANDS];
    float loudest = 0.0f;
    int b;

    for (b = 0; b < MUSICLED_BANDS; b++)
        if (d->band[b].top / kLoudFull[b] > loudest)
            loudest = d->band[b].top / kLoudFull[b];

    for (b = 0; b < MUSICLED_BANDS; b++) {
        struct musicled_band *n = &d->band[b];
        float hit = 0.0f, loud, v;

        if (n->hop_peak > ON_AT) {
            hit = (n->hop_peak - ON_AT) / (FULL_AT - ON_AT);
            if (hit > 1.0f)
                hit = 1.0f;
        }
        d->pulse[b] *= PULSE_DECAY;
        if (hit > d->pulse[b])
            d->pulse[b] = hit;

        v = d->pulse[b];
        /* a band that is sounding (not an onset) keeps a little light */
        if (n->hop_level >= SILENCE_LEVEL && v < SUSTAIN)
            v = SUSTAIN;
        if (n->hop_level < SILENCE_LEVEL && d->pulse[b] < 0.02f) {
            v = 0.0f;
            d->pulse[b] = 0.0f;
        }
        loud = n->top / kLoudFull[b];
        if (loud < MASK_BELOW * loudest)
            v = 0.0f;
        if (loud > 1.0f)
            loud = 1.0f;
        if (loud < LOUD_MIN)
            loud = LOUD_MIN;
        light[b] = v * loud;
        n->hop_peak = 0.0f;
        n->hop_level = 0.0f;
    }

    if (d->mode == MUSICLED_MODE_ONE_COLOUR) {
        float v = light[0];

        if (light[1] > v)
            v = light[1];
        if (light[2] > v)
            v = light[2];
        out.r = to_led(v, d->brightness * d->colour[0]);
        out.g = to_led(v, d->brightness * d->colour[1]);
        out.b = to_led(v, d->brightness * d->colour[2]);
    } else {
        out.r = to_led(light[0], d->brightness);
        out.g = to_led(light[1], d->brightness);
        out.b = to_led(light[2], d->brightness);
    }
    return out;
}

size_t musicled_dsp_process(struct musicled_dsp *d, const int16_t *stereo, size_t frames,
                            struct musicled_rgb *hops, size_t max_hops)
{
    const float scale = d->inv_gain / 65536.0f; /* (L + R) / 2 / 32768 */
    size_t n = 0, i;
    int b;

    for (i = 0; i < frames; i++) {
        const float x = (float)((int32_t)stereo[2 * i] + (int32_t)stereo[2 * i + 1]) * scale;

        for (b = 0; b < MUSICLED_BANDS; b++) {
            struct musicled_band *q = &d->band[b];
            float y = biquad_run(&q->f2, biquad_run(&q->f1, x));
            float norm;

            if (y < 0.0f)
                y = -y;
            q->fast += (y - q->fast) * (y > q->fast ? d->fast_atk : d->fast_rel);
            q->ref += (q->fast - q->ref) * d->ref_k;
            q->top += (q->fast - q->top) * (q->fast > q->top ? d->top_atk : d->top_rel);
            if (q->fast > q->hop_level)
                q->hop_level = q->fast;
            if (q->fast < SILENCE_LEVEL)
                norm = 0.0f;
            else
                norm = q->fast / (q->ref > kFloor[b] ? q->ref : kFloor[b]);
            if (norm > q->hop_peak)
                q->hop_peak = norm;
        }

        if (++d->hop_fill == d->hop_frames) {
            const struct musicled_rgb c = hop_colour(d);

            if (n < max_hops)
                hops[n++] = c;
            d->hop_fill = 0;
        }
    }
    return n;
}
