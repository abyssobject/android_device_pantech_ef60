/*
 * Copyright (C) 2011 The Android Open Source Project
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Primary audio HAL for the Pantech ef60 running a mainline kernel.
 *
 * Playback: one stream (48 kHz / stereo / S16_LE) on ALSA card 0 "ef60",
 * PCM device 0 "MultiMedia1", routed to the speaker, the earpiece, the wired
 * headphones (headset / headphone / line out), speaker + headphones (WCD9320 /
 * q6 mixer controls) or a Bluetooth SCO headset (LPASS internal BT-SCO port,
 * PCM to the WCN3680). The capture microphone is the handset mic, the headset
 * mic (AUDIO_DEVICE_IN_WIRED_HEADSET) or the SCO headset
 * (AUDIO_DEVICE_IN_BLUETOOTH_SCO_HEADSET).
 * Capture: one stream on PCM device 1 "MultiMedia2" (a separate front end;
 * the ADSP rejects capture and playback on the same one). The kernel side is
 * fixed at 48 kHz / stereo / S16_LE with the handset microphone on both
 * channels; mono is produced here by taking the left channel. If the PCM
 * cannot be opened or read, the stream falls back to real-time silence.
 *
 * The mixer handle is shared by both streams and reference counted; each
 * stream only touches its own route controls.
 *
 * Lock order: adev->lock, then the stream lock (out->lock or in->lock).
 * The two stream locks are never held together.
 */

#define LOG_TAG "audio_hw_ef60"
//#define LOG_NDEBUG 0

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <log/log.h>

#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <system/audio.h>

#include <tinyalsa/asoundlib.h>

#include "dynvib.h"

#define PROP_CARD   "ro.vendor.ef60.audio.card"
#define PROP_DEVICE "ro.vendor.ef60.audio.device"
#define PROP_CAPTURE_DEVICE "ro.vendor.ef60.audio.capture_device"
#define PROP_VOICE_DEVICE "ro.vendor.ef60.audio.voice_device"

/* Voice call front end "CS-Voice" (kernel q6voice-dai): the DSP moves the
 * audio between the modem and the AFE ports; the PCM only has to be open and
 * prepared, no samples pass through it. Geometry within the kernel limits
 * (2048..4096 byte periods, 2..4 periods, 8 kHz mono S16_LE). */
#define VOICE_RATE          8000
#define VOICE_PERIOD_SIZE   1024
#define VOICE_PERIOD_COUNT  2

#define OUT_SAMPLE_RATE   48000
#define OUT_CHANNEL_MASK  AUDIO_CHANNEL_OUT_STEREO
#define OUT_CHANNELS      2
#define OUT_FORMAT        AUDIO_FORMAT_PCM_16_BIT
/* Same geometry as the tinyplay run that was verified on the device. */
#define OUT_PERIOD_SIZE   1440
#define OUT_PERIOD_COUNT  4

/* Capture geometry verified with tinycap (a 1024 frame period is refused). */
#define IN_SAMPLE_RATE    48000
#define IN_PCM_CHANNELS   2
#define IN_FORMAT         AUDIO_FORMAT_PCM_16_BIT
#define IN_PERIOD_SIZE    960
#define IN_PERIOD_COUNT   4

/* ------------------------------------------------------------------ */
/* Mixer routes                                                        */
/* ------------------------------------------------------------------ */

struct route_ctl {
    const char *name;
    const char *str;   /* enum value, or NULL to use val */
    int val;
};

static const struct route_ctl speaker_on[] = {
    { "SLIMBUS_0_RX Audio Mixer MultiMedia1", NULL, 1 },
    { "SLIM RX1 MUX", "AIF1_PB", 0 },
    { "RX7 MIX1 INP1", "RX1", 0 },
    { "RX7 Digital Volume", NULL, 84 },
    { "SPK DRV Volume", NULL, 8 },
};

static const struct route_ctl speaker_off[] = {
    { "RX7 MIX1 INP1", "ZERO", 0 },
    { "SLIM RX1 MUX", "ZERO", 0 },
    { "SLIMBUS_0_RX Audio Mixer MultiMedia1", NULL, 0 },
};

static const struct route_ctl earpiece_on[] = {
    { "SLIMBUS_0_RX Audio Mixer MultiMedia1", NULL, 1 },
    { "SLIM RX1 MUX", "AIF1_PB", 0 },
    { "RX1 MIX1 INP1", "RX1", 0 },
    { "CLASS_H_DSM MUX", "DSM_HPHL_RX1", 0 },
    { "DAC1 Switch", NULL, 1 },
    { "RX1 Digital Volume", NULL, 84 },
};

static const struct route_ctl earpiece_off[] = {
    { "RX1 MIX1 INP1", "ZERO", 0 },
    { "DAC1 Switch", NULL, 0 },
    { "SLIM RX1 MUX", "ZERO", 0 },
    { "SLIMBUS_0_RX Audio Mixer MultiMedia1", NULL, 0 },
};

/* Wired headphones / headset / line out (stock "headphones" path): RX1 -> HPHL,
 * RX2 -> HPHR. */
static const struct route_ctl headphones_on[] = {
    { "SLIMBUS_0_RX Audio Mixer MultiMedia1", NULL, 1 },
    { "SLIM RX1 MUX", "AIF1_PB", 0 },
    { "SLIM RX2 MUX", "AIF1_PB", 0 },
    { "RX1 MIX1 INP1", "RX1", 0 },
    { "RX2 MIX1 INP1", "RX2", 0 },
    { "CLASS_H_DSM MUX", "DSM_HPHL_RX1", 0 },
    { "HPHL DAC Switch", NULL, 1 },
    { "RX1 Digital Volume", NULL, 78 },
    { "RX2 Digital Volume", NULL, 78 },
    { "COMP1 Switch", NULL, 1 },
    { "HPHL Volume", NULL, 20 },
    { "HPHR Volume", NULL, 20 },
};

static const struct route_ctl headphones_off[] = {
    { "RX1 MIX1 INP1", "ZERO", 0 },
    { "RX2 MIX1 INP1", "ZERO", 0 },
    { "HPHL DAC Switch", NULL, 0 },
    { "COMP1 Switch", NULL, 0 },
    { "SLIM RX1 MUX", "ZERO", 0 },
    { "SLIM RX2 MUX", "ZERO", 0 },
    { "SLIMBUS_0_RX Audio Mixer MultiMedia1", NULL, 0 },
    { "RX1 Digital Volume", NULL, 84 },   /* value used by the earpiece route */
};

/* Speaker + headphones (e.g. ringtone with a headset plugged): the headphone
 * path plus the speaker's RX7 leg, which is also fed from slim RX1. */
static const struct route_ctl speaker_leg_on[] = {
    { "RX7 MIX1 INP1", "RX1", 0 },
    { "RX7 Digital Volume", NULL, 84 },
    { "SPK DRV Volume", NULL, 8 },
};

static const struct route_ctl speaker_leg_off[] = {
    { "RX7 MIX1 INP1", "ZERO", 0 },
};

/* Stereo speaker (Settings > Sound, off by default): the phone has one loudspeaker (WCD9320
 * class D, RX7) and the call receiver (EAR PA, RX1). Left goes to the receiver, right to the
 * loudspeaker: slim RX1 (PCM channel 0) -> RX1 -> EAR, slim RX2 (PCM channel 1) -> RX7 -> SPK.
 * Two slim channels as on the headphone route; the codec gains are those of the two single
 * routes (the receiver's is the one a call uses). What protects the receiver is done on the
 * samples, see stereo_spk_process(). */
static const struct route_ctl stereo_speaker_on[] = {
    { "SLIMBUS_0_RX Audio Mixer MultiMedia1", NULL, 1 },
    { "SLIM RX1 MUX", "AIF1_PB", 0 },
    { "SLIM RX2 MUX", "AIF1_PB", 0 },
    { "RX1 MIX1 INP1", "RX1", 0 },
    { "CLASS_H_DSM MUX", "DSM_HPHL_RX1", 0 },
    { "DAC1 Switch", NULL, 1 },
    { "RX1 Digital Volume", NULL, 84 },
    { "RX7 MIX1 INP1", "RX2", 0 },
    { "RX7 Digital Volume", NULL, 84 },
    { "SPK DRV Volume", NULL, 8 },
};

static const struct route_ctl stereo_speaker_off[] = {
    { "RX7 MIX1 INP1", "ZERO", 0 },
    { "RX1 MIX1 INP1", "ZERO", 0 },
    { "DAC1 Switch", NULL, 0 },
    { "SLIM RX1 MUX", "ZERO", 0 },
    { "SLIM RX2 MUX", "ZERO", 0 },
    { "SLIMBUS_0_RX Audio Mixer MultiMedia1", NULL, 0 },
};

/* Sound case (stock back cover with a piezo speaker; an amplifier behind the codec line outputs,
 * switched by the kernel with the lineout PAs). The two stock mixer paths, control by control:
 *   "piezo-speaker":     SLIM RX1 MUX = AIF1_PB, SLIM_0_RX Channels = One, RX5 MIX1 INP1 = RX1,
 *                        RDAC7 MUX = DEM5_INV, LINEOUT2 Volume = 20, LINEOUT4 Volume = 20
 *   "speaker-and-piezo": the same plus RX7 MIX1 INP1 = RX1 (the loudspeaker leg)
 * RX5 feeds LINEOUT2 and, inverted through RDAC7, LINEOUT4. "SLIM_0_RX Channels" does not exist
 * here: as on the speaker route the left/right mix is done on the samples. The values the off
 * tables put back are those of the stock file's initial section (RX5 MIX1 INP1 ZERO, LINEOUT
 * volumes 13; RX5 Digital Volume 84 is its initial value too) and, for RDAC7 MUX, which that
 * section does not list, the codec default. The loudspeaker leg uses this HAL's speaker
 * values. */
static const struct route_ctl piezo_speaker_on[] = {
    { "SLIMBUS_0_RX Audio Mixer MultiMedia1", NULL, 1 },
    { "SLIM RX1 MUX", "AIF1_PB", 0 },
    { "RX5 MIX1 INP1", "RX1", 0 },
    { "RDAC7 MUX", "DEM5_INV", 0 },
    { "RX5 Digital Volume", NULL, 84 },
    { "LINEOUT2 Volume", NULL, 20 },
    { "LINEOUT4 Volume", NULL, 20 },
};

static const struct route_ctl piezo_speaker_off[] = {
    { "RX5 MIX1 INP1", "ZERO", 0 },
    { "RDAC7 MUX", "DEM6", 0 },
    { "LINEOUT2 Volume", NULL, 13 },
    { "LINEOUT4 Volume", NULL, 13 },
    { "SLIM RX1 MUX", "ZERO", 0 },
    { "SLIMBUS_0_RX Audio Mixer MultiMedia1", NULL, 0 },
};

/* Handset (main) microphone: ADC3 -> DEC4 -> SLIM TX7/TX8 -> MultiMedia2. */
static const struct route_ctl mic_on[] = {
    { "MultiMedia2 Mixer SLIMBUS_0_TX", NULL, 1 },
    { "AIF1_CAP Mixer SLIM TX7", NULL, 1 },
    { "SLIM TX7 MUX", "DEC4", 0 },
    { "AIF1_CAP Mixer SLIM TX8", NULL, 1 },
    { "SLIM TX8 MUX", "DEC4", 0 },
    { "DEC4 MUX", "ADC3", 0 },
    { "ADC3 Volume", NULL, 19 },
    { "DEC4 Volume", NULL, 83 },
};

static const struct route_ctl mic_off[] = {
    { "AIF1_CAP Mixer SLIM TX7", NULL, 0 },
    { "AIF1_CAP Mixer SLIM TX8", NULL, 0 },
    { "SLIM TX7 MUX", "ZERO", 0 },
    { "SLIM TX8 MUX", "ZERO", 0 },
    { "DEC4 MUX", "ZERO", 0 },
    { "MultiMedia2 Mixer SLIMBUS_0_TX", NULL, 0 },
};

/* Headset microphone (stock "headset-mic" path): ADC2 -> DEC5 -> SLIM TX7/TX8. */
static const struct route_ctl headset_mic_on[] = {
    { "MultiMedia2 Mixer SLIMBUS_0_TX", NULL, 1 },
    { "AIF1_CAP Mixer SLIM TX7", NULL, 1 },
    { "SLIM TX7 MUX", "DEC5", 0 },
    { "AIF1_CAP Mixer SLIM TX8", NULL, 1 },
    { "SLIM TX8 MUX", "DEC5", 0 },
    { "DEC5 MUX", "ADC2", 0 },
    { "ADC2 Volume", NULL, 13 },
    { "DEC5 Volume", NULL, 83 },
};

