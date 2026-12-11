/*
 * Dynamic RGB illumination for the ef60 (HAL side): the home key LED follows the music that is
 * being played. One instance in the audio HAL service (libef60dynvib), fed from the same places
 * as the dynamic vibration: dynvib_write(), dynvib_stop(), dynvib_set_busy() and the parameter
 * and dump functions of dynvib.c call the functions below first. The two features share that
 * tap and nothing else: each has its own switch, state and conversion.
 */
#ifndef EF60_MUSICLED_H
#define EF60_MUSICLED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct str_parms;

/* same values as enum dynvib_source */
enum {
    MUSICLED_SRC_PRIMARY = 0,
    MUSICLED_SRC_BLUETOOTH = 1,   /* wins over the primary output while it is written to */
    MUSICLED_SRC_COUNT
};

/* Keys (adev_set_parameters / adev_get_parameters of the primary module):
 *   dynamic_led=0|1                  the feature is on and media is playing (set, get)
 *   dynamic_led_mode=0|1             0 = RGB (colour from the music), 1 = one colour (set)
 *   dynamic_led_colour=<0xRRGGBB>    the colour of mode 1, as a decimal number (set)
 *   dynamic_led_brightness=1..255    highest LED value used (set)
 *   dynamic_led_selftest=1           debuggable builds: 3 s of a generated signal through the
 *                                    whole path, nothing is played (set)
 *   dynamic_vibration_audio_gain, dynamic_vibration_bt_delay: read here too
 */
void musicled_set_parameters(struct str_parms *parms);
void musicled_get_parameters(struct str_parms *query, struct str_parms *reply);
/* A call or a ringtone is going on (audio mode other than normal). */
void musicled_set_busy(bool busy);
/* Every buffer written to an output; arguments as dynvib_write(). */
void musicled_write(int source, unsigned int rate, unsigned int channels, const int16_t *pcm,
                    size_t frames, bool usable, uint32_t delay_ms);
/* The output stopped (standby, closed). */
void musicled_stop(int source);
void musicled_dump(int fd);

#ifdef __cplusplus
}
#endif

#endif
