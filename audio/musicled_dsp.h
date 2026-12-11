/*
 * Dynamic RGB illumination for the ef60: audio -> colour of the home key LED.
 *
 * The audio is the PCM the audio HAL is about to play (the same tap as the dynamic vibration,
 * audio/dynvib.c): no microphone, no capture. Three bands of L+R (bass, mid, treble) are
 * followed the way the dynamic vibration follows the bass: a fast envelope measured against a
 * slow one (the average of about the last second), so a beat stands out against a held note and
 * quiet and loud recordings both use the range. Per 10 ms the result is one colour:
 *
 *   RGB mode     red = bass, green = mid, blue = treble; a kick is red, a snare or a voice green,
 *                a hi-hat blue, and what sounds together mixes (yellow, purple, cyan, white)
 *   one colour   the chosen colour, its brightness follows the beat
 *
 * The brightness is a pulse: it jumps with an onset in any band and decays within about 0.1 s,
 * and it is scaled with how loud the music is. Silence is dark. No FFT: six biquad sections and
 * six one-pole followers per sample.
 *
 * No Android dependency: also built and tested on the PC (tools/musicled_test).
 */
#ifndef EF60_MUSICLED_DSP_H
#define EF60_MUSICLED_DSP_H

#include <stddef.h>
#include <stdint.h>

#define MUSICLED_HOP_MS     10
#define MUSICLED_MAX_HOPS   64      /* per musicled_dsp_process() call: 640 ms of audio */
#define MUSICLED_BANDS      3

enum musicled_mode {
    MUSICLED_MODE_RGB = 0,
    MUSICLED_MODE_ONE_COLOUR = 1,
};

struct musicled_rgb {
    uint8_t r, g, b;
};

struct musicled_biquad {
    float b0, b1, b2, a1, a2;
    float x1, x2, y1, y2;
};

struct musicled_band {
    struct musicled_biquad f1, f2;
    float fast, ref, top;
    float hop_peak;                 /* highest normalised envelope of the hop being filled */
    float hop_level;                /* highest fast envelope of the hop being filled */
};

struct musicled_dsp {
    unsigned int rate;
    unsigned int hop_frames;
    unsigned int hop_fill;
    float inv_gain;                 /* 1 / media gain, limited */
    int mode;
    float colour[3];                /* one colour mode: 0..1 each */
    float brightness;               /* 0..1 */

    struct musicled_band band[MUSICLED_BANDS];
    float fast_atk, fast_rel, ref_k, top_atk, top_rel;
    float pulse[MUSICLED_BANDS];    /* brightness pulse per band, decays hop by hop */
};

void musicled_dsp_init(struct musicled_dsp *d, unsigned int rate);
/* Forget the signal history (after a pause in the stream). */
void musicled_dsp_reset(struct musicled_dsp *d);
/* Linear gain the framework applied to the media samples (0..1]; 0 or less = unknown (1.0). */
void musicled_dsp_set_media_gain(struct musicled_dsp *d, float gain);
/* mode, colour 0xRRGGBB (one colour mode), brightness 1..255 (the highest LED value used) */
void musicled_dsp_set_look(struct musicled_dsp *d, int mode, uint32_t rgb, int brightness);
/*
 * Interleaved stereo 16-bit frames in, one colour per finished 10 ms hop out (0,0,0 = dark).
 * Returns the number of hops written (at most max_hops).
 */
size_t musicled_dsp_process(struct musicled_dsp *d, const int16_t *stereo, size_t frames,
                            struct musicled_rgb *hops, size_t max_hops);

#endif