static const struct route_ctl headset_mic_off[] = {
    { "AIF1_CAP Mixer SLIM TX7", NULL, 0 },
    { "AIF1_CAP Mixer SLIM TX8", NULL, 0 },
    { "SLIM TX7 MUX", "ZERO", 0 },
    { "SLIM TX8 MUX", "ZERO", 0 },
    { "DEC5 MUX", "ZERO", 0 },
    { "MultiMedia2 Mixer SLIMBUS_0_TX", NULL, 0 },
};

/* Bluetooth SCO: the LPASS internal BT-SCO ports (AFE 0x3000 / 0x3001), a
 * PCM link to the WCN3680. The DSP converts between the 48 kHz stereo front
 * ends and the 8 kHz (CVSD) or 16 kHz (mSBC, "bt_wbs") mono port. */
#define BT_SCO_RATE_CTL "Internal BTSCO SampleRate"

static const struct route_ctl bt_sco_on[] = {
    { "INT_BT_SCO_RX Audio Mixer MultiMedia1", NULL, 1 },
};

static const struct route_ctl bt_sco_off[] = {
    { "INT_BT_SCO_RX Audio Mixer MultiMedia1", NULL, 0 },
};

static const struct route_ctl bt_sco_mic_on[] = {
    { "MultiMedia2 Mixer INT_BT_SCO_TX", NULL, 1 },
};

static const struct route_ctl bt_sco_mic_off[] = {
    { "MultiMedia2 Mixer INT_BT_SCO_TX", NULL, 0 },
};

/* Voice call: the q6voice mixers select the AFE ports of the call (one per
 * direction). The codec part of the route is the same as for media (same
 * SLIMbus ports), minus the MultiMedia front end mixers. */
#define VOICE_DL_SLIM "SLIMBUS_0_RX Voice Mixer CS-Voice"
#define VOICE_DL_BT   "INT_BT_SCO_RX Voice Mixer CS-Voice"
#define VOICE_UL_SLIM "CS-Voice Capture Mixer SLIMBUS_0_TX"
#define VOICE_UL_BT   "CS-Voice Capture Mixer INT_BT_SCO_TX"
#define VOICE_TX_MUTE "Voice Tx Mute"

/* Microphone mute during a call: decimator gain to the minimum (the
 * capture path itself stays up, so the DSP session is not disturbed). */
static const struct route_ctl voice_mic_mute[] = {
    { "DEC4 Volume", NULL, 0 },
    { "DEC5 Volume", NULL, 0 },
};

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

enum out_route {
    OUT_ROUTE_SPEAKER,
    OUT_ROUTE_EARPIECE,
    OUT_ROUTE_HEADPHONES,
    OUT_ROUTE_SPEAKER_AND_HEADPHONES,
    OUT_ROUTE_BT_SCO,
    OUT_ROUTE_STEREO_SPEAKER,      /* never requested: what the speaker route becomes */
    OUT_ROUTE_PIEZO_SPEAKER,       /* never requested: sound case, stock "piezo-speaker" */
    OUT_ROUTE_SPEAKER_AND_PIEZO,   /* never requested: sound case, stock "speaker-and-piezo" */
};

/* Sound case: the stock primary HAL parameter "piezo_spk" and what it keeps for each value
 * ("piezo_speaker_no"; anything else is kept as 0). Bit 0 turns a speaker-only output into the
 * piezo speaker, bit 1 into loudspeaker + piezo speaker, while the mode is neither IN_CALL nor
 * IN_COMMUNICATION; 4 and 0 leave the loudspeaker. Not kept over a restart, as in the stock
 * HAL: the framework side sends it again at boot. */
#define PARAM_PIEZO_SPK              "piezo_spk"
#define PIEZO_SPK_VALUE_PIEZO        "piezo_on"
#define PIEZO_SPK_VALUE_BOTH         "enclosure_piezo_on"
#define PIEZO_SPK_VALUE_SPEAKER      "enclosure_speaker_on"
#define PIEZO_SPK_PIEZO              1
#define PIEZO_SPK_BOTH               2
#define PIEZO_SPK_SPEAKER            4

/* Stereo speaker: "ef60_stereo_speaker=1|0" (Settings > Sound), kept in a property so that it
 * survives a restart of the audio server and a reboot. */
#define PARAM_STEREO_SPK "ef60_stereo_speaker"
#define PROP_STEREO_SPK  "persist.vendor.ef60.audio.stereo_spk"

/* The receiver is a small driver made for speech: it gets the left channel above 300 Hz only
 * (2nd order Butterworth high pass, the lower edge of the speech band - bass moves its
 * diaphragm the most and it cannot reproduce it anyway), at the level and the codec gain the
 * earpiece route sends it (that route passes media unfiltered at full scale, so this is never
 * more than what the receiver gets there; the output saturates, it cannot exceed full scale).
 * The bass of the left channel is not dropped: its low pass (same corner and order, so the
 * left channel above the corner stays off the loudspeaker: -40 dB at 3 kHz) is added to the
 * right channel on the loudspeaker, saturated.
 * History: 500 Hz / -6 dB, then -3 dB: the user could hardly hear the receiver next to the
 * loudspeaker (its chain was powered: DAC1, EAR PA, EAR on during playback, 12-09). */
#define STEREO_SPK_HPF_HZ    300.0
#define STEREO_SPK_EAR_GAIN  1.0f

struct stereo_spk_dsp {
    float b0, b1, b2, a1, a2;      /* high pass biquad, direct form 1 */
    float lb0, lb1, lb2;           /* low pass biquad: same poles */
    float x1, x2, y1, y2;          /* input (shared), high pass output */
    float ly1, ly2;                /* low pass output */
};

enum in_mic {
    IN_MIC_HANDSET,
    IN_MIC_HEADSET,
    IN_MIC_BT_SCO,
};

/* ------------------------------------------------------------------ */

struct ef60_stream_out;
struct ef60_stream_in;

struct ef60_audio_device {
    struct audio_hw_device device;

    pthread_mutex_t lock;          /* protects everything below */
    unsigned int card;
    unsigned int pcm_device;
    unsigned int capture_device;
    unsigned int voice_device;     /* "CS-Voice" PCM */
    struct mixer *mixer;           /* shared; open while mixer_refs > 0 */
    unsigned int mixer_refs;       /* one per stream with an applied route */
    struct ef60_stream_out *out;   /* the (single) primary output, or NULL */
    struct ef60_stream_in *in;     /* the (single) primary input, or NULL */
    audio_mode_t mode;
    bool stereo_spk;               /* the Settings switch */
    int piezo_spk;                 /* sound case: PIEZO_SPK_* or 0 */
    bool mic_mute;
    audio_patch_handle_t next_patch_handle;
    audio_patch_handle_t out_patch; /* patch currently routing the output */

    /* voice call (mode IN_CALL) */
    bool voice_active;             /* PCMs open, route applied, holds a mixer reference */
    struct pcm *voice_rx;          /* CS-Voice playback (downlink) */
    struct pcm *voice_tx;          /* CS-Voice capture (uplink) */
    enum out_route voice_route;    /* requested downlink route (from the telephony patch) */
    enum in_mic voice_mic;         /* requested uplink microphone */
    enum out_route voice_active_route;
    enum in_mic voice_active_mic;
};

struct ef60_stream_out {
    struct audio_stream_out stream;
    struct ef60_audio_device *adev;
    audio_io_handle_t handle;

    pthread_mutex_t lock;          /* protects everything below */
    struct pcm *pcm;               /* NULL while in standby */
    bool route_active;             /* holds a mixer reference, route applied */
    audio_devices_t device;        /* requested output device(s), for logs */
    enum out_route route;          /* requested route */
    enum out_route active_route;   /* route the mixer is set to */
    uint64_t frames_written;
    uint64_t last_position;        /* keeps presentation position monotonic */
    unsigned int error_count;
    struct stereo_spk_dsp spk_dsp; /* stereo speaker route: filter state */
    int16_t spk_buf[OUT_PERIOD_SIZE * OUT_CHANNELS]; /* and the processed samples */
};

struct ef60_stream_in {
    struct audio_stream_in stream;
    struct ef60_audio_device *adev;
    audio_io_handle_t handle;
    audio_channel_mask_t channel_mask; /* mono or stereo, fixed at open */

    pthread_mutex_t lock;          /* protects everything below */
    struct pcm *pcm;               /* NULL while in standby */
    bool route_active;             /* holds a mixer reference, route applied */
    audio_devices_t device;        /* requested input device, for logs */
    enum in_mic mic;               /* requested microphone */
    enum in_mic active_mic;        /* microphone the mixer is set to */
    uint64_t frames_read;
    unsigned int error_count;      /* consecutive failures (log rate limit) */
    unsigned int fallback_reads;   /* reads answered with silence */
    int16_t stereo_buf[IN_PERIOD_SIZE * IN_PCM_CHANNELS]; /* mono conversion */
};

/* ------------------------------------------------------------------ */
/* Mixer helpers (adev->lock held)                                     */
/* ------------------------------------------------------------------ */

static void mixer_apply_ctl(struct mixer *mixer, const struct route_ctl *rc)
{
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, rc->name);
    int ret = 0;

    if (!ctl) {
        ALOGW("mixer control '%s' not found, skipping", rc->name);
        return;
    }

    if (rc->str) {
        ret = mixer_ctl_set_enum_by_string(ctl, rc->str);
        if (ret)
            ALOGW("mixer control '%s': cannot set '%s' (%d)", rc->name, rc->str, ret);
    } else {
        unsigned int n = mixer_ctl_get_num_values(ctl);
        for (unsigned int i = 0; i < n; i++) {
            ret = mixer_ctl_set_value(ctl, i, rc->val);
            if (ret) {
                ALOGW("mixer control '%s': cannot set %d (%d)", rc->name, rc->val, ret);
                break;
            }
        }
    }
}

/* Set while a voice call route is being applied: the MultiMedia front end
 * mixers in the shared route tables are skipped (adev->lock held). */
static bool route_skip_media_fe;

/* "bt_wbs=on" from the Bluetooth stack: the SCO link carries mSBC, the PCM
 * to the controller runs at 16 kHz instead of 8 kHz (adev->lock held). */
static bool bt_sco_wbs;

static bool is_media_fe_ctl(const char *name)
{
    return strncmp(name, "SLIMBUS_0_RX Audio Mixer ", 25) == 0 ||
           strncmp(name, "INT_BT_SCO_RX Audio Mixer ", 26) == 0 ||
           strncmp(name, "MultiMedia", 10) == 0;
}

/*
 * A call and a media stream run over the same SLIMbus ports and share codec
 * controls. Taking one of them away under a running port (SLIM RX1 MUX -> ZERO
 * for one) stops the codec from draining it ("overflow error on RX port 0"),
 * even if it is put back right after. So while a route is released, the
 * controls of the routes that stay in use are left alone (adev->lock held).
 */
#define ROUTE_KEEP_MAX 8

static struct {
    const struct route_ctl *ctl;
    size_t count;
    bool voice; /* a call's route: without the MultiMedia front end mixers */
} route_keep[ROUTE_KEEP_MAX];
static size_t route_keep_count;

static void route_keep_add(const struct route_ctl *ctl, size_t count, bool voice)
{
    if (route_keep_count >= ROUTE_KEEP_MAX)
        return;
    route_keep[route_keep_count].ctl = ctl;
    route_keep[route_keep_count].count = count;
    route_keep[route_keep_count].voice = voice;
    route_keep_count++;
}

static bool route_keeps(const char *name)
{
    for (size_t k = 0; k < route_keep_count; k++) {
        if (route_keep[k].voice && is_media_fe_ctl(name))
            continue;
        for (size_t i = 0; i < route_keep[k].count; i++) {
            if (strcmp(route_keep[k].ctl[i].name, name) == 0)
                return true;
        }
    }
    return false;
}

static void mixer_apply_route(struct mixer *mixer, const struct route_ctl *route, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (route_skip_media_fe && is_media_fe_ctl(route[i].name))
            continue;
        if (route_keeps(route[i].name))
            continue;
        mixer_apply_ctl(mixer, &route[i]);
    }
}

