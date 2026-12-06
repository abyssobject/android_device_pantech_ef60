/* Dynamic vibration for the ef60: audio -> vibration strength. See dynvib_dsp.h. */
#include "dynvib_dsp.h"

#include <math.h>
#include <string.h>

/* Band taken from the audio: the Xperia tuning has a 2nd order high pass at about 20 Hz and a
 * 2nd order low pass at about 100 Hz (its low pass coefficients are those of a Butterworth
 * section at 100 Hz / 48 kHz). Here the low pass is used twice: with one section a loud
 * 1 kHz tone or speech-band noise still passed the level 3 threshold (tools/dynvib_test,
 * case 2). */
#define BAND_LO_HZ      20.0f
#define BAND_HI_HZ      100.0f

/* Below this band envelope (full scale = 1, after the media gain is taken out) there is no
 * vibration: 42 LSB of 16 bit, the silence threshold of the Xperia tuning. */
#define SILENCE_LEVEL   (42.0f / 32768.0f)

/* Envelope followers. The fast one is the strength; the slow one is "how loud the bass has been
 * lately" and the fast one is measured against it, so that quiet and loud recordings both use
 * the range of the motor and a beat stands out against a held note. */
#define FAST_ATTACK_MS  3.0f
#define FAST_RELEASE_MS 40.0f
#define REF_ATTACK_MS   150.0f
#define REF_RELEASE_MS  3000.0f

/* The media gain is taken out of the samples, but not without limit: at a very low volume the
 * 16 bit samples have little left and the rest is rounding noise. */
#define MAX_INV_GAIN    60.0f

/* Motor: on above ON_AT (of the normalised envelope), off below OFF_AT. */
#define ON_AT           0.30f
#define OFF_AT          0.18f
/* An eccentric mass motor needs a moment to spin up: the first hops after switching on are
 * driven with at least KICK (of full strength), whatever the level. */
#define KICK_HOPS       2
#define KICK            0.85f
/* ... but for a weak level not more than this above its highest strength (0.25 + 0.30 = 0.55, 2.3 V,
 * still well above the voltage the motor starts to turn at). */
#define KICK_ABOVE_TOP  0.30f
/* Lowest strength used while on: below about 1.6 V the motor may not turn. */
#define MIN_STRENGTH    0.22f

/* Per level 1..3: envelope floor, from the Xperia A2H files (cs40l25a_a2h1/2/3): 0.100 for levels
 * 1 and 2, 0.0325 for level 3 - a lower floor reacts to quieter bass. */
static const float kFloor[DYNVIB_MAX_LEVEL] = {0.100f, 0.100f, 0.0325f};

/* Per level 1..3: the highest strength. ef60 only, NOT an Xperia value: the Xperia levels select
 * three tunings that differ in the carrier frequency of its linear resonant actuator (180 Hz for
 * level 1, 232.5 Hz for levels 2 and 3, so level 1 is felt weaker); an eccentric mass motor has no
 * carrier, so the steps are made with the drive voltage: V = 1.2 V + 2.0 V * strength (pm8xxx),
 * the shake grows about with V squared. Level 1 is kept at the weakest strength the motor still
 * turns with (about 1.7 V, 30 % of the full shake), level 2 about 60 %, level 3 is the full range.
 * Adjust here if a step feels wrong. */
static const float kTop[DYNVIB_MAX_LEVEL] = {0.25f, 0.60f, 1.00f};

static float coef_ms(float ms, unsigned int rate)
{
    return 1.0f - expf(-1.0f / (ms * 0.001f * (float)rate));
}

/* Butterworth sections (RBJ cookbook, Q = 1/sqrt(2)) */
static void biquad_set(struct dynvib_biquad *q, int highpass, float hz, unsigned int rate)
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

static inline float biquad_run(struct dynvib_biquad *q, float x)
{
    const float y = q->b0 * x + q->b1 * q->x1 + q->b2 * q->x2 - q->a1 * q->y1 - q->a2 * q->y2;

    q->x2 = q->x1;
    q->x1 = x;
    q->y2 = q->y1;
    q->y1 = y;
    return y;
}

