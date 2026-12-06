/*
 * Dynamic vibration for the ef60 (libef60dynvib): glue between the outputs of the audio HAL
 * service, the audio -> strength conversion (dynvib_dsp) and the PM8941 vibrator (force-feedback
 * input device).
 *
 * One instance per process, shared by the primary module (audio.primary.ef60: speaker, wired
 * headset) and the Bluetooth module (audio.bluetooth.ef60: A2DP / LE audio): there is one motor,
 * and only one output drives it at a time.
 */
#ifndef EF60_DYNVIB_H
#define EF60_DYNVIB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct str_parms;

enum dynvib_source {
    DYNVIB_SRC_PRIMARY = 0,
    DYNVIB_SRC_BLUETOOTH = 1,   /* wins over the primary output while it is written to */
    DYNVIB_SRC_COUNT
};

/* adev_set_parameters / adev_get_parameters of the primary module. Keys:
 *   dynamic_vibration=0|1               master switch (set)
 *   dynamic_vibration_level=0..3        0 = no media is playing / off (set, get)
 *   dynamic_vibration_audio_gain=<f>    linear gain the framework applies to media (set)
 *   dynamic_vibration_bt_delay=<ms>     0..500 (default 250), how long the vibration is delayed
 *                                       on Bluetooth outputs, as the Xperia setting (set, get)
 *   screen_state=on|off                 sent by the framework's AudioService (set)
 *   dynamic_vibration_path              1 if the vibrator can be driven and the switch is on (get)
 */
void dynvib_set_parameters(struct str_parms *parms);
void dynvib_get_parameters(struct str_parms *query, struct str_parms *reply);

/* A call or a ringtone is going on (audio mode other than normal): no vibration from audio. */
void dynvib_set_busy(bool busy);

/*
 * Called for every buffer written to an output (16-bit PCM, 1 or 2 channels).
 * usable:   this output plays on something dynamic vibration is meant for
 * delay_ms: how long from now until the start of this buffer is heard
 */
void dynvib_write(enum dynvib_source source, unsigned int rate, unsigned int channels,
                  const int16_t *pcm, size_t frames, bool usable, uint32_t delay_ms);
/* The output stopped (standby, closed). */
void dynvib_stop(enum dynvib_source source);

void dynvib_dump(int fd);

#ifdef __cplusplus
}
#endif

#endif