/* Takes a reference on the shared mixer, opening it if needed. */
static struct mixer *adev_mixer_get(struct ef60_audio_device *adev)
{
    if (!adev->mixer) {
        adev->mixer = mixer_open(adev->card);
        if (!adev->mixer)
            return NULL;
        adev->mixer_refs = 0;
    }
    adev->mixer_refs++;
    return adev->mixer;
}

/* Drops a reference; the mixer is closed when no stream uses it any more. */
static void adev_mixer_put(struct ef60_audio_device *adev)
{
    if (adev->mixer_refs > 0 && --adev->mixer_refs == 0 && adev->mixer) {
        mixer_close(adev->mixer);
        adev->mixer = NULL;
    }
}

static bool out_device_is_wired(audio_devices_t device)
{
    return device == AUDIO_DEVICE_OUT_WIRED_HEADSET ||
           device == AUDIO_DEVICE_OUT_WIRED_HEADPHONE ||
           device == AUDIO_DEVICE_OUT_LINE;
}

static bool out_device_is_bt_sco(audio_devices_t device)
{
    return device == AUDIO_DEVICE_OUT_BLUETOOTH_SCO ||
           device == AUDIO_DEVICE_OUT_BLUETOOTH_SCO_HEADSET ||
           device == AUDIO_DEVICE_OUT_BLUETOOTH_SCO_CARKIT;
}

/* Bluetooth SCO alone -> SCO (SCO together with another device, e.g. a
 * ringtone on speaker + SCO, is not implemented: the other device wins); wired + speaker -> both; wired -> headphones; earpiece alone
 * -> earpiece; everything else (speaker, default, unknown) -> speaker. */
static enum out_route out_route_select(bool earpiece, bool speaker, bool wired, bool bt_sco)
{
    if (bt_sco && !earpiece && !speaker && !wired)
        return OUT_ROUTE_BT_SCO;
    if (wired)
        return speaker ? OUT_ROUTE_SPEAKER_AND_HEADPHONES : OUT_ROUTE_HEADPHONES;
    if (earpiece && !speaker)
        return OUT_ROUTE_EARPIECE;
    return OUT_ROUTE_SPEAKER;
}

/* For a single device type or a legacy "routing=" bit mask of the classic
 * output devices (which are one bit each). */
static enum out_route out_route_for_devices(audio_devices_t devices)
{
    const audio_devices_t wired_bits = AUDIO_DEVICE_OUT_WIRED_HEADSET |
                                       AUDIO_DEVICE_OUT_WIRED_HEADPHONE |
                                       AUDIO_DEVICE_OUT_LINE;
    const audio_devices_t bt_sco_bits = AUDIO_DEVICE_OUT_BLUETOOTH_SCO |
                                        AUDIO_DEVICE_OUT_BLUETOOTH_SCO_HEADSET |
                                        AUDIO_DEVICE_OUT_BLUETOOTH_SCO_CARKIT;

    if (devices & AUDIO_DEVICE_BIT_IN)
        return OUT_ROUTE_SPEAKER;
    return out_route_select((devices & AUDIO_DEVICE_OUT_EARPIECE) != 0,
                            (devices & AUDIO_DEVICE_OUT_SPEAKER) != 0,
                            (devices & wired_bits) != 0,
                            (devices & bt_sco_bits) != 0);
}

/* Patch sinks -> route; *device gets the device that decided the route. */
static enum out_route out_route_for_sinks(unsigned int num_sinks,
                                          const struct audio_port_config *sinks,
                                          audio_devices_t *device)
{
    bool earpiece = false, speaker = false, wired = false, bt_sco = false;
    audio_devices_t wired_device = AUDIO_DEVICE_NONE;

    for (unsigned int i = 0; i < num_sinks; i++) {
        const audio_devices_t type = sinks[i].ext.device.type;

        if (sinks[i].type != AUDIO_PORT_TYPE_DEVICE)
            continue;
        if (type == AUDIO_DEVICE_OUT_EARPIECE) {
            earpiece = true;
        } else if (out_device_is_wired(type)) {
            wired = true;
            if (wired_device == AUDIO_DEVICE_NONE)
                wired_device = type;
        } else if (out_device_is_bt_sco(type)) {
            bt_sco = true;
        } else {
            speaker = true;
        }
    }
    /* For logs: the wired device if there is one, else the first sink. */
    *device = wired_device != AUDIO_DEVICE_NONE ? wired_device : sinks[0].ext.device.type;
    return out_route_select(earpiece, speaker, wired, bt_sco);
}

static const char *route_name(enum out_route route)
{
    switch (route) {
    case OUT_ROUTE_BT_SCO:
        return "bluetooth sco";
    case OUT_ROUTE_EARPIECE:
        return "earpiece";
    case OUT_ROUTE_HEADPHONES:
        return "headphones";
    case OUT_ROUTE_SPEAKER_AND_HEADPHONES:
        return "speaker+headphones";
    case OUT_ROUTE_STEREO_SPEAKER:
        return "stereo speaker (earpiece+speaker)";
    case OUT_ROUTE_PIEZO_SPEAKER:
        return "piezo speaker";
    case OUT_ROUTE_SPEAKER_AND_PIEZO:
        return "speaker+piezo speaker";
    case OUT_ROUTE_SPEAKER:
    default:
        return "speaker";
    }
}

/* The SCO port rate is read when the port starts: set it before the route. */
static void bt_sco_rate_apply(struct mixer *mixer)
{
    const struct route_ctl rate = {
        BT_SCO_RATE_CTL, bt_sco_wbs ? "BTSCO_RATE_16KHZ" : "BTSCO_RATE_8KHZ", 0
    };

    mixer_apply_ctl(mixer, &rate);
}

static void out_route_apply(struct mixer *mixer, enum out_route route, bool on)
{
    switch (route) {
    case OUT_ROUTE_BT_SCO:
        if (on) {
            bt_sco_rate_apply(mixer);
            mixer_apply_route(mixer, bt_sco_on, ARRAY_LEN(bt_sco_on));
        } else {
            mixer_apply_route(mixer, bt_sco_off, ARRAY_LEN(bt_sco_off));
        }
        break;
    case OUT_ROUTE_EARPIECE:
        if (on)
            mixer_apply_route(mixer, earpiece_on, ARRAY_LEN(earpiece_on));
        else
            mixer_apply_route(mixer, earpiece_off, ARRAY_LEN(earpiece_off));
        break;
    case OUT_ROUTE_HEADPHONES:
        if (on)
            mixer_apply_route(mixer, headphones_on, ARRAY_LEN(headphones_on));
        else
            mixer_apply_route(mixer, headphones_off, ARRAY_LEN(headphones_off));
        break;
    case OUT_ROUTE_SPEAKER_AND_HEADPHONES:
        if (on) {
            mixer_apply_route(mixer, headphones_on, ARRAY_LEN(headphones_on));
            mixer_apply_route(mixer, speaker_leg_on, ARRAY_LEN(speaker_leg_on));
        } else {
            mixer_apply_route(mixer, speaker_leg_off, ARRAY_LEN(speaker_leg_off));
            mixer_apply_route(mixer, headphones_off, ARRAY_LEN(headphones_off));
        }
        break;
    case OUT_ROUTE_STEREO_SPEAKER:
        if (on)
            mixer_apply_route(mixer, stereo_speaker_on, ARRAY_LEN(stereo_speaker_on));
        else
            mixer_apply_route(mixer, stereo_speaker_off, ARRAY_LEN(stereo_speaker_off));
        break;
    case OUT_ROUTE_PIEZO_SPEAKER:
        if (on)
            mixer_apply_route(mixer, piezo_speaker_on, ARRAY_LEN(piezo_speaker_on));
        else
            mixer_apply_route(mixer, piezo_speaker_off, ARRAY_LEN(piezo_speaker_off));
        break;
    case OUT_ROUTE_SPEAKER_AND_PIEZO:
        if (on) {
            mixer_apply_route(mixer, piezo_speaker_on, ARRAY_LEN(piezo_speaker_on));
            mixer_apply_route(mixer, speaker_leg_on, ARRAY_LEN(speaker_leg_on));
        } else {
            mixer_apply_route(mixer, speaker_leg_off, ARRAY_LEN(speaker_leg_off));
            mixer_apply_route(mixer, piezo_speaker_off, ARRAY_LEN(piezo_speaker_off));
        }
        break;
    case OUT_ROUTE_SPEAKER:
    default:
        if (on)
            mixer_apply_route(mixer, speaker_on, ARRAY_LEN(speaker_on));
        else
            mixer_apply_route(mixer, speaker_off, ARRAY_LEN(speaker_off));
        break;
    }
}

static enum in_mic in_mic_for_device(audio_devices_t device)
{
    if (device == AUDIO_DEVICE_IN_WIRED_HEADSET)
        return IN_MIC_HEADSET;
    if (device == AUDIO_DEVICE_IN_BLUETOOTH_SCO_HEADSET)
        return IN_MIC_BT_SCO;
    return IN_MIC_HANDSET;
}

static const char *mic_name(enum in_mic mic)
{
    switch (mic) {
    case IN_MIC_HEADSET:
        return "headset mic";
    case IN_MIC_BT_SCO:
        return "bluetooth sco mic";
    case IN_MIC_HANDSET:
    default:
        return "handset mic";
    }
}

