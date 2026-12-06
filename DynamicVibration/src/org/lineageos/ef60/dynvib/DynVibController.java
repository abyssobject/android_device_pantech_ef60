/*
 * Dynamic vibration for the ef60: tells the audio HAL when it may turn the sound into vibration.
 *
 * The conversion itself is in the audio HAL (device/pantech/ef60/audio/dynvib.c); the HAL sees one
 * mix of everything that is played. This side keeps its level at 0 unless media is playing (so
 * that notification sounds or key clicks do not vibrate), and tells it the gain the media volume
 * applies to the samples, so that the vibration does not get weaker at a low volume. The Xperia
 * 5 V does the same from its MediaVibration app, AudioService and audio policy manager.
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
import android.util.Log;

import java.util.List;
import java.util.Locale;

public class DynVibController {
    private static final String TAG = "Ef60DynVib";

    static final String PREFS = "dynvib";
    static final String KEY_ENABLED = "enabled";
    static final String KEY_LEVEL = "level";
    static final int LEVEL_MIN = 1;
    static final int LEVEL_MAX = 3;
    static final int LEVEL_DEFAULT = 2;
    /** ms added to the delay the Bluetooth stack reports for its output */
    static final String KEY_BT_DELAY = "bt_delay";
    static final int BT_DELAY_MIN = -250;
    static final int BT_DELAY_MAX = 250;

    // audio HAL parameters (device/pantech/ef60/audio/dynvib.h)
    private static final String PARAM_SWITCH = "dynamic_vibration";
    private static final String PARAM_LEVEL = "dynamic_vibration_level";
    private static final String PARAM_GAIN = "dynamic_vibration_audio_gain";
    private static final String PARAM_BT_DELAY = "dynamic_vibration_bt_delay";
    private static final String PARAM_PATH = "dynamic_vibration_path";

    private static final String ACTION_VOLUME_CHANGED = "android.media.VOLUME_CHANGED_ACTION";
    private static final String ACTION_STREAM_DEVICES_CHANGED =
            "android.media.STREAM_DEVICES_CHANGED_ACTION";

    private static final AudioAttributes MEDIA = new AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_MEDIA).build();

    private final Context mContext;
    private final AudioManager mAudio;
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

    DynVibController(Context context) {
        mContext = context;
        mAudio = context.getSystemService(AudioManager.class);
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

    /** True if the audio HAL can drive the vibrator (asked while the switch is on). */
    boolean isPathAvailable() {
        String reply = mAudio.getParameters(PARAM_PATH);
        return reply != null && reply.contains(PARAM_PATH + "=1");
    }

    private boolean isEnabled() {
        return mPrefs.getBoolean(KEY_ENABLED, false);
    }

    private int level() {
        int level = mPrefs.getInt(KEY_LEVEL, LEVEL_DEFAULT);
        return Math.max(LEVEL_MIN, Math.min(LEVEL_MAX, level));
    }

    /** The switch or the level changed (or the process started). */
    private void update() {
        boolean enabled = isEnabled();
        if (enabled && !mListening) {
            mAudio.registerAudioPlaybackCallback(mPlaybackCallback, mHandler);
            IntentFilter filter = new IntentFilter();
            filter.addAction(ACTION_VOLUME_CHANGED);
            filter.addAction(ACTION_STREAM_DEVICES_CHANGED);
            filter.addAction(AudioManager.ACTION_HEADSET_PLUG);
            mContext.registerReceiver(mReceiver, filter, Context.RECEIVER_EXPORTED);
            mListening = true;
            mMediaPlaying = isMediaPlaying(mAudio.getActivePlaybackConfigurations());
            Log.i(TAG, "on, level " + level());
        } else if (!enabled && mListening) {
            mAudio.unregisterAudioPlaybackCallback(mPlaybackCallback);
            mContext.unregisterReceiver(mReceiver);
            mListening = false;
            mMediaPlaying = false;
            Log.i(TAG, "off");
        }
        push(true);
        if (enabled) {
            // asked after the switch reached the HAL: it opens the vibrator for this answer
            Log.i(TAG, "audio HAL can drive the vibrator: " + isPathAvailable());
        }
    }

    /**
     * Media: a started player with a media or game usage (or none given). Not SoundPool (UI
     * sounds), not notifications, ringtones, alarms, navigation or accessibility speech.
     */
    private static boolean isMediaPlaying(List<AudioPlaybackConfiguration> configs) {
        for (AudioPlaybackConfiguration config : configs) {
            if (config.getPlayerState() != AudioPlaybackConfiguration.PLAYER_STATE_STARTED) {
                continue;
            }
            if (config.getPlayerType() == AudioPlaybackConfiguration.PLAYER_TYPE_JAM_SOUNDPOOL) {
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
            if (isBluetooth(device)) {
                // With absolute volume the headset applies the volume and the samples are
                // sent at full scale; whether the connected device does that is not known
                // here. Without it the vibration gets weaker with the volume.
                return 1.0f;
            }
            int index = mAudio.getStreamVolume(AudioManager.STREAM_MUSIC);
            float db = mAudio.getStreamVolumeDb(AudioManager.STREAM_MUSIC, index, device);
            if (Float.isNaN(db) || db < -120.0f) {
                return 0.0f; // muted: the samples are zero, nothing to scale
            }
            return (float) Math.pow(10.0, Math.min(db, 0.0f) / 20.0);
        } catch (RuntimeException e) {
            Log.w(TAG, "media gain unknown: " + e);
            return 1.0f;
        }
    }

    private static boolean isBluetooth(int device) {
        return device == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP
                || device == AudioDeviceInfo.TYPE_BLE_HEADSET
                || device == AudioDeviceInfo.TYPE_BLE_SPEAKER
                || device == AudioDeviceInfo.TYPE_BLE_BROADCAST
                || device == AudioDeviceInfo.TYPE_HEARING_AID;
    }

    private int btDelay() {
        int ms = mPrefs.getInt(KEY_BT_DELAY, 0);
        return Math.max(BT_DELAY_MIN, Math.min(BT_DELAY_MAX, ms));
    }

    private void push(boolean always) {
        boolean enabled = isEnabled();
        int level = enabled && mMediaPlaying ? level() : 0;
        String params = PARAM_SWITCH + "=" + (enabled ? 1 : 0) + ";" + PARAM_LEVEL + "=" + level
                + ";" + PARAM_BT_DELAY + "=" + btDelay();
        if (level > 0) {
            params += ";" + PARAM_GAIN + "=" + String.format(Locale.US, "%.5f", mediaGain());
        }
        if (!always && params.equals(mLastSent)) {
            return;
        }
        mLastSent = params;
        mAudio.setParameters(params);
    }
}
