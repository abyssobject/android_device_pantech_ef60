/*
 * Dynamic RGB illumination for the ef60: tells the audio HAL when the home key LED may follow
 * the music, and with which look.
 *
 * The conversion is in the audio HAL (device/pantech/ef60/audio/musicled.c), which sees one mix
 * of everything that is played; the LED is driven by the lights HAL. This side keeps the HAL
 * switch off unless the feature is on (off by default), media is playing (no light for
 * notification sounds, ringtones or key clicks) and the battery saver is off, and passes the
 * gain of the media volume so that the light does not get dimmer with the volume.
 *
 * Independent of the dynamic vibration (DynVibController): its own switch, its own settings
 * file, its own listeners. The two only share the process and the audio HAL tap.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.dynvib;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.media.AudioAttributes;
import android.media.AudioDeviceAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.media.AudioPlaybackConfiguration;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.util.Log;

import java.util.List;
import java.util.Locale;

public class MusicLedController {
    private static final String TAG = "Ef60MusicLed";

    static final String PREFS = "musicled";
    static final String KEY_ENABLED = "led_enabled";
    /** off after the first installation and after a factory reset */
    static final boolean ENABLED_DEFAULT = false;
    /** "0" = RGB (the colour follows the music), "1" = one colour (list preference values) */
    static final String KEY_MODE = "led_mode";
    static final String MODE_DEFAULT = "0";
    /** the colour of the one colour mode, "RRGGBB" */
    static final String KEY_COLOUR = "led_colour";
    static final String COLOUR_DEFAULT = "00FFFF";
    /** highest LED value used, 25..255 (255 = what the notification light uses) */
    static final String KEY_BRIGHTNESS = "led_brightness";
    static final int BRIGHTNESS_MIN = 25;
    static final int BRIGHTNESS_MAX = 255;
    static final int BRIGHTNESS_DEFAULT = 255;

    // audio HAL parameters (device/pantech/ef60/audio/musicled.h)
    private static final String PARAM_ON = "dynamic_led";
    private static final String PARAM_MODE = "dynamic_led_mode";
    private static final String PARAM_COLOUR = "dynamic_led_colour";
    private static final String PARAM_BRIGHTNESS = "dynamic_led_brightness";
    private static final String PARAM_GAIN = "dynamic_vibration_audio_gain";
    private static final String PARAM_BT_DELAY = "dynamic_vibration_bt_delay";

    private static final String ACTION_VOLUME_CHANGED = "android.media.VOLUME_CHANGED_ACTION";
    private static final String ACTION_STREAM_DEVICES_CHANGED =
            "android.media.STREAM_DEVICES_CHANGED_ACTION";

    private static final AudioAttributes MEDIA = new AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_MEDIA).build();

    private final Context mContext;
    private final AudioManager mAudio;
    private final PowerManager mPower;
    private final SharedPreferences mPrefs;
    private final Handler mHandler = new Handler(Looper.getMainLooper());

    private boolean mListening;
    private boolean mMediaPlaying;
    private String mLastSent = "";

    private final AudioManager.AudioPlaybackCallback mPlaybackCallback =
            new AudioManager.AudioPlaybackCallback() {
        @Override
        public void onPlaybackConfigChanged(List<AudioPlaybackConfiguration> configs) {
            mMediaPlaying = isMediaPlaying(configs);
            // always sent again when something starts or stops: the audio HAL may have been
            // restarted since the last time and has forgotten everything
            push(true);
        }
    };

    private final BroadcastReceiver mReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            push(false);
        }
    };

    private final SharedPreferences.OnSharedPreferenceChangeListener mPrefsListener =
            (prefs, key) -> mHandler.post(this::update);

    MusicLedController(Context context) {
        mContext = context;
        mAudio = context.getSystemService(AudioManager.class);
        mPower = context.getSystemService(PowerManager.class);
        mPrefs = prefs(context);
    }

    static SharedPreferences prefs(Context context) {
        return context.createDeviceProtectedStorageContext()
                .getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    void start() {
        mPrefs.registerOnSharedPreferenceChangeListener(mPrefsListener);
        update();
    }

    private boolean isEnabled() {
        return mPrefs.getBoolean(KEY_ENABLED, ENABLED_DEFAULT);
    }

    /** The switch or a setting changed (or the process started). */
    private void update() {
        boolean enabled = isEnabled();
        if (enabled && !mListening) {
            mAudio.registerAudioPlaybackCallback(mPlaybackCallback, mHandler);
            IntentFilter filter = new IntentFilter();
            filter.addAction(ACTION_VOLUME_CHANGED);
            filter.addAction(ACTION_STREAM_DEVICES_CHANGED);
            filter.addAction(AudioManager.ACTION_HEADSET_PLUG);
            filter.addAction(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED);
            mContext.registerReceiver(mReceiver, filter, Context.RECEIVER_EXPORTED);
            mListening = true;
            mMediaPlaying = isMediaPlaying(mAudio.getActivePlaybackConfigurations());
            Log.i(TAG, "on");
        } else if (!enabled && mListening) {
            mAudio.unregisterAudioPlaybackCallback(mPlaybackCallback);
            mContext.unregisterReceiver(mReceiver);
            mListening = false;
            mMediaPlaying = false;
            Log.i(TAG, "off");
        } else if (!enabled && mLastSent.isEmpty()) {
            return;     // never on since the process started: the HAL is not told anything
        }
        push(true);
    }

    /**
     * Media: a started player with a media or game usage (or none given). Not SoundPool (UI
     * sounds), not notifications, ringtones, alarms, navigation or accessibility speech. The
     * same rule as the dynamic vibration.
     */
    private static boolean isMediaPlaying(List<AudioPlaybackConfiguration> configs) {
        for (AudioPlaybackConfiguration config : configs) {
            if (config.getPlayerState() != AudioPlaybackConfiguration.PLAYER_STATE_STARTED
                    || config.getPlayerType()
                            == AudioPlaybackConfiguration.PLAYER_TYPE_JAM_SOUNDPOOL) {
                continue;
            }
            int usage = config.getAudioAttributes().getUsage();
            if (usage == AudioAttributes.USAGE_MEDIA || usage == AudioAttributes.USAGE_GAME
                    || usage == AudioAttributes.USAGE_UNKNOWN) {
                return true;
            }
        }
        return false;
    }

    /** Linear gain of the media volume on the device media is played on now. */
    private float mediaGain() {
        int device = AudioDeviceInfo.TYPE_BUILTIN_SPEAKER;
        try {
            List<AudioDeviceAttributes> devices = mAudio.getDevicesForAttributes(MEDIA);
            if (!devices.isEmpty()) {
                device = devices.get(0).getType();
            }
            if (device == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP
                    || device == AudioDeviceInfo.TYPE_BLE_HEADSET
                    || device == AudioDeviceInfo.TYPE_BLE_SPEAKER
                    || device == AudioDeviceInfo.TYPE_BLE_BROADCAST
                    || device == AudioDeviceInfo.TYPE_HEARING_AID) {
                return 1.0f;    // absolute volume: the samples are sent at full scale
            }
            int index = mAudio.getStreamVolume(AudioManager.STREAM_MUSIC);
            float db = mAudio.getStreamVolumeDb(AudioManager.STREAM_MUSIC, index, device);
            if (Float.isNaN(db) || db < -120.0f) {
                return 0.0f;    // muted: the samples are zero, nothing to scale
            }
            return (float) Math.pow(10.0, Math.min(db, 0.0f) / 20.0);
        } catch (RuntimeException e) {
            Log.w(TAG, "media gain unknown: " + e);
            return 1.0f;
        }
    }

    private int colour() {
        try {
            return Integer.parseInt(mPrefs.getString(KEY_COLOUR, COLOUR_DEFAULT), 16) & 0xffffff;
        } catch (NumberFormatException e) {
            return Integer.parseInt(COLOUR_DEFAULT, 16);
        }
    }

    private void push(boolean always) {
        // the battery saver turns the light off (it is decoration), not the setting
        boolean on = isEnabled() && mMediaPlaying && !mPower.isPowerSaveMode();
        int brightness = Math.max(BRIGHTNESS_MIN, Math.min(BRIGHTNESS_MAX,
                mPrefs.getInt(KEY_BRIGHTNESS, BRIGHTNESS_DEFAULT)));
        String params = PARAM_ON + "=" + (on ? 1 : 0)
                + ";" + PARAM_MODE + "=" + ("1".equals(mPrefs.getString(KEY_MODE, MODE_DEFAULT))
                        ? 1 : 0)
                + ";" + PARAM_COLOUR + "=" + colour()
                + ";" + PARAM_BRIGHTNESS + "=" + brightness;
        if (on) {
            // the same values the dynamic vibration sends: the media gain, and its Bluetooth
            // offset setting (the light is delayed by it on Bluetooth outputs too)
            SharedPreferences dv = DynVibController.prefs(mContext);
            int bt = Math.max(DynVibController.BT_SYNC_MIN, Math.min(DynVibController.BT_SYNC_MAX,
                    dv.getInt(DynVibController.KEY_BT_SYNC, DynVibController.BT_SYNC_DEFAULT)));
            params += ";" + PARAM_GAIN + "=" + String.format(Locale.US, "%.5f", mediaGain())
                    + ";" + PARAM_BT_DELAY + "=" + bt;
        }
        if (always || !params.equals(mLastSent)) {
            mLastSent = params;
            mAudio.setParameters(params);
        }
    }
}