static void mic_route_apply(struct mixer *mixer, enum in_mic mic, bool on)
{
    switch (mic) {
    case IN_MIC_HEADSET:
        if (on)
            mixer_apply_route(mixer, headset_mic_on, ARRAY_LEN(headset_mic_on));
        else
            mixer_apply_route(mixer, headset_mic_off, ARRAY_LEN(headset_mic_off));
        break;
    case IN_MIC_BT_SCO:
        if (on) {
            bt_sco_rate_apply(mixer);
            mixer_apply_route(mixer, bt_sco_mic_on, ARRAY_LEN(bt_sco_mic_on));
        } else {
            mixer_apply_route(mixer, bt_sco_mic_off, ARRAY_LEN(bt_sco_mic_off));
        }
        break;
    case IN_MIC_HANDSET:
    default:
        if (on)
            mixer_apply_route(mixer, mic_on, ARRAY_LEN(mic_on));
        else
            mixer_apply_route(mixer, mic_off, ARRAY_LEN(mic_off));
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Voice call (adev->lock held everywhere)                             */
/* ------------------------------------------------------------------ */

/* Adds a route that stays in use to route_keep (adev->lock held). */
static void out_route_keep(enum out_route route, bool voice)
{
    switch (route) {
    case OUT_ROUTE_BT_SCO:
        break; /* front end mixer only */
    case OUT_ROUTE_EARPIECE:
        route_keep_add(earpiece_on, ARRAY_LEN(earpiece_on), voice);
        break;
    case OUT_ROUTE_HEADPHONES:
        route_keep_add(headphones_on, ARRAY_LEN(headphones_on), voice);
        break;
    case OUT_ROUTE_SPEAKER_AND_HEADPHONES:
        route_keep_add(headphones_on, ARRAY_LEN(headphones_on), voice);
        route_keep_add(speaker_leg_on, ARRAY_LEN(speaker_leg_on), voice);
        break;
    case OUT_ROUTE_STEREO_SPEAKER:
        route_keep_add(stereo_speaker_on, ARRAY_LEN(stereo_speaker_on), voice);
        break;
    case OUT_ROUTE_PIEZO_SPEAKER:
        route_keep_add(piezo_speaker_on, ARRAY_LEN(piezo_speaker_on), voice);
        break;
    case OUT_ROUTE_SPEAKER_AND_PIEZO:
        route_keep_add(piezo_speaker_on, ARRAY_LEN(piezo_speaker_on), voice);
        route_keep_add(speaker_leg_on, ARRAY_LEN(speaker_leg_on), voice);
        break;
    case OUT_ROUTE_SPEAKER:
    default:
        route_keep_add(speaker_on, ARRAY_LEN(speaker_on), voice);
        break;
    }
}

static void mic_route_keep(enum in_mic mic, bool voice)
{
    if (mic == IN_MIC_HEADSET)
        route_keep_add(headset_mic_on, ARRAY_LEN(headset_mic_on), voice);
    else if (mic != IN_MIC_BT_SCO)
        route_keep_add(mic_on, ARRAY_LEN(mic_on), voice);
}

/* The q6voice mixers: downlink to the SCO or the SLIMbus port, uplink from
 * the SCO or the SLIMbus port. */
static void voice_fe_apply(struct mixer *mixer, enum out_route route, enum in_mic mic, bool on)
{
    const struct route_ctl fe[] = {
        { route == OUT_ROUTE_BT_SCO ? VOICE_DL_BT : VOICE_DL_SLIM, NULL, on },
        { mic == IN_MIC_BT_SCO ? VOICE_UL_BT : VOICE_UL_SLIM, NULL, on },
    };

    mixer_apply_route(mixer, fe, ARRAY_LEN(fe));
}

/* The call's AFE ports: CVP is created with them when the call path starts
 * and keeps them for the whole session. */
static bool voice_ports_differ(enum out_route r1, enum in_mic m1, enum out_route r2, enum in_mic m2)
{
    return (r1 == OUT_ROUTE_BT_SCO) != (r2 == OUT_ROUTE_BT_SCO) ||
           (m1 == IN_MIC_BT_SCO) != (m2 == IN_MIC_BT_SCO);
}

/* Codec route + q6voice mixers of the call, without touching the media
 * front end mixers. */
static void voice_route_apply(struct ef60_audio_device *adev, bool on)
{
    route_skip_media_fe = true;
    if (on) {
        out_route_apply(adev->mixer, adev->voice_active_route, true);
        mic_route_apply(adev->mixer, adev->voice_active_mic, true);
        voice_fe_apply(adev->mixer, adev->voice_active_route, adev->voice_active_mic, true);
        /* Uplink mute in the DSP (whatever the microphone port, SCO
         * included; kept by the kernel and applied when the path starts),
         * plus the codec decimators for the phone's own microphones. */
        const struct route_ctl tx_mute = { VOICE_TX_MUTE, NULL, adev->mic_mute };
        mixer_apply_ctl(adev->mixer, &tx_mute);
        if (adev->mic_mute)
            mixer_apply_route(adev->mixer, voice_mic_mute, ARRAY_LEN(voice_mic_mute));
    } else {
        const struct route_ctl tx_unmute = { VOICE_TX_MUTE, NULL, 0 };

        mixer_apply_ctl(adev->mixer, &tx_unmute);
        voice_fe_apply(adev->mixer, adev->voice_active_route, adev->voice_active_mic, false);
        mic_route_apply(adev->mixer, adev->voice_active_mic, false);
        out_route_apply(adev->mixer, adev->voice_active_route, false);
    }
    route_skip_media_fe = false;
}

/* A media stream changed the shared codec controls: put the call's back. */
static void voice_fixup(struct ef60_audio_device *adev)
{
    if (adev->voice_active && adev->mixer)
        voice_route_apply(adev, true);
}

static void voice_close_pcms(struct ef60_audio_device *adev)
{
    if (adev->voice_rx) {
        pcm_close(adev->voice_rx);
        adev->voice_rx = NULL;
    }
    if (adev->voice_tx) {
        pcm_close(adev->voice_tx);
        adev->voice_tx = NULL;
    }
}

static struct pcm *voice_open_pcm(struct ef60_audio_device *adev, unsigned int flags)
{
    struct pcm_config config = {
        .channels = 1,
        .rate = VOICE_RATE,
        .period_size = VOICE_PERIOD_SIZE,
        .period_count = VOICE_PERIOD_COUNT,
        .format = PCM_FORMAT_S16_LE,
    };
    struct pcm *pcm = pcm_open(adev->card, adev->voice_device, flags, &config);

    if (!pcm || !pcm_is_ready(pcm)) {
        ALOGE("voice: cannot open PCM %u,%u %s: %s", adev->card, adev->voice_device,
              (flags & PCM_IN) ? "capture" : "playback",
              pcm ? pcm_get_error(pcm) : "no memory");
        if (pcm)
            pcm_close(pcm);
        return NULL;
    }
    /* prepare starts the back end (AFE port); no trigger, no data */
    if (pcm_prepare(pcm) != 0) {
        ALOGE("voice: cannot prepare PCM %u,%u: %s", adev->card, adev->voice_device,
              pcm_get_error(pcm));
        pcm_close(pcm);
        return NULL;
    }
    return pcm;
}

static void voice_stop(struct ef60_audio_device *adev)
{
    if (!adev->voice_active)
        return;
    /* q6voice stops the DSP path when the first of the two PCMs closes */
    voice_close_pcms(adev);
    if (adev->out && adev->out->route_active)
        out_route_keep(adev->out->active_route, false);
    if (adev->in && adev->in->route_active)
        mic_route_keep(adev->in->active_mic, false);
    voice_route_apply(adev, false);
    route_keep_count = 0;
    adev->voice_active = false;

    /* the call route also cleared controls that an active media stream uses */
    route_skip_media_fe = true;
    if (adev->out && adev->out->route_active)
        out_route_apply(adev->mixer, adev->out->active_route, true);
    if (adev->in && adev->in->route_active)
        mic_route_apply(adev->mixer, adev->in->active_mic, true);
    route_skip_media_fe = false;

    adev_mixer_put(adev);
    ALOGI("voice call audio stopped");
}

static int voice_start(struct ef60_audio_device *adev)
{
    if (adev->voice_active)
        return 0;
    if (!adev_mixer_get(adev)) {
        ALOGE("voice: cannot open mixer of card %u", adev->card);
        return -ENODEV;
    }
    adev->voice_active = true;
    adev->voice_active_route = adev->voice_route;
    adev->voice_active_mic = adev->voice_mic;

    /* the DAPM paths must exist before the front end is opened */
    voice_route_apply(adev, true);

    /* q6voice starts the call path once both directions are open */
    adev->voice_rx = voice_open_pcm(adev, PCM_OUT);
    adev->voice_tx = adev->voice_rx ? voice_open_pcm(adev, PCM_IN) : NULL;
    if (!adev->voice_rx || !adev->voice_tx) {
        voice_stop(adev);
        return -EIO;
    }
    ALOGI("voice call audio started: PCM %u,%u, %s route, %s", adev->card, adev->voice_device,
          route_name(adev->voice_active_route), mic_name(adev->voice_active_mic));
    return 0;
}

/* The telephony patch picked another earpiece/speaker/headset/SCO or mic. */
static void voice_select(struct ef60_audio_device *adev, enum out_route route, enum in_mic mic)
{
    adev->voice_route = route;
    adev->voice_mic = mic;
    if (!adev->voice_active)
        return;
    if (route == adev->voice_active_route && mic == adev->voice_active_mic)
        return;

    ALOGI("voice: %s/%s -> %s/%s", route_name(adev->voice_active_route),
          mic_name(adev->voice_active_mic), route_name(route), mic_name(mic));
    if (voice_ports_differ(route, mic, adev->voice_active_route, adev->voice_active_mic)) {
        /* Between the codec and the SCO port: CVP keeps the AFE ports it was
         * created with, the call path is set up again on the new ports. */
        voice_stop(adev);
        voice_start(adev);
        return;
    }
    /* codec controls only: the DSP session stays up. The new route first, then
     * what only the old one used: the ports are never left without a path. */
    const enum out_route old_route = adev->voice_active_route;
    const enum in_mic old_mic = adev->voice_active_mic;

    adev->voice_active_route = route;
    adev->voice_active_mic = mic;
    voice_route_apply(adev, true);

    out_route_keep(route, true);
    mic_route_keep(mic, true);
    if (adev->out && adev->out->route_active)
        out_route_keep(adev->out->active_route, false);
    if (adev->in && adev->in->route_active)
        mic_route_keep(adev->in->active_mic, false);
    route_skip_media_fe = true;
    if (old_route != route)
        out_route_apply(adev->mixer, old_route, false);
    if (old_mic != mic)
        mic_route_apply(adev->mixer, old_mic, false);
    route_skip_media_fe = false;
    route_keep_count = 0;
}

/* ------------------------------------------------------------------ */
/* Output start / standby                                              */
/* ------------------------------------------------------------------ */

/* The route the mixer gets for a requested one (adev->lock held). The stereo speaker replaces
 * the speaker route for media only: a call, a ringtone and VoIP keep the receiver and the
 * loudspeaker to themselves, as before. */
static enum out_route out_effective_route(const struct ef60_audio_device *adev,
                                          enum out_route route)
{
    /* Sound case in use (stock platform_get_output_snd_device()): speaker only, mode neither
     * IN_CALL nor IN_COMMUNICATION. It comes before the stereo speaker, which the stock firmware
     * does not have: while the piezo speaker is selected the route is the stock one, and the
     * stereo speaker is back as soon as it is not. */
    if (route == OUT_ROUTE_SPEAKER && !adev->voice_active &&
        adev->mode != AUDIO_MODE_IN_CALL && adev->mode != AUDIO_MODE_IN_COMMUNICATION) {
        if (adev->piezo_spk & PIEZO_SPK_PIEZO)
            return OUT_ROUTE_PIEZO_SPEAKER;
        if (adev->piezo_spk & PIEZO_SPK_BOTH)
            return OUT_ROUTE_SPEAKER_AND_PIEZO;
    }
    if (route == OUT_ROUTE_SPEAKER && adev->stereo_spk &&
        adev->mode == AUDIO_MODE_NORMAL && !adev->voice_active)
        return OUT_ROUTE_STEREO_SPEAKER;
    return route;
}

static void stereo_spk_init(struct stereo_spk_dsp *d)
{
    const double w0 = 2.0 * M_PI * STEREO_SPK_HPF_HZ / OUT_SAMPLE_RATE;
    const double c = cos(w0);
    const double alpha = sin(w0) / (2.0 * M_SQRT1_2);   /* Q = 1/sqrt(2): Butterworth */
    const double a0 = 1.0 + alpha;

    d->b0 = (float)((1.0 + c) / 2.0 / a0);
    d->b1 = (float)(-(1.0 + c) / a0);
    d->b2 = d->b0;
    d->a1 = (float)(-2.0 * c / a0);
    d->a2 = (float)((1.0 - alpha) / a0);
    d->lb0 = (float)((1.0 - c) / 2.0 / a0);
    d->lb1 = (float)((1.0 - c) / a0);
    d->lb2 = d->lb0;
    d->x1 = d->x2 = d->y1 = d->y2 = d->ly1 = d->ly2 = 0.0f;
}

static inline int16_t sat16(float v)
{
    if (v > 32767.0f)
        return 32767;
    if (v < -32768.0f)
        return -32768;
    return (int16_t)lrintf(v);
}

/* in: interleaved left/right. out: channel 0 = receiver, channel 1 = loudspeaker. */
static void stereo_spk_process(struct stereo_spk_dsp *d, const int16_t *in, int16_t *out,
                               size_t frames)
{
    float x1 = d->x1, x2 = d->x2, y1 = d->y1, y2 = d->y2, ly1 = d->ly1, ly2 = d->ly2;

    for (size_t i = 0; i < frames; i++) {
        const float l = in[2 * i];
        const float r = in[2 * i + 1];
        const float hp = d->b0 * l + d->b1 * x1 + d->b2 * x2 - d->a1 * y1 - d->a2 * y2;
        const float lp = d->lb0 * l + d->lb1 * x1 + d->lb2 * x2 - d->a1 * ly1 - d->a2 * ly2;

        x2 = x1;
        x1 = l;
        y2 = y1;
        y1 = hp;
        ly2 = ly1;
        ly1 = lp;
        out[2 * i] = sat16(hp * STEREO_SPK_EAR_GAIN);
        out[2 * i + 1] = sat16(r + lp);
    }
    /* no denormals left in the state when the input goes silent */
    if (fabsf(y1) < 1e-20f)
        y1 = 0.0f;
    if (fabsf(y2) < 1e-20f)
        y2 = 0.0f;
    if (fabsf(ly1) < 1e-20f)
        ly1 = 0.0f;
    if (fabsf(ly2) < 1e-20f)
        ly2 = 0.0f;
    d->x1 = x1;
    d->x2 = x2;
    d->y1 = y1;
    d->y2 = y2;
    d->ly1 = ly1;
    d->ly2 = ly2;
}

/* The plain (mono) loudspeaker route: both channels carry (left + right) / 2. A mono source
 * (left == right) comes out unchanged; the sum of two int16 halves cannot overflow. */
static void mono_spk_mix(const int16_t *in, int16_t *out, size_t frames)
{
    for (size_t i = 0; i < frames; i++) {
        const int16_t m = (int16_t)(((int32_t)in[2 * i] + in[2 * i + 1]) >> 1);

        out[2 * i] = m;
        out[2 * i + 1] = m;
    }
}

/* adev->lock and out->lock held */
static void out_do_standby(struct ef60_audio_device *adev, struct ef60_stream_out *out)
{
    dynvib_stop(DYNVIB_SRC_PRIMARY);
    if (out->pcm) {
        pcm_close(out->pcm);
        out->pcm = NULL;
    }

    if (out->route_active) {
        if (adev->voice_active)
            out_route_keep(adev->voice_active_route, true);
        out_route_apply(adev->mixer, out->active_route, false);
        route_keep_count = 0;
        adev_mixer_put(adev);
        out->route_active = false;
        ALOGI("output standby (%s route reset)", route_name(out->active_route));
        voice_fixup(adev);
    }
}

/* adev->lock and out->lock held */
static int out_start(struct ef60_audio_device *adev, struct ef60_stream_out *out)
{
    struct pcm_config config = {
        .channels = OUT_CHANNELS,
        .rate = OUT_SAMPLE_RATE,
        .period_size = OUT_PERIOD_SIZE,
        .period_count = OUT_PERIOD_COUNT,
        .format = PCM_FORMAT_S16_LE,
        /*
         * Start with the whole ring queued. The DSP takes two periods as soon as it runs; with
         * tinyalsa's default (start at half the ring, two periods) the ring was empty a few
         * milliseconds after every start and each playback began with an underrun.
         */
        .start_threshold = OUT_PERIOD_SIZE * OUT_PERIOD_COUNT,
    };

    struct mixer *mixer = adev_mixer_get(adev);

    if (!mixer) {
        if (out->error_count++ % 100 == 0)
            ALOGE("cannot open mixer of card %u", adev->card);
        return -ENODEV;
    }
    out->route_active = true;

    /* The route must be in place before the PCM is opened. */
    out->active_route = out_effective_route(adev, out->route);
    if (out->active_route == OUT_ROUTE_STEREO_SPEAKER)
        stereo_spk_init(&out->spk_dsp);
    out_route_apply(mixer, out->active_route, true);

    out->pcm = pcm_open(adev->card, adev->pcm_device, PCM_OUT | PCM_MONOTONIC, &config);
    if (!out->pcm || !pcm_is_ready(out->pcm)) {
        if (out->error_count++ % 100 == 0)
            ALOGE("cannot open PCM %u,%u: %s", adev->card, adev->pcm_device,
                  out->pcm ? pcm_get_error(out->pcm) : "no memory");
        out_do_standby(adev, out);
        return -EIO;
    }

    ALOGI("output started: card %u device %u, %s route (device 0x%x)",
          adev->card, adev->pcm_device, route_name(out->active_route), out->device);
    voice_fixup(adev);
    return 0;
}

/* Changes the output device/route; an active stream is put into standby so
 * that the next write reopens the PCM with the new route. */
static void out_select_route(struct ef60_stream_out *out, audio_devices_t device,
                             enum out_route route)
{
    struct ef60_audio_device *adev = out->adev;

    if (device == AUDIO_DEVICE_NONE)
        return;

    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&out->lock);
    if (out->device != device || out->route != route) {
        ALOGI("output device 0x%x -> 0x%x (%s -> %s)", out->device, device,
              route_name(out->route), route_name(route));
        out->device = device;
        out->route = route;
        if (out->route_active && out_effective_route(adev, route) != out->active_route)
            out_do_standby(adev, out);
    }
    pthread_mutex_unlock(&out->lock);
    pthread_mutex_unlock(&adev->lock);
}

/* The switch or the mode changed (adev->lock held): an active stream whose route is no longer
 * the one it should have goes to standby, the next write starts it with the right one. */
static void out_recheck_route(struct ef60_audio_device *adev)
{
    struct ef60_stream_out *out = adev->out;

    if (!out)
        return;
    pthread_mutex_lock(&out->lock);
    if (out->route_active && out_effective_route(adev, out->route) != out->active_route) {
        ALOGI("output route %s -> %s", route_name(out->active_route),
              route_name(out_effective_route(adev, out->route)));
        out_do_standby(adev, out);
    }
    pthread_mutex_unlock(&out->lock);
}

/* ------------------------------------------------------------------ */
/* audio_stream_out                                                    */
/* ------------------------------------------------------------------ */

static uint32_t out_get_sample_rate(const struct audio_stream *stream __unused)
{
    return OUT_SAMPLE_RATE;
}

static int out_set_sample_rate(struct audio_stream *stream __unused, uint32_t rate)
{
    return rate == OUT_SAMPLE_RATE ? 0 : -ENOSYS;
}

static size_t out_get_buffer_size(const struct audio_stream *stream)
{
    return OUT_PERIOD_SIZE *
           audio_stream_out_frame_size((const struct audio_stream_out *)stream);
}

static audio_channel_mask_t out_get_channels(const struct audio_stream *stream __unused)
{
    return OUT_CHANNEL_MASK;
}

static audio_format_t out_get_format(const struct audio_stream *stream __unused)
{
    return OUT_FORMAT;
}

static int out_set_format(struct audio_stream *stream __unused, audio_format_t format)
{
    return format == OUT_FORMAT ? 0 : -ENOSYS;
}

static int out_standby(struct audio_stream *stream)
{
    struct ef60_stream_out *out = (struct ef60_stream_out *)stream;
    struct ef60_audio_device *adev = out->adev;

    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&out->lock);
    out_do_standby(adev, out);
    pthread_mutex_unlock(&out->lock);
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int out_dump(const struct audio_stream *stream, int fd)
{
    struct ef60_stream_out *out = (struct ef60_stream_out *)stream;

    pthread_mutex_lock(&out->lock);
    dprintf(fd, "  ef60 primary output: handle %d, %s, device 0x%x (%s), "
            "frames written %" PRIu64 ", errors %u\n",
            out->handle, out->pcm ? "active" : "standby", out->device,
            route_name(out->route_active ? out->active_route : out->route),
            out->frames_written, out->error_count);
    pthread_mutex_unlock(&out->lock);
    /* the switch, read without adev->lock (adev_dump holds it when it calls this) */
    dprintf(fd, "  stereo speaker: %s\n", out->adev->stereo_spk ? "on" : "off");
    /* AudioFlinger dumps the streams, not the device (adev_dump): show the state here too */
    dynvib_dump(fd);
    return 0;
}

static int out_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    struct ef60_stream_out *out = (struct ef60_stream_out *)stream;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    int val = 0;

    ALOGV("out_set_parameters: %s", kvpairs);
    if (!parms)
        return 0;
    if (str_parms_get_int(parms, AUDIO_PARAMETER_STREAM_ROUTING, &val) >= 0)
        out_select_route(out, (audio_devices_t)val, out_route_for_devices((audio_devices_t)val));
    str_parms_destroy(parms);
    return 0;
}

