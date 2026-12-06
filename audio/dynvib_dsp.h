/*
 * Dynamic vibration for the ef60: audio -> vibration strength ("A2H").
 *
 * What it follows: the Xperia 5 V (67.2.A.3.91) sends the media PCM to a Cirrus CS40L25A haptic
 * amplifier, whose DSP firmware takes the 20..100 Hz band of L+R, follows its envelope (fast and
 * slow followers, an envelope floor, a silence gate), is told the media gain so that the strength
 * does not follow the volume, and has three tunings (levels 1..3). The firmware and its tuning
 * are not used here; this is a new implementation of that recipe for a motor that only has a
 * drive voltage (PM8941 vibrator output, eccentric mass motor): the output is a strength per
 * 10 ms, not a waveform.
 *
 * No Android dependency: also built and tested on the PC (tools/dynvib_test).
 */
#ifndef EF60_DYNVIB_DSP_H
#define EF60_DYNVIB_DSP_H

#include <stddef.h>
#include <stdint.h>

#define DYNVIB_HOP_MS      10
#define DYNVIB_MAX_LEVEL   3
#define DYNVIB_MAX_HOPS    64     /* per dynvib_dsp_process() call: 640 ms of audio */

struct dynvib_biquad {
    float b0, b1, b2, a1, a2;     /* y = b0 x + b1 x1 + b2 x2 - a1 y1 - a2 y2 */
    float x1, x2, y1, y2;
};

struct dynvib_dsp {
    unsigned int rate;
    unsigned int hop_frames;
    int level;                    /* 1..3 */
    float inv_gain;               /* 1 / media gain, limited */

    struct dynvib_biquad hp, lp, lp2;
    float fast, ref;              /* envelope followers */
    float fast_atk, fast_rel, ref_atk, ref_rel;
    float hop_peak;               /* highest normalised envelope of the hop being filled */
    unsigned int hop_fill;
    int on;                       /* motor on (hysteresis) */
    unsigned int on_hops;         /* hops since the motor was switched on */
};

void dynvib_dsp_init(struct dynvib_dsp *d, unsigned int rate);
/* Forget the signal history (after a pause in the stream). */
void dynvib_dsp_reset(struct dynvib_dsp *d);
/* level 1..3 (other values are limited to that range) */
void dynvib_dsp_set_level(struct dynvib_dsp *d, int level);
/* Linear gain the framework applied to the media samples (0..1]; 0 or less = unknown (1.0). */
void dynvib_dsp_set_media_gain(struct dynvib_dsp *d, float gain);
/*
 * Interleaved stereo 16-bit frames in, one strength per finished 10 ms hop out: 0 = motor off,
 * 1..255 = strength. Returns the number of hops written (at most max_hops; with max_hops >=
 * frames / hop_frames + 1 nothing is dropped).
 */
size_t dynvib_dsp_process(struct dynvib_dsp *d, const int16_t *stereo, size_t frames,
                          uint8_t *hops, size_t max_hops);

#endif