void dynvib_dsp_reset(struct dynvib_dsp *d)
{
    d->hp.x1 = d->hp.x2 = d->hp.y1 = d->hp.y2 = 0.0f;
    d->lp.x1 = d->lp.x2 = d->lp.y1 = d->lp.y2 = 0.0f;
    d->lp2.x1 = d->lp2.x2 = d->lp2.y1 = d->lp2.y2 = 0.0f;
    d->fast = d->ref = 0.0f;
    d->hop_peak = 0.0f;
    d->hop_fill = 0;
    d->on = 0;
    d->on_hops = 0;
}

void dynvib_dsp_init(struct dynvib_dsp *d, unsigned int rate)
{
    memset(d, 0, sizeof(*d));
    d->rate = rate;
    d->hop_frames = rate * DYNVIB_HOP_MS / 1000;
    d->level = 2;
    d->inv_gain = 1.0f;
    biquad_set(&d->hp, 1, BAND_LO_HZ, rate);
    biquad_set(&d->lp, 0, BAND_HI_HZ, rate);
    biquad_set(&d->lp2, 0, BAND_HI_HZ, rate);
    d->fast_atk = coef_ms(FAST_ATTACK_MS, rate);
    d->fast_rel = coef_ms(FAST_RELEASE_MS, rate);
    d->ref_atk = coef_ms(REF_ATTACK_MS, rate);
    d->ref_rel = coef_ms(REF_RELEASE_MS, rate);
    dynvib_dsp_reset(d);
}

void dynvib_dsp_set_level(struct dynvib_dsp *d, int level)
{
    if (level < 1)
        level = 1;
    if (level > DYNVIB_MAX_LEVEL)
        level = DYNVIB_MAX_LEVEL;
    d->level = level;
}

void dynvib_dsp_set_media_gain(struct dynvib_dsp *d, float gain)
{
    float inv = 1.0f;

    if (gain > 0.0f && gain < 1.0f) {
        inv = 1.0f / gain;
        if (inv > MAX_INV_GAIN)
            inv = MAX_INV_GAIN;
    }
    d->inv_gain = inv;
}

static uint8_t hop_strength(struct dynvib_dsp *d, float peak)
{
    const float top = kTop[d->level - 1];
    /* the spin-up kick follows the level: a full 0.85 at the start of every beat would make the
     * weak level as strong as the others for 20 ms each time */
    const float kick = (top + KICK_ABOVE_TOP) < KICK ? (top + KICK_ABOVE_TOP) : KICK;
    float t, s;
    int v;

    if (!d->on) {
        if (peak < ON_AT)
            return 0;
        d->on = 1;
        d->on_hops = 0;
    } else if (peak < OFF_AT) {
        d->on = 0;
        return 0;
    }

    t = (peak - OFF_AT) / (1.0f - OFF_AT);
    if (t > 1.0f)
        t = 1.0f;
    s = MIN_STRENGTH + (top - MIN_STRENGTH) * t;
    if (d->on_hops < KICK_HOPS && s < kick)
        s = kick;
    d->on_hops++;
    v = (int)(s * 255.0f + 0.5f);
    if (v < 1)
        v = 1;
    if (v > 255)
        v = 255;
    return (uint8_t)v;
}

size_t dynvib_dsp_process(struct dynvib_dsp *d, const int16_t *stereo, size_t frames,
                          uint8_t *hops, size_t max_hops)
{
    const float floor_level = kFloor[d->level - 1];
    const float scale = d->inv_gain / 65536.0f; /* (L + R) / 2 / 32768 */
    size_t n = 0, i;

    for (i = 0; i < frames; i++) {
        const float x = (float)((int32_t)stereo[2 * i] + (int32_t)stereo[2 * i + 1]) * scale;
        float y = biquad_run(&d->lp2, biquad_run(&d->lp, biquad_run(&d->hp, x)));
        float norm;

        if (y < 0.0f)
            y = -y;
        d->fast += (y - d->fast) * (y > d->fast ? d->fast_atk : d->fast_rel);
        d->ref += (d->fast - d->ref) * (d->fast > d->ref ? d->ref_atk : d->ref_rel);

        if (d->fast < SILENCE_LEVEL)
            norm = 0.0f;
        else
            norm = d->fast / (d->ref > floor_level ? d->ref : floor_level);
        if (norm > d->hop_peak)
            d->hop_peak = norm;

        if (++d->hop_fill == d->hop_frames) {
            if (n < max_hops)
                hops[n++] = hop_strength(d, d->hop_peak);
            d->hop_peak = 0.0f;
            d->hop_fill = 0;
        }
    }
    return n;
}