static char *out_get_parameters(const struct audio_stream *stream __unused, const char *keys)
{
    struct str_parms *query = str_parms_create_str(keys);
    struct str_parms *reply = str_parms_create();
    char *str = NULL;

    if (query && reply) {
        if (str_parms_has_key(query, AUDIO_PARAMETER_STREAM_SUP_FORMATS))
            str_parms_add_str(reply, AUDIO_PARAMETER_STREAM_SUP_FORMATS,
                              "AUDIO_FORMAT_PCM_16_BIT");
        if (str_parms_has_key(query, AUDIO_PARAMETER_STREAM_SUP_SAMPLING_RATES))
            str_parms_add_str(reply, AUDIO_PARAMETER_STREAM_SUP_SAMPLING_RATES, "48000");
        if (str_parms_has_key(query, AUDIO_PARAMETER_STREAM_SUP_CHANNELS))
            str_parms_add_str(reply, AUDIO_PARAMETER_STREAM_SUP_CHANNELS,
                              "AUDIO_CHANNEL_OUT_STEREO");
        str = str_parms_to_str(reply);
    }
    if (query)
        str_parms_destroy(query);
    if (reply)
        str_parms_destroy(reply);
    return str ? str : strdup("");
}

static uint32_t out_get_latency(const struct audio_stream_out *stream __unused)
{
    return (OUT_PERIOD_SIZE * OUT_PERIOD_COUNT * 1000) / OUT_SAMPLE_RATE;
}

static int out_set_volume(struct audio_stream_out *stream __unused,
                          float left __unused, float right __unused)
{
    /* No hardware volume: the framework applies software volume. */
    return -ENOSYS;
}

/* out->lock held. How long until a buffer written now starts playing: what is queued in the
 * PCM buffer (the path behind it - ADSP, codec - is not known and not counted). */
static uint32_t out_queued_ms(struct ef60_stream_out *out)
{
    const unsigned int size = OUT_PERIOD_SIZE * OUT_PERIOD_COUNT;
    unsigned int avail = 0;
    struct timespec ts;

    if (out->pcm && pcm_get_htimestamp(out->pcm, &avail, &ts) == 0 && avail <= size)
        return (size - avail) * 1000 / OUT_SAMPLE_RATE;
    return 0; /* not running yet: nothing queued */
}

static ssize_t out_write(struct audio_stream_out *stream, const void *buffer, size_t bytes)
{
    struct ef60_stream_out *out = (struct ef60_stream_out *)stream;
    struct ef60_audio_device *adev = out->adev;
    const size_t frames = bytes / audio_stream_out_frame_size(stream);
    int ret = 0;
    bool vib_usable = false;

    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&out->lock);
    if (!out->pcm)
        ret = out_start(adev, out);
    /* Dynamic vibration: media on the speaker or a wired headset, not during a call or a
     * ringtone (the framework side only sets a level while media is playing). */
    if (ret == 0 && adev->mode == AUDIO_MODE_NORMAL && !adev->voice_active)
        vib_usable = out->active_route == OUT_ROUTE_SPEAKER ||
                     out->active_route == OUT_ROUTE_STEREO_SPEAKER ||
                     out->active_route == OUT_ROUTE_PIEZO_SPEAKER ||
                     out->active_route == OUT_ROUTE_SPEAKER_AND_PIEZO ||
                     out->active_route == OUT_ROUTE_HEADPHONES ||
                     out->active_route == OUT_ROUTE_SPEAKER_AND_HEADPHONES;
    pthread_mutex_unlock(&adev->lock);

    if (ret == 0) {
        dynvib_write(DYNVIB_SRC_PRIMARY, OUT_SAMPLE_RATE, OUT_CHANNELS, (const int16_t *)buffer,
                     frames, vib_usable, out_queued_ms(out));
        if (out->active_route == OUT_ROUTE_STEREO_SPEAKER) {
            /* left -> receiver (high passed, attenuated), right + left's bass -> loudspeaker */
            const int16_t *src = (const int16_t *)buffer;
            size_t left = frames;

            while (left > 0 && ret == 0) {
                const size_t n = left < OUT_PERIOD_SIZE ? left : OUT_PERIOD_SIZE;

                stereo_spk_process(&out->spk_dsp, src, out->spk_buf, n);
                ret = pcm_write(out->pcm, out->spk_buf, n * OUT_CHANNELS * sizeof(int16_t));
                src += n * OUT_CHANNELS;
                left -= n;
            }
        } else if (out->active_route == OUT_ROUTE_SPEAKER ||
                   out->active_route == OUT_ROUTE_PIEZO_SPEAKER ||
                   out->active_route == OUT_ROUTE_SPEAKER_AND_PIEZO) {
            /* The loudspeaker is fed from one SLIMbus slot (SLIM RX1) while the stream and the
             * back end are stereo; the vendor kernel made the back end mono there so that the
             * DSP mixed left and right. Here the mix is done before the write, in both
             * channels: the loudspeaker plays (L + R) / 2 whichever channel reaches the slot. */
            const int16_t *src = (const int16_t *)buffer;
            size_t left = frames;

            while (left > 0 && ret == 0) {
                const size_t n = left < OUT_PERIOD_SIZE ? left : OUT_PERIOD_SIZE;

                mono_spk_mix(src, out->spk_buf, n);
                ret = pcm_write(out->pcm, out->spk_buf, n * OUT_CHANNELS * sizeof(int16_t));
                src += n * OUT_CHANNELS;
                left -= n;
            }
        } else {
            ret = pcm_write(out->pcm, buffer, bytes);
        }
        if (ret != 0) {
            if (out->error_count++ % 100 == 0)
                ALOGE("pcm_write failed (%d): %s", ret, pcm_get_error(out->pcm));
        } else {
            out->error_count = 0;
        }
    }
    /* Dropped data still counts so that the position keeps advancing. */
    out->frames_written += frames;
    pthread_mutex_unlock(&out->lock);

    if (ret != 0) {
        /* Close, reset the route and consume the buffer in real time so the
         * framework does not spin. The next write retries. */
        out_standby(&stream->common);
        usleep((useconds_t)(frames * 1000000ULL / OUT_SAMPLE_RATE));
    }
    return bytes;
}

