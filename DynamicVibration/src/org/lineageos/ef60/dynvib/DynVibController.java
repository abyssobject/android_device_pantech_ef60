/*
 * Dynamic vibration for the ef60: tells the audio HAL when it may turn the sound into vibration
 * and at which level, as the Xperia 5 V MediaVibration app and its audio service do.
 *
 * The conversion itself is in the audio HAL (device/pantech/ef60/audio/dynvib.c); the HAL sees one
 * mix of everything that is played. This side:
 *  - keeps the level at 0 unless media is playing (no vibration for notification sounds or key
 *    clicks) and passes the gain of the media volume, so the vibration does not weaken with it;
 *  - picks the app the effect belongs to like the Xperia (AudioListener.getVibrationPackage): the
 *    foreground app if it plays, else the only playing app, else the last one if it still plays;
 *  - keeps one effect level 0..3 per app (the Xperia default for every app is 0) and shows it in
 *    the volume panel (SystemUI reads and sets it through DynVibPanelProvider).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.dynvib;

import android.app.ActivityManager;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.media.AudioAttributes;
import android.media.AudioDeviceAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.media.AudioPlaybackConfiguration;
import android.os.BatteryManager;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

public class DynVibController {
    private static final String TAG = "Ef60DynVib";

    static final String PREFS = "dynvib";
    static final String KEY_ENABLED = "enabled";
    /** the Xperia switch (Settings.System somc.media_vibration) is on by default */
    static final boolean ENABLED_DEFAULT = true;
    /** effect level per app, 0..3 as the Xperia media vibration stream; 0 for every app at first */
    private static final String KEY_APP_LEVEL_PREFIX = "app_level:";
    private static final String UID_KEY_PREFIX = "uid:";
    static final int LEVEL_MIN = 0;
    static final int LEVEL_MAX = 3;
    static final int LEVEL_DEFAULT = 0;
    /**
     * Synchronisation as on the Xperia (somc.media_vibration_bt_delay): the vibration is delayed
     * by this many ms on Bluetooth outputs, 0..500, 250 by default; the HAL uses it as it is.
     */
    static final String KEY_BT_SYNC = "bt_sync";
    static final int BT_SYNC_MIN = 0;
    static final int BT_SYNC_MAX = 500;
    static final int BT_SYNC_DEFAULT = 250;
    /** earlier settings, moved or dropped by migrate() */
    private static final String KEY_BT_DELAY_OLD = "bt_delay";
    private static final String KEY_LEVEL_OLD = "level";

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

    /** What the volume panel shows; read from binder threads by DynVibPanelProvider. */
    static final class PanelState {
        final boolean available;
        final String packageName;
        final String label;
        final int level;

        PanelState(boolean available, String packageName, String label, int level) {
            this.available = available;
            this.packageName = packageName;
            this.label = label;
            this.level = level;
        }
    }

    private final Context mContext;
    private final AudioManager mAudio;
    private final ActivityManager mActivityManager;
    private final PackageManager mPm;
    private final SharedPreferences mPrefs;
    private final Handler mHandler = new Handler(Looper.getMainLooper());

    private DynVibNotification mNotification;
    private boolean mListening;
    private final List<String> mPlaying = new ArrayList<>();
    private String mVibrationPackage;
    private boolean mTestActive;
    private boolean mPathAvailable;
    /** As the Xperia audio HAL (update_dvs_status): no vibration while charging wirelessly. */
    private boolean mWirelessCharging;
    private String mLastSent = "";
    private volatile PanelState mPanel = new PanelState(false, null, null, LEVEL_DEFAULT);

    private final AudioManager.AudioPlaybackCallback mPlaybackCallback =
            new AudioManager.AudioPlaybackCallback() {
        @Override
        public void onPlaybackConfigChanged(List<AudioPlaybackConfiguration> configs) {
            updatePlaying(configs);
            // always sent again when something starts or stops: the audio HAL may have been
            // restarted since the last time and has forgotten everything
            push(true);
        }
    };

    private final BroadcastReceiver mReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (Intent.ACTION_BATTERY_CHANGED.equals(intent.getAction())) {
                boolean wireless = intent.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0)
                        == BatteryManager.BATTERY_PLUGGED_WIRELESS;
                if (wireless == mWirelessCharging) {
                    return;
                }
                mWirelessCharging = wireless;
                Log.i(TAG, "wireless charging: " + wireless);
            }
            push(false);
        }
    };

    private final SharedPreferences.OnSharedPreferenceChangeListener mPrefsListener =
            (prefs, key) -> mHandler.post(this::update);

    DynVibController(Context context) {
        mContext = context;
        mAudio = context.getSystemService(AudioManager.class);
        mActivityManager = context.getSystemService(ActivityManager.class);
        mPm = context.getPackageManager();
        mPrefs = prefs(context);
    }

    static SharedPreferences prefs(Context context) {
        return context.createDeviceProtectedStorageContext()
                .getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    void start() {
        migrate(mPrefs);
        mPrefs.registerOnSharedPreferenceChangeListener(mPrefsListener);
        update();
    }

    /**
     * The earlier Bluetooth offset (-250..250) becomes the slider value (0..500); the earlier
     * single strength for all apps is dropped (the level is per app now, as on the Xperia).
     */
    static void migrate(SharedPreferences prefs) {
        if (!prefs.contains(KEY_BT_DELAY_OLD) && !prefs.contains(KEY_LEVEL_OLD)) {
            return;
        }
        SharedPreferences.Editor e = prefs.edit().remove(KEY_LEVEL_OLD);
        if (prefs.contains(KEY_BT_DELAY_OLD)) {
            int old = prefs.getInt(KEY_BT_DELAY_OLD, 0);
            e.remove(KEY_BT_DELAY_OLD);
            if (!prefs.contains(KEY_BT_SYNC)) {
                e.putInt(KEY_BT_SYNC, Math.max(BT_SYNC_MIN,
                        Math.min(BT_SYNC_MAX, BT_SYNC_DEFAULT + old)));
            }
        }
        e.commit();
    }

    /** True if the audio HAL can drive the vibrator (asked while the switch is on). */
    boolean isPathAvailable() {
        String reply = mAudio.getParameters(PARAM_PATH);
        return reply != null && reply.contains(PARAM_PATH + "=1");
    }

    PanelState panelState() {
        return mPanel;
    }

    /** The volume panel slider moved (binder thread): level of the app the effect belongs to. */
    void setPanelLevel(int level) {
        final int l = Math.max(LEVEL_MIN, Math.min(LEVEL_MAX, level));
        mHandler.post(() -> {
            if (mVibrationPackage == null) {
                return;
            }
            mPrefs.edit().putInt(KEY_APP_LEVEL_PREFIX + mVibrationPackage, l).apply();
            Log.i(TAG, "level " + l + " for " + mVibrationPackage);
            push(true);
        });
    }

    private boolean isEnabled() {
        return mPrefs.getBoolean(KEY_ENABLED, ENABLED_DEFAULT);
    }

    private int appLevel(String pkg) {
        if (pkg == null) {
            return LEVEL_DEFAULT;
        }
        int level = mPrefs.getInt(KEY_APP_LEVEL_PREFIX + pkg, LEVEL_DEFAULT);
        return Math.max(LEVEL_MIN, Math.min(LEVEL_MAX, level));
    }

    /**
     * The TEST button: while its sound plays the effect is at the highest level, as the Xperia
     * page does (somc.media_vibration_vol_idx=3 during the test).
     */
    void setTestActive(boolean active) {
        if (mTestActive != active) {
            mTestActive = active;
            push(true);
        }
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
            filter.addAction(Intent.ACTION_BATTERY_CHANGED);
            mContext.registerReceiver(mReceiver, filter, Context.RECEIVER_EXPORTED);
            mListening = true;
            updatePlaying(mAudio.getActivePlaybackConfigurations());
            Log.i(TAG, "on");
        } else if (!enabled && mListening) {
            mAudio.unregisterAudioPlaybackCallback(mPlaybackCallback);
            mContext.unregisterReceiver(mReceiver);
            mListening = false;
            mPlaying.clear();
            Log.i(TAG, "off");
        }
        push(true);
        if (enabled) {
            // asked after the switch reached the HAL: it opens the vibrator for this answer
            mPathAvailable = isPathAvailable();
            Log.i(TAG, "audio HAL can drive the vibrator: " + mPathAvailable);
            publishPanel();
        }
    }

    /**
     * Media: a started player with a media or game usage (or none given). Not SoundPool (UI
     * sounds), not notifications, ringtones, alarms, navigation or accessibility speech.
     */
    private static boolean isMedia(AudioPlaybackConfiguration config) {
        if (config.getPlayerState() != AudioPlaybackConfiguration.PLAYER_STATE_STARTED) {
            return false;
        }
        if (config.getPlayerType() == AudioPlaybackConfiguration.PLAYER_TYPE_JAM_SOUNDPOOL) {
            return false;
        }
        int usage = config.getAudioAttributes().getUsage();
        return usage == AudioAttributes.USAGE_MEDIA || usage == AudioAttributes.USAGE_GAME
                || usage == AudioAttributes.USAGE_UNKNOWN;
    }

    private void updatePlaying(List<AudioPlaybackConfiguration> configs) {
        mPlaying.clear();
        for (AudioPlaybackConfiguration config : configs) {
            if (!isMedia(config)) {
                continue;
            }
            // "uid:<n>" is only the key of the level of a player without a package (a system
            // uid); it is never shown (label()).
            String uidKey = UID_KEY_PREFIX + config.getClientUid();
            String[] pkgs = mPm.getPackagesForUid(config.getClientUid());
            boolean resolved = pkgs != null && pkgs.length > 0;
            String pkg = resolved ? pkgs[0] : uidKey;
            if (resolved && mPrefs.contains(KEY_APP_LEVEL_PREFIX + uidKey)) {
                // a level set while the package could not be resolved belongs to the package
                SharedPreferences.Editor e = mPrefs.edit().remove(KEY_APP_LEVEL_PREFIX + uidKey);
                if (!mPrefs.contains(KEY_APP_LEVEL_PREFIX + pkg)) {
                    e.putInt(KEY_APP_LEVEL_PREFIX + pkg,
                            mPrefs.getInt(KEY_APP_LEVEL_PREFIX + uidKey, LEVEL_DEFAULT));
                }
                e.apply();
            }
            if (!mPlaying.contains(pkg)) {
                mPlaying.add(pkg);
            }
        }
        String pick = null;
        if (!mPlaying.isEmpty()) {
            String fg = foregroundPackage();
            if (fg != null && mPlaying.contains(fg)) {
                pick = fg;
            } else if (mPlaying.size() == 1) {
                pick = mPlaying.get(0);
            } else if (mVibrationPackage != null && mPlaying.contains(mVibrationPackage)) {
                pick = mVibrationPackage;
            } else {
                pick = mPlaying.get(0);
            }
        }
        if (pick != null && !pick.equals(mVibrationPackage)) {
            mVibrationPackage = pick;
            Log.i(TAG, "effect follows " + pick + " (level " + appLevel(pick) + ")");
        }
        if (!mPlaying.isEmpty()) {
            mPathAvailable = isPathAvailable();
        }
    }

    /** Top activity of the focused task (needs REAL_GET_TASKS, granted to platform apps). */
    @SuppressWarnings("deprecation")
    private String foregroundPackage() {
        try {
            List<ActivityManager.RunningTaskInfo> tasks = mActivityManager.getRunningTasks(1);
            if (tasks != null && !tasks.isEmpty()) {
                ComponentName top = tasks.get(0).topActivity;
                return top != null ? top.getPackageName() : null;
            }
        } catch (SecurityException e) {
            Log.w(TAG, "foreground app unknown: " + e);
        }
        return null;
    }

    private String label(String pkg) {
        if (pkg == null || pkg.startsWith(UID_KEY_PREFIX)) {
            return null;    // no app to name: the row shows no name
        }
        try {
            ApplicationInfo ai = mPm.getApplicationInfo(pkg, 0);
            return mPm.getApplicationLabel(ai).toString();
        } catch (PackageManager.NameNotFoundException e) {
            return null;
        }
    }

    private boolean isMediaPlaying() {
        return !mPlaying.isEmpty();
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

    /** ms the vibration is delayed on Bluetooth outputs (0..500, the Xperia slider value) */
    private int btDelay() {
        int v = mPrefs.getInt(KEY_BT_SYNC, BT_SYNC_DEFAULT);
        return Math.max(BT_SYNC_MIN, Math.min(BT_SYNC_MAX, v));
    }

    private void push(boolean always) {
        boolean enabled = isEnabled();
        int level = !enabled || !isMediaPlaying() || mWirelessCharging ? 0
                : mTestActive ? LEVEL_MAX : appLevel(mVibrationPackage);
        String params = PARAM_SWITCH + "=" + (enabled ? 1 : 0) + ";" + PARAM_LEVEL + "=" + level
                + ";" + PARAM_BT_DELAY + "=" + btDelay();
        if (level > 0) {
            params += ";" + PARAM_GAIN + "=" + String.format(Locale.US, "%.5f", mediaGain());
        }
        if (always || !params.equals(mLastSent)) {
            mLastSent = params;
            mAudio.setParameters(params);
        }
        publishPanel();
        updateNotification();
    }

    /**
     * As the Xperia app (MediaVibrationManager.controlNotification): the ongoing notification is
     * shown while media plays in the app the effect belongs to and its level is above 0.
     */
    private void updateNotification() {
        boolean show = isEnabled() && isMediaPlaying() && mVibrationPackage != null
                && appLevel(mVibrationPackage) > 0;
        if (mNotification == null) {
            mNotification = new DynVibNotification(mContext);
        }
        if (show) {
            mNotification.show();
        } else {
            mNotification.hide();
        }
    }

    /** The volume panel row: shown while media plays and the audio HAL can drive the motor. */
    private void publishPanel() {
        boolean available = isEnabled() && isMediaPlaying() && mPathAvailable
                && mVibrationPackage != null;
        PanelState old = mPanel;
        PanelState now = new PanelState(available, mVibrationPackage,
                available ? label(mVibrationPackage) : null, appLevel(mVibrationPackage));
        if (old.available != now.available || old.level != now.level
                || !java.util.Objects.equals(old.packageName, now.packageName)) {
            mPanel = now;
            mContext.getContentResolver().notifyChange(DynVibPanelProvider.URI, null);
        }
    }
}