/* out->lock held */
static uint64_t out_position_locked(struct ef60_stream_out *out, struct timespec *timestamp)
{
    uint64_t position = out->frames_written;
    unsigned int avail = 0;
    bool have_time = false;

    if (out->pcm && pcm_get_htimestamp(out->pcm, &avail, timestamp) == 0) {
        const unsigned int buffer = pcm_get_buffer_size(out->pcm);
        const uint64_t queued = avail < buffer ? buffer - avail : 0;
        position = position > queued ? position - queued : 0;
        have_time = true;
    }
    if (!have_time)
        clock_gettime(CLOCK_MONOTONIC, timestamp);

    if (position < out->last_position)
        position = out->last_position;
    out->last_position = position;
    return position;
}

static int out_get_render_position(const struct audio_stream_out *stream, uint32_t *dsp_frames)
{
    struct ef60_stream_out *out = (struct ef60_stream_out *)stream;
    struct timespec ts;

    pthread_mutex_lock(&out->lock);
    *dsp_frames = (uint32_t)out_position_locked(out, &ts);
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int out_get_presentation_position(const struct audio_stream_out *stream,
                                         uint64_t *frames, struct timespec *timestamp)
{
    struct ef60_stream_out *out = (struct ef60_stream_out *)stream;

    pthread_mutex_lock(&out->lock);
    *frames = out_position_locked(out, timestamp);
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int out_add_audio_effect(const struct audio_stream *stream __unused,
                                effect_handle_t effect __unused)
{
    return 0;
}

static int out_remove_audio_effect(const struct audio_stream *stream __unused,
                                   effect_handle_t effect __unused)
{
    return 0;
}

static int out_get_next_write_timestamp(const struct audio_stream_out *stream __unused,
                                        int64_t *timestamp)
{
    *timestamp = 0;
    return -EINVAL;
}

static void out_update_source_metadata(struct audio_stream_out *stream __unused,
                                       const struct source_metadata *source_metadata __unused)
{
}

/* ------------------------------------------------------------------ */
/* audio_stream_in: handset or headset microphone on PCM device 1      */
/* ------------------------------------------------------------------ */

/* adev->lock and in->lock held */
static void in_do_standby(struct ef60_audio_device *adev, struct ef60_stream_in *in)
{
    if (in->pcm) {
        pcm_close(in->pcm);
        in->pcm = NULL;
    }

    if (in->route_active) {
        /* Only the capture controls: the playback route may be in use. */
        if (adev->voice_active)
            mic_route_keep(adev->voice_active_mic, true);
        mic_route_apply(adev->mixer, in->active_mic, false);
        route_keep_count = 0;
        adev_mixer_put(adev);
        in->route_active = false;
        ALOGI("input standby (%s route reset)", mic_name(in->active_mic));
        voice_fixup(adev);
    }
}

/* Changes the input device; an active stream is put into standby so that
 * the next read reopens the PCM with the new microphone. */
static void in_select_device(struct ef60_stream_in *in, audio_devices_t device)
{
    struct ef60_audio_device *adev = in->adev;
    const enum in_mic mic = in_mic_for_device(device);

    if (device == AUDIO_DEVICE_NONE)
        return;

    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&in->lock);
    if (in->device != device) {
        ALOGI("input device 0x%x -> 0x%x (%s)", in->device, device, mic_name(mic));
        in->device = device;
        in->mic = mic;
        if (in->route_active && mic != in->active_mic)
            in_do_standby(adev, in);
    }
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_unlock(&adev->lock);
}

/* adev->lock and in->lock held */
static int in_start(struct ef60_audio_device *adev, struct ef60_stream_in *in)
{
    struct pcm_config config = {
        .channels = IN_PCM_CHANNELS,
        .rate = IN_SAMPLE_RATE,
        .period_size = IN_PERIOD_SIZE,
        .period_count = IN_PERIOD_COUNT,
        .format = PCM_FORMAT_S16_LE,
        /* thresholds left at 0: tinyalsa defaults, as used by tinycap */
    };
    struct mixer *mixer = adev_mixer_get(adev);

    if (!mixer) {
        if (in->error_count++ % 100 == 0)
            ALOGE("capture: cannot open mixer of card %u", adev->card);
        return -ENODEV;
    }
    in->route_active = true;

    /* The route must be in place before the PCM is opened. */
    in->active_mic = in->mic;
    mic_route_apply(mixer, in->active_mic, true);

    in->pcm = pcm_open(adev->card, adev->capture_device, PCM_IN, &config);
    if (!in->pcm || !pcm_is_ready(in->pcm)) {
        if (in->error_count++ % 100 == 0)
            ALOGE("cannot open capture PCM %u,%u: %s", adev->card, adev->capture_device,
                  in->pcm ? pcm_get_error(in->pcm) : "no memory");
        in_do_standby(adev, in);
        return -EIO;
    }

    ALOGI("input started: card %u device %u, %s (device 0x%x), %s",
          adev->card, adev->capture_device, mic_name(in->active_mic), in->device,
          in->channel_mask == AUDIO_CHANNEL_IN_MONO ? "mono (left channel)" : "stereo");
    voice_fixup(adev);
    return 0;
}

static uint32_t in_get_sample_rate(const struct audio_stream *stream __unused)
{
    return IN_SAMPLE_RATE;
}

static int in_set_sample_rate(struct audio_stream *stream __unused, uint32_t rate __unused)
{
    return -ENOSYS;
}

static size_t in_get_buffer_size(const struct audio_stream *stream)
{
    return IN_PERIOD_SIZE *
           audio_stream_in_frame_size((const struct audio_stream_in *)stream);
}

static audio_channel_mask_t in_get_channels(const struct audio_stream *stream)
{
    return ((const struct ef60_stream_in *)stream)->channel_mask;
}

static audio_format_t in_get_format(const struct audio_stream *stream __unused)
{
    return IN_FORMAT;
}

static int in_set_format(struct audio_stream *stream __unused, audio_format_t format __unused)
{
    return -ENOSYS;
}

static int in_standby(struct audio_stream *stream)
{
    struct ef60_stream_in *in = (struct ef60_stream_in *)stream;
    struct ef60_audio_device *adev = in->adev;

    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&in->lock);
    in_do_standby(adev, in);
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int in_dump(const struct audio_stream *stream, int fd)
{
    struct ef60_stream_in *in = (struct ef60_stream_in *)stream;

    pthread_mutex_lock(&in->lock);
    dprintf(fd, "  ef60 primary input: handle %d, device 0x%x (%s), %s, %s, frames read %" PRIu64
            ", silence fallback reads %u, consecutive errors %u\n",
            in->handle, in->device, mic_name(in->mic),
            in->pcm ? "active" : "standby",
            in->channel_mask == AUDIO_CHANNEL_IN_MONO ? "mono" : "stereo",
            in->frames_read, in->fallback_reads, in->error_count);
    pthread_mutex_unlock(&in->lock);
    return 0;
}

static int in_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    struct ef60_stream_in *in = (struct ef60_stream_in *)stream;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    char value[32];

    /* "routing" selects the microphone; "input_source" is accepted and ignored. */
    ALOGV("in_set_parameters: %s", kvpairs);
    if (!parms)
        return 0;
    if (str_parms_get_str(parms, AUDIO_PARAMETER_STREAM_ROUTING, value, sizeof(value)) >= 0) {
        /* Input devices have bit 31 set; the framework prints them as a
         * signed int, so parse wide and truncate. */
        in_select_device(in, (audio_devices_t)(uint32_t)strtoll(value, NULL, 0));
    }
    str_parms_destroy(parms);
    return 0;
}

static char *in_get_parameters(const struct audio_stream *stream __unused,
                               const char *keys __unused)
{
    return strdup("");
}

static int in_set_gain(struct audio_stream_in *stream __unused, float gain __unused)
{
    return 0;
}

/* in->lock held, in->pcm open. Returns 0 or a negative error. */
static int in_read_pcm(struct ef60_stream_in *in, void *buffer, size_t frames)
{
    if (in->channel_mask != AUDIO_CHANNEL_IN_MONO)
        return pcm_read(in->pcm, buffer, frames * IN_PCM_CHANNELS * sizeof(int16_t));

    /* Mono: both PCM channels carry the same microphone, keep the left one. */
    int16_t *dst = buffer;
    while (frames > 0) {
        const size_t chunk = frames < IN_PERIOD_SIZE ? frames : IN_PERIOD_SIZE;
        int ret = pcm_read(in->pcm, in->stereo_buf, chunk * IN_PCM_CHANNELS * sizeof(int16_t));

        if (ret != 0)
            return ret;
        for (size_t i = 0; i < chunk; i++)
            dst[i] = in->stereo_buf[i * IN_PCM_CHANNELS];
        dst += chunk;
        frames -= chunk;
    }
    return 0;
}

static ssize_t in_read(struct audio_stream_in *stream, void *buffer, size_t bytes)
{
    struct ef60_stream_in *in = (struct ef60_stream_in *)stream;
    struct ef60_audio_device *adev = in->adev;
    const size_t frames = bytes / audio_stream_in_frame_size(stream);
    bool muted;
    int ret = 0;

    pthread_mutex_lock(&adev->lock);
    pthread_mutex_lock(&in->lock);
    muted = adev->mic_mute;
    if (!in->pcm)
        ret = in_start(adev, in);
    pthread_mutex_unlock(&adev->lock);

    if (ret == 0) {
        ret = in_read_pcm(in, buffer, frames);
        if (ret != 0) {
            if (in->error_count++ % 100 == 0)
                ALOGE("pcm_read failed (%d): %s", ret, pcm_get_error(in->pcm));
        } else {
            in->error_count = 0;
        }
    }
    if (ret != 0)
        in->fallback_reads++;
    in->frames_read += frames;
    pthread_mutex_unlock(&in->lock);

    if (ret != 0) {
        /* Fallback: close, reset the capture route, and hand out silence in
         * real time so that the client neither spins nor fails. The next
         * read retries. */
        in_standby(&stream->common);
        memset(buffer, 0, bytes);
        usleep((useconds_t)(frames * 1000000ULL / IN_SAMPLE_RATE));
    } else if (muted) {
        memset(buffer, 0, bytes);
    }
    return bytes;
}

static uint32_t in_get_input_frames_lost(struct audio_stream_in *stream __unused)
{
    return 0;
}

static int in_add_audio_effect(const struct audio_stream *stream __unused,
                               effect_handle_t effect __unused)
{
    return 0;
}

static int in_remove_audio_effect(const struct audio_stream *stream __unused,
                                  effect_handle_t effect __unused)
{
    return 0;
}

static void in_update_sink_metadata(struct audio_stream_in *stream __unused,
                                    const struct sink_metadata *sink_metadata __unused)
{
}

static bool in_config_supported(const struct audio_config *config)
{
    return config->sample_rate == IN_SAMPLE_RATE &&
           (config->channel_mask == AUDIO_CHANNEL_IN_MONO ||
            config->channel_mask == AUDIO_CHANNEL_IN_STEREO) &&
           config->format == IN_FORMAT;
}

/* ------------------------------------------------------------------ */
/* audio_hw_device                                                     */
/* ------------------------------------------------------------------ */

static int adev_open_output_stream(struct audio_hw_device *dev,
                                   audio_io_handle_t handle,
                                   audio_devices_t devices,
                                   audio_output_flags_t flags __unused,
                                   struct audio_config *config,
                                   struct audio_stream_out **stream_out,
                                   const char *address __unused)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)dev;
    struct ef60_stream_out *out;

    *stream_out = NULL;

    if ((config->sample_rate != 0 && config->sample_rate != OUT_SAMPLE_RATE) ||
        (config->channel_mask != AUDIO_CHANNEL_NONE && config->channel_mask != OUT_CHANNEL_MASK) ||
        (config->format != AUDIO_FORMAT_DEFAULT && config->format != OUT_FORMAT)) {
        ALOGW("open_output_stream: unsupported config %u Hz, mask 0x%x, format 0x%x",
              config->sample_rate, config->channel_mask, config->format);
        config->sample_rate = OUT_SAMPLE_RATE;
        config->channel_mask = OUT_CHANNEL_MASK;
        config->format = OUT_FORMAT;
        return -EINVAL;
    }
    config->sample_rate = OUT_SAMPLE_RATE;
    config->channel_mask = OUT_CHANNEL_MASK;
    config->format = OUT_FORMAT;

    out = calloc(1, sizeof(*out));
    if (!out)
        return -ENOMEM;

    out->stream.common.get_sample_rate = out_get_sample_rate;
    out->stream.common.set_sample_rate = out_set_sample_rate;
    out->stream.common.get_buffer_size = out_get_buffer_size;
    out->stream.common.get_channels = out_get_channels;
    out->stream.common.get_format = out_get_format;
    out->stream.common.set_format = out_set_format;
    out->stream.common.standby = out_standby;
    out->stream.common.dump = out_dump;
    out->stream.common.set_parameters = out_set_parameters;
    out->stream.common.get_parameters = out_get_parameters;
    out->stream.common.add_audio_effect = out_add_audio_effect;
    out->stream.common.remove_audio_effect = out_remove_audio_effect;
    out->stream.get_latency = out_get_latency;
    out->stream.set_volume = out_set_volume;
    out->stream.write = out_write;
    out->stream.get_render_position = out_get_render_position;
    out->stream.get_next_write_timestamp = out_get_next_write_timestamp;
    out->stream.get_presentation_position = out_get_presentation_position;
    out->stream.update_source_metadata = out_update_source_metadata;

    pthread_mutex_init(&out->lock, NULL);
    out->adev = adev;
    out->handle = handle;
    out->device = devices != AUDIO_DEVICE_NONE ? devices : AUDIO_DEVICE_OUT_SPEAKER;
    out->route = out_route_for_devices(out->device);
    out->active_route = out->route;

    pthread_mutex_lock(&adev->lock);
    if (adev->out)
        ALOGW("open_output_stream: a primary output is already open, replacing it for routing");
    adev->out = out;
    pthread_mutex_unlock(&adev->lock);

    ALOGI("open_output_stream: handle %d, device 0x%x (%s)", handle, out->device,
          route_name(out->route));
    *stream_out = &out->stream;
    return 0;
}

static void adev_close_output_stream(struct audio_hw_device *dev,
                                     struct audio_stream_out *stream)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)dev;
    struct ef60_stream_out *out = (struct ef60_stream_out *)stream;

    out_standby(&stream->common);

    pthread_mutex_lock(&adev->lock);
    if (adev->out == out) {
        adev->out = NULL;
        adev->out_patch = AUDIO_PATCH_HANDLE_NONE;
    }
    pthread_mutex_unlock(&adev->lock);

    pthread_mutex_destroy(&out->lock);
    free(out);
}

/* adev->lock held: the SCO port rate changed, restart what runs on it so that
 * the port starts again with the new rate. */
static void bt_sco_restart_users(struct ef60_audio_device *adev)
{
    struct ef60_stream_out *out = adev->out;
    struct ef60_stream_in *in = adev->in;

    if (out) {
        pthread_mutex_lock(&out->lock);
        if (out->route_active && out->active_route == OUT_ROUTE_BT_SCO)
            out_do_standby(adev, out);
        pthread_mutex_unlock(&out->lock);
    }
    if (in) {
        pthread_mutex_lock(&in->lock);
        if (in->route_active && in->active_mic == IN_MIC_BT_SCO)
            in_do_standby(adev, in);
        pthread_mutex_unlock(&in->lock);
    }
    if (adev->voice_active && (adev->voice_active_route == OUT_ROUTE_BT_SCO ||
                               adev->voice_active_mic == IN_MIC_BT_SCO)) {
        voice_stop(adev);
        voice_start(adev);
    }
}

static int adev_set_parameters(struct audio_hw_device *dev, const char *kvpairs)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)dev;
    struct str_parms *parms = str_parms_create_str(kvpairs);
    char value[32];

    ALOGV("adev_set_parameters: %s", kvpairs);
    if (!parms)
        return 0;
    /* Bluetooth stack: wide band speech (mSBC) on the SCO link or not. */
    if (str_parms_get_str(parms, AUDIO_PARAMETER_KEY_BT_SCO_WB, value, sizeof(value)) >= 0) {
        const bool wbs = strcmp(value, AUDIO_PARAMETER_VALUE_ON) == 0;

        pthread_mutex_lock(&adev->lock);
        if (wbs != bt_sco_wbs) {
            ALOGI("bluetooth sco: %s band speech", wbs ? "wide" : "narrow");
            bt_sco_wbs = wbs;
            bt_sco_restart_users(adev);
        }
        pthread_mutex_unlock(&adev->lock);
    }
    /* Settings > Sound > Stereo speaker: takes effect at once (an active stream restarts with
     * the other route) and is kept for the next start. */
    if (str_parms_get_str(parms, PARAM_STEREO_SPK, value, sizeof(value)) >= 0) {
        const bool on = strcmp(value, "1") == 0 || strcmp(value, AUDIO_PARAMETER_VALUE_ON) == 0;

        pthread_mutex_lock(&adev->lock);
        if (on != adev->stereo_spk) {
            ALOGI("stereo speaker %s", on ? "on" : "off");
            adev->stereo_spk = on;
            if (property_set(PROP_STEREO_SPK, on ? "1" : "0") != 0)
                ALOGE("cannot set %s", PROP_STEREO_SPK);
            out_recheck_route(adev);
        }
        pthread_mutex_unlock(&adev->lock);
    }
    /* Sound case (stock platform_set_audio_parameters()): the value is kept and, for the three
     * known ones, the playback route is selected again; an unknown value is kept as 0 and
     * nothing else is done. */
    if (str_parms_get_str(parms, PARAM_PIEZO_SPK, value, sizeof(value)) >= 0) {
        int piezo = 0;

        if (strcmp(value, PIEZO_SPK_VALUE_PIEZO) == 0)
            piezo = PIEZO_SPK_PIEZO;
        else if (strcmp(value, PIEZO_SPK_VALUE_BOTH) == 0)
            piezo = PIEZO_SPK_BOTH;
        else if (strcmp(value, PIEZO_SPK_VALUE_SPEAKER) == 0)
            piezo = PIEZO_SPK_SPEAKER;

        pthread_mutex_lock(&adev->lock);
        if (piezo != adev->piezo_spk)
            ALOGI("piezo_spk %s (%d)", value, piezo);
        adev->piezo_spk = piezo;
        if (piezo)
            out_recheck_route(adev);
        pthread_mutex_unlock(&adev->lock);
    }
    dynvib_set_parameters(parms);
    str_parms_destroy(parms);
    return 0;
}

static char *adev_get_parameters(const struct audio_hw_device *dev, const char *keys)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)dev;
    struct str_parms *query = str_parms_create_str(keys);
    struct str_parms *reply = str_parms_create();
    char *str = NULL;

    if (query && reply) {
        if (str_parms_has_key(query, PARAM_STEREO_SPK)) {
            pthread_mutex_lock(&adev->lock);
            str_parms_add_int(reply, PARAM_STEREO_SPK, adev->stereo_spk);
            pthread_mutex_unlock(&adev->lock);
        }
        /* stock platform_get_audio_parameters(): the value's name, empty for 0 */
        if (str_parms_has_key(query, PARAM_PIEZO_SPK)) {
            int piezo;

            pthread_mutex_lock(&adev->lock);
            piezo = adev->piezo_spk;
            pthread_mutex_unlock(&adev->lock);
            str_parms_add_str(reply, PARAM_PIEZO_SPK,
                              (piezo & PIEZO_SPK_PIEZO) ? PIEZO_SPK_VALUE_PIEZO :
                              (piezo & PIEZO_SPK_BOTH) ? PIEZO_SPK_VALUE_BOTH :
                              (piezo & PIEZO_SPK_SPEAKER) ? PIEZO_SPK_VALUE_SPEAKER : "");
        }
        dynvib_get_parameters(query, reply);
        str = str_parms_to_str(reply);
    }
    if (query)
        str_parms_destroy(query);
    if (reply)
        str_parms_destroy(reply);
    return str ? str : strdup("");
}

static int adev_init_check(const struct audio_hw_device *dev __unused)
{
    return 0;
}

static int adev_set_voice_volume(struct audio_hw_device *dev __unused, float volume)
{
    /* Not implemented yet: the call plays at the fixed gain of the route. */
    ALOGV("set_voice_volume %f (fixed gain)", volume);
    return 0;
}

static int adev_set_master_volume(struct audio_hw_device *dev __unused, float volume __unused)
{
    return -ENOSYS;
}

static int adev_get_master_volume(struct audio_hw_device *dev __unused, float *volume __unused)
{
    return -ENOSYS;
}

static int adev_set_master_mute(struct audio_hw_device *dev __unused, bool muted __unused)
{
    return -ENOSYS;
}

static int adev_get_master_mute(struct audio_hw_device *dev __unused, bool *muted __unused)
{
    return -ENOSYS;
}

static int adev_set_mode(struct audio_hw_device *dev, audio_mode_t mode)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)dev;

    pthread_mutex_lock(&adev->lock);
    if (mode != adev->mode)
        ALOGI("mode %d -> %d", adev->mode, mode);
    adev->mode = mode;
    /* ringtone, call, VoIP: no vibration from audio (also for the Bluetooth output) */
    dynvib_set_busy(mode != AUDIO_MODE_NORMAL);
    /* stereo speaker: media gives the receiver back before a call takes it */
    out_recheck_route(adev);
    if (mode == AUDIO_MODE_IN_CALL)
        voice_start(adev);
    else
        voice_stop(adev);
    out_recheck_route(adev);
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int adev_set_mic_mute(struct audio_hw_device *dev, bool state)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)dev;

    pthread_mutex_lock(&adev->lock);
    adev->mic_mute = state;
    /* during a call: DSP uplink mute and decimator gain down, or back */
    voice_fixup(adev);
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int adev_get_mic_mute(const struct audio_hw_device *dev, bool *state)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)dev;

    pthread_mutex_lock(&adev->lock);
    *state = adev->mic_mute;
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static size_t adev_get_input_buffer_size(const struct audio_hw_device *dev __unused,
                                         const struct audio_config *config)
{
    if (!in_config_supported(config))
        return 0;
    return (size_t)IN_PERIOD_SIZE *
           audio_channel_count_from_in_mask(config->channel_mask) *
           audio_bytes_per_sample(config->format);
}

static int adev_open_input_stream(struct audio_hw_device *dev,
                                  audio_io_handle_t handle,
                                  audio_devices_t devices,
                                  struct audio_config *config,
                                  struct audio_stream_in **stream_in,
                                  audio_input_flags_t flags __unused,
                                  const char *address __unused,
                                  audio_source_t source __unused)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)dev;
    struct ef60_stream_in *in;

    *stream_in = NULL;

    if (config->sample_rate == 0)
        config->sample_rate = IN_SAMPLE_RATE;
    if (config->channel_mask == AUDIO_CHANNEL_NONE)
        config->channel_mask = AUDIO_CHANNEL_IN_MONO;
    if (config->format == AUDIO_FORMAT_DEFAULT)
        config->format = IN_FORMAT;
    if (!in_config_supported(config)) {
        ALOGW("open_input_stream: unsupported config %u Hz, mask 0x%x, format 0x%x",
              config->sample_rate, config->channel_mask, config->format);
        /* Suggest the closest supported config; the framework resamples. */
        config->sample_rate = IN_SAMPLE_RATE;
        if (config->channel_mask != AUDIO_CHANNEL_IN_STEREO)
            config->channel_mask = AUDIO_CHANNEL_IN_MONO;
        config->format = IN_FORMAT;
        return -EINVAL;
    }

    in = calloc(1, sizeof(*in));
    if (!in)
        return -ENOMEM;

    in->stream.common.get_sample_rate = in_get_sample_rate;
    in->stream.common.set_sample_rate = in_set_sample_rate;
    in->stream.common.get_buffer_size = in_get_buffer_size;
    in->stream.common.get_channels = in_get_channels;
    in->stream.common.get_format = in_get_format;
    in->stream.common.set_format = in_set_format;
    in->stream.common.standby = in_standby;
    in->stream.common.dump = in_dump;
    in->stream.common.set_parameters = in_set_parameters;
    in->stream.common.get_parameters = in_get_parameters;
    in->stream.common.add_audio_effect = in_add_audio_effect;
    in->stream.common.remove_audio_effect = in_remove_audio_effect;
    in->stream.set_gain = in_set_gain;
    in->stream.read = in_read;
    in->stream.get_input_frames_lost = in_get_input_frames_lost;
    in->stream.update_sink_metadata = in_update_sink_metadata;

    pthread_mutex_init(&in->lock, NULL);
    in->adev = adev;
    in->handle = handle;
    in->channel_mask = config->channel_mask;
    in->device = devices != AUDIO_DEVICE_NONE ? devices : AUDIO_DEVICE_IN_BUILTIN_MIC;
    in->mic = in_mic_for_device(in->device);
    in->active_mic = in->mic;

    pthread_mutex_lock(&adev->lock);
    if (adev->in)
        ALOGW("open_input_stream: a primary input is already open, replacing it for routing");
    adev->in = in;
    pthread_mutex_unlock(&adev->lock);

    ALOGI("open_input_stream: handle %d, %u Hz, mask 0x%x, device 0x%x (%s)",
          handle, IN_SAMPLE_RATE, in->channel_mask, in->device, mic_name(in->mic));
    *stream_in = &in->stream;
    return 0;
}

static void adev_close_input_stream(struct audio_hw_device *dev,
                                    struct audio_stream_in *stream)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)dev;
    struct ef60_stream_in *in = (struct ef60_stream_in *)stream;

    in_standby(&stream->common);

    pthread_mutex_lock(&adev->lock);
    if (adev->in == in)
        adev->in = NULL;
    pthread_mutex_unlock(&adev->lock);

    pthread_mutex_destroy(&in->lock);
    free(in);
}

/* Audio patches (device API 3.0).
 * "mix -> device(s)" selects the output route of the primary output,
 * "device -> mix" selects the microphone of the primary input. */
static int adev_create_audio_patch(struct audio_hw_device *dev,
                                   unsigned int num_sources,
                                   const struct audio_port_config *sources,
                                   unsigned int num_sinks,
                                   const struct audio_port_config *sinks,
                                   audio_patch_handle_t *handle)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)dev;
    struct ef60_stream_out *out = NULL;
    struct ef60_stream_in *in = NULL;
    audio_devices_t device = AUDIO_DEVICE_NONE;
    enum out_route route = OUT_ROUTE_SPEAKER;
    const bool is_output = num_sources >= 1 && num_sinks >= 1 &&
                           sources[0].type == AUDIO_PORT_TYPE_MIX &&
                           sinks[0].type == AUDIO_PORT_TYPE_DEVICE;
    const bool is_input = num_sources >= 1 && num_sinks >= 1 &&
                          sources[0].type == AUDIO_PORT_TYPE_DEVICE &&
                          sinks[0].type == AUDIO_PORT_TYPE_MIX;
    /* voice call: telephony RX -> earpiece/speaker/headset, mic -> telephony TX */
    const bool is_voice_rx = num_sources >= 1 && num_sinks >= 1 &&
                             sources[0].type == AUDIO_PORT_TYPE_DEVICE &&
                             sources[0].ext.device.type == AUDIO_DEVICE_IN_TELEPHONY_RX &&
                             sinks[0].type == AUDIO_PORT_TYPE_DEVICE;
    const bool is_voice_tx = num_sources >= 1 && num_sinks >= 1 &&
                             sources[0].type == AUDIO_PORT_TYPE_DEVICE &&
                             sinks[0].type == AUDIO_PORT_TYPE_DEVICE &&
                             sinks[0].ext.device.type == AUDIO_DEVICE_OUT_TELEPHONY_TX;

    if (!handle || num_sources < 1 || num_sinks < 1)
        return -EINVAL;

    if (is_voice_rx || is_voice_tx) {
        pthread_mutex_lock(&adev->lock);
        if (*handle == AUDIO_PATCH_HANDLE_NONE) {
            if (++adev->next_patch_handle <= AUDIO_PATCH_HANDLE_NONE)
                adev->next_patch_handle = 1;
            *handle = adev->next_patch_handle;
        }
        if (is_voice_rx) {
            route = out_route_for_sinks(num_sinks, sinks, &device);
            ALOGI("create_audio_patch: handle %d, voice downlink -> device 0x%x, %s route",
                  *handle, device, route_name(route));
            voice_select(adev, route, adev->voice_mic);
        } else {
            const enum in_mic mic = in_mic_for_device(sources[0].ext.device.type);

            ALOGI("create_audio_patch: handle %d, voice uplink <- device 0x%x (%s)",
                  *handle, sources[0].ext.device.type, mic_name(mic));
            voice_select(adev, adev->voice_route, mic);
        }
        pthread_mutex_unlock(&adev->lock);
        return 0;
    }

    if (is_output) {
        route = out_route_for_sinks(num_sinks, sinks, &device);
    } else if (is_input) {
        device = sources[0].ext.device.type;
    }

    pthread_mutex_lock(&adev->lock);
    if (*handle == AUDIO_PATCH_HANDLE_NONE) {
        if (++adev->next_patch_handle <= AUDIO_PATCH_HANDLE_NONE)
            adev->next_patch_handle = 1;
        *handle = adev->next_patch_handle;
    }
    if (is_output) {
        out = adev->out;
        if (out) {
            if (out->handle != sources[0].ext.mix.handle)
                ALOGW("create_audio_patch: mix handle %d is not the primary output (%d)",
                      sources[0].ext.mix.handle, out->handle);
            adev->out_patch = *handle;
        }
    } else if (is_input) {
        in = adev->in;
        if (in && in->handle != sinks[0].ext.mix.handle)
            ALOGW("create_audio_patch: mix handle %d is not the primary input (%d)",
                  sinks[0].ext.mix.handle, in->handle);
    }
    pthread_mutex_unlock(&adev->lock);

    if (is_output)
        ALOGI("create_audio_patch: handle %d, output, %u sink(s), device 0x%x, %s route",
              *handle, num_sinks, device, route_name(route));
    else if (is_input)
        ALOGI("create_audio_patch: handle %d, input, device 0x%x (%s)", *handle, device,
              mic_name(in_mic_for_device(device)));
    else
        ALOGI("create_audio_patch: handle %d, unsupported patch type (ignored)", *handle);

    /* The framework serializes patch calls against closing the streams. */
    if (out)
        out_select_route(out, device, route);
    if (in)
        in_select_device(in, device);
    return 0;
}

static int adev_release_audio_patch(struct audio_hw_device *dev, audio_patch_handle_t handle)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)dev;
    struct ef60_stream_out *out = NULL;

    pthread_mutex_lock(&adev->lock);
    if (handle != AUDIO_PATCH_HANDLE_NONE && handle == adev->out_patch) {
        adev->out_patch = AUDIO_PATCH_HANDLE_NONE;
        out = adev->out;
    }
    pthread_mutex_unlock(&adev->lock);

    ALOGI("release_audio_patch: handle %d%s", handle, out ? " (output)" : "");
    /* Output no longer routed anywhere: close the PCM and reset the route.
     * The selected device is kept, a later write reopens with it. */
    if (out)
        out_standby(&out->stream.common);
    return 0;
}

static int adev_get_audio_port(struct audio_hw_device *dev __unused,
                               struct audio_port *port __unused)
{
    return -ENOSYS;
}

static int adev_set_audio_port_config(struct audio_hw_device *dev __unused,
                                      const struct audio_port_config *config __unused)
{
    /* No hardware gain controllers are declared. */
    return 0;
}

static int adev_dump(const audio_hw_device_t *device, int fd)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)device;
    struct ef60_stream_out *out;
    struct ef60_stream_in *in;

    pthread_mutex_lock(&adev->lock);
    dprintf(fd, "ef60 audio HAL: card %u, playback device %u, capture device %u, mode %d, "
            "mic mute %d, mixer %s (%u users), output patch %d\n",
            adev->card, adev->pcm_device, adev->capture_device, adev->mode, adev->mic_mute,
            adev->mixer ? "open" : "closed", adev->mixer_refs, adev->out_patch);
    dprintf(fd, "  voice: %s, PCM %u, route %s, %s\n",
            adev->voice_active ? "active" : "off", adev->voice_device,
            route_name(adev->voice_active ? adev->voice_active_route : adev->voice_route),
            mic_name(adev->voice_active ? adev->voice_active_mic : adev->voice_mic));
    dprintf(fd, "  bluetooth sco: %s\n", bt_sco_wbs ? "wide band (16 kHz)" : "narrow band (8 kHz)");
    out = adev->out;
    if (out)
        out_dump(&out->stream.common, fd);
    else
        dprintf(fd, "  no output stream open\n");
    in = adev->in;
    if (in)
        in_dump(&in->stream.common, fd);
    else
        dprintf(fd, "  no input stream open\n");
    pthread_mutex_unlock(&adev->lock);
    dynvib_dump(fd);
    return 0;
}

static int adev_close(hw_device_t *device)
{
    struct ef60_audio_device *adev = (struct ef60_audio_device *)device;

    pthread_mutex_lock(&adev->lock);
    voice_stop(adev);
    pthread_mutex_unlock(&adev->lock);
    dynvib_stop(DYNVIB_SRC_PRIMARY);
    if (adev->mixer)
        mixer_close(adev->mixer);
    pthread_mutex_destroy(&adev->lock);
    free(adev);
    return 0;
}

static int adev_open(const hw_module_t *module, const char *name, hw_device_t **device)
{
    struct ef60_audio_device *adev;

    if (strcmp(name, AUDIO_HARDWARE_INTERFACE) != 0)
        return -EINVAL;

    adev = calloc(1, sizeof(*adev));
    if (!adev)
        return -ENOMEM;

    adev->device.common.tag = HARDWARE_DEVICE_TAG;
    adev->device.common.version = AUDIO_DEVICE_API_VERSION_3_0;
    adev->device.common.module = (struct hw_module_t *)module;
    adev->device.common.close = adev_close;

    adev->device.init_check = adev_init_check;
    adev->device.set_voice_volume = adev_set_voice_volume;
    adev->device.set_master_volume = adev_set_master_volume;
    adev->device.get_master_volume = adev_get_master_volume;
    adev->device.set_master_mute = adev_set_master_mute;
    adev->device.get_master_mute = adev_get_master_mute;
    adev->device.set_mode = adev_set_mode;
    adev->device.set_mic_mute = adev_set_mic_mute;
    adev->device.get_mic_mute = adev_get_mic_mute;
    adev->device.set_parameters = adev_set_parameters;
    adev->device.get_parameters = adev_get_parameters;
    adev->device.get_input_buffer_size = adev_get_input_buffer_size;
    adev->device.open_output_stream = adev_open_output_stream;
    adev->device.close_output_stream = adev_close_output_stream;
    adev->device.open_input_stream = adev_open_input_stream;
    adev->device.close_input_stream = adev_close_input_stream;
    adev->device.dump = adev_dump;
    adev->device.create_audio_patch = adev_create_audio_patch;
    adev->device.release_audio_patch = adev_release_audio_patch;
    adev->device.get_audio_port = adev_get_audio_port;
    adev->device.set_audio_port_config = adev_set_audio_port_config;

    pthread_mutex_init(&adev->lock, NULL);
    adev->card = (unsigned int)property_get_int32(PROP_CARD, 0);
    adev->pcm_device = (unsigned int)property_get_int32(PROP_DEVICE, 0);
    adev->capture_device = (unsigned int)property_get_int32(PROP_CAPTURE_DEVICE, 1);
    adev->voice_device = (unsigned int)property_get_int32(PROP_VOICE_DEVICE, 4);
    adev->voice_route = OUT_ROUTE_EARPIECE;
    adev->voice_active_route = OUT_ROUTE_EARPIECE;
    adev->mode = AUDIO_MODE_NORMAL;
    adev->stereo_spk = property_get_bool(PROP_STEREO_SPK, false);
    adev->out_patch = AUDIO_PATCH_HANDLE_NONE;

    ALOGI("ef60 audio HAL opened: card %u, playback device %u, capture device %u",
          adev->card, adev->pcm_device, adev->capture_device);
    *device = &adev->device.common;
    return 0;
}

static struct hw_module_methods_t hal_module_methods = {
    .open = adev_open,
};

struct audio_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = AUDIO_HARDWARE_MODULE_ID,
        .name = "Pantech ef60 primary audio HAL",
        .author = "The LineageOS Project",
        .methods = &hal_module_methods,
    },
};
