/*
 * Sound case for the ef60: what the parts share. The names, values and the order of the steps
 * are those of the stock firmware (IM-A900S S0223237): Settings VEGAAccessarySettings
 * .setSmartCoverAudio(), framework Util_SkyOracle, DevicePolicyManager.getPiezoSpkState(),
 * FlipCaseAgent FlipCase.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.soundcase;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.media.AudioManager;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.service.quicksettings.TileService;
import android.util.Log;

import com.android.internal.statusbar.IStatusBarService;

import java.io.FileReader;
import java.io.IOException;

final class SoundCase {
    static final String TAG = "SoundCase";

    /** stock Intent.ACTION_BACK_COVER_PIEZO_SPK_STATE, sent by the framework (sticky) */
    static final String ACTION_BACK_COVER_PIEZO_SPK_STATE =
            "com.pantech.intent.action.BACK_COVER_PIEZO_SPK_STATE";
    static final String EXTRA_STATE = "STATE";
    /** stock FlipCase.BROADCAST_SOUND_SETTING: the popup's (or the skipped popup's) result */
    static final String ACTION_SOUND_SETTING =
            "com.pantech.app.flipcaseagent.intent.SOUND_SETTING";
    static final String EXTRA_POPUP_DISPLAYED = "popup_displayed";
    static final String EXTRA_USE_SPEAKER = "use_speaker";
    /** stock ACTION_FLIPCASE_EASYSETTINGS_PIEZO: the quick setting */
    static final String ACTION_PIEZO_SERVICE = "com.android.settings.Piezoservice";
    static final String EXTRA_SET_PIEZO = "set_piezo";
    /** stock popup activity */
    static final String ACTION_FLIP_CASE_POPUP =
            "com.pantech.app.flipcaseagent.action.FILP_CASE_POPUP";
    static final String EXTRA_FLIP_CASE_TYPE = "flip_case_type";
    static final String CASE_TYPE_SOUND = "sound";

    /** stock SkySettingsOracle key: "1" the piezo speaker is used, "0" it is not */
    static final String KEY_USE_PIEZO = "SMC_UsePiezo";

    /** stock VEGAAccessarySettings */
    static final int AUDIO_PIEZO_ONLY_SPEAKER = 5;
    static final int AUDIO_DEFALUT_SPEAKER = 6;
    static final int AUDIO_PIEZO_AND_DEFALUT_SPEAKER = 7;
    static final int NOTIFICATION_PIEZO_ID = 1234;

    private static final String PIEZO_STATE_PATH =
            "/sys/class/switch/sub_smart_cover2_detection/state";
    /** the stock settings store was a content provider (SkySettingsOracle) of the firmware */
    private static final String ORACLE_PREFS = "SkySettingsOracle";
    private static final String NOTIFICATION_CHANNEL = "piezo";

    private SoundCase() {
    }

    /** stock DevicePolicyManager.getPiezoSpkState(): the switch's state file reads "ON" */
    static boolean getPiezoSpkState() {
        final char[] buffer = new char[15];
        try (FileReader reader = new FileReader(PIEZO_STATE_PATH)) {
            final int length = reader.read(buffer, 0, buffer.length);
            return length > 0 && "ON".equals(new String(buffer, 0, length).trim());
        } catch (IOException e) {
            return false;
        }
    }

    private static SharedPreferences oracle(Context context) {
        return context.createDeviceProtectedStorageContext()
                .getSharedPreferences(ORACLE_PREFS, Context.MODE_PRIVATE);
    }

    static SharedPreferences getOracle(Context context) {
        return oracle(context);
    }

    /** stock Util_SkyOracle.getValue(): a missing value is stored as the caller's default */
    static String getValue(Context context, String key, String defaultValue) {
        final SharedPreferences prefs = oracle(context);
        final String value = prefs.getString(key, null);
        if (value != null) {
            return value;
        }
        prefs.edit().putString(key, defaultValue).apply();
        return defaultValue;
    }

    static void setValue(Context context, String key, String value) {
        oracle(context).edit().putString(key, value).apply();
    }

    /**
     * stock VEGAAccessarySettings.setSmartCoverAudio(). 5 and 7 are one branch there, everything
     * else is the loudspeaker. The stock code also sets persist.vega.piezospeaker, which only the
     * NXP LifeVibes loudness maximizer and the QSound "extreme volume" switch of the stock
     * firmware read; neither exists here, so there is nothing to tell.
     */
    static void setSmartCoverAudio(Context context, int speaker, boolean isSetDB) {
        final AudioManager audio = context.getSystemService(AudioManager.class);
        final NotificationManager notifications =
                context.getSystemService(NotificationManager.class);

        switch (speaker) {
            case AUDIO_PIEZO_ONLY_SPEAKER:
            case AUDIO_PIEZO_AND_DEFALUT_SPEAKER:
                setValue(context, KEY_USE_PIEZO, "1");
                audio.setParameters("piezo_spk=enclosure_piezo_on");
                notifications.createNotificationChannel(new NotificationChannel(
                        NOTIFICATION_CHANNEL, context.getString(R.string.category_soundcover),
                        NotificationManager.IMPORTANCE_LOW));
                notifications.notify(NOTIFICATION_PIEZO_ID,
                        new Notification.Builder(context, NOTIFICATION_CHANNEL)
                                .setSmallIcon(R.drawable.piezospeaker)
                                .setContentTitle(
                                        context.getString(R.string.notification_piezo_text))
                                .setContentText(
                                        context.getString(R.string.notification_piezo_subtext))
                                .setOngoing(true)
                                .setContentIntent(PendingIntent.getActivity(context, 0,
                                        new Intent(context, AccessarySettingsActivity.class)
                                                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                                        PendingIntent.FLAG_IMMUTABLE))
                                .build());
                break;
            case AUDIO_DEFALUT_SPEAKER:
            default:
                if (isSetDB) {
                    setValue(context, KEY_USE_PIEZO, "0");
                }
                audio.setParameters("piezo_spk=enclosure_speaker_on");
                notifications.cancel(NOTIFICATION_PIEZO_ID);
                break;
        }
        Log.d(TAG, "setSmartCoverAudio 1. speaker :" + speaker + " , 2. isSetDB: " + isSetDB);
        // stock: notifyChange() of the settings store, which the quick setting observes
        TileService.requestListeningState(context,
                new ComponentName(context, PiezoTileService.class));
    }

    /** The settings page exists while a sound case is attached (see the manifest). */
    static void updateSettingsEntry(Context context) {
        final int wanted = getPiezoSpkState()
                ? PackageManager.COMPONENT_ENABLED_STATE_ENABLED
                : PackageManager.COMPONENT_ENABLED_STATE_DEFAULT;
        final ComponentName page = new ComponentName(context, AccessarySettingsActivity.class);
        final PackageManager pm = context.getPackageManager();

        if (pm.getComponentEnabledSetting(page) != wanted) {
            pm.setComponentEnabledSetting(page, wanted, PackageManager.DONT_KILL_APP);
        }
    }

    /**
     * stock SystemUI EasySetting: the "Vibrating speaker" button is there, in front, while a sound
     * case is attached, and gone without one.
     */
    static void updateQuickSetting(Context context) {
        final IStatusBarService statusBar = IStatusBarService.Stub.asInterface(
                ServiceManager.getService(Context.STATUS_BAR_SERVICE));
        final ComponentName tile = new ComponentName(context, PiezoTileService.class);

        if (statusBar == null) {
            return;
        }
        try {
            if (getPiezoSpkState()) {
                statusBar.addTile(tile);
            } else {
                statusBar.remTile(tile);
            }
        } catch (RemoteException e) {
            Log.e(TAG, "updateQuickSetting failed", e);
        }
    }

    /* stock FlipCaseAgent FlipCase: the popup's own settings */

    private static final String FLIPCASE_PREFS = "flipcase_pref";
    private static final String KEY_DISMISS_SOUND = "dismiss_sound";
    private static final String KEY_LAST_ATTACHED_TYPE = "last_attached_type";

    private static SharedPreferences flipCasePrefs(Context context) {
        return context.createDeviceProtectedStorageContext()
                .getSharedPreferences(FLIPCASE_PREFS, Context.MODE_PRIVATE);
    }

    static boolean getDismissSound(Context context) {
        return flipCasePrefs(context).getBoolean(KEY_DISMISS_SOUND, false);
    }

    static void setDismissSound(Context context, boolean dismiss) {
        flipCasePrefs(context).edit().putBoolean(KEY_DISMISS_SOUND, dismiss).apply();
    }

    static void setLastAttachedType(Context context, String type) {
        flipCasePrefs(context).edit().putString(KEY_LAST_ATTACHED_TYPE, type).apply();
    }

    /**
     * stock sendPiezoSpeakerSetting() of FlipCaseReceiver (no popup: useSpeaker is null) and of
     * FlipCaseAgent (the popup's result). Nothing is sent when the case is gone again.
     */
    static void sendPiezoSpeakerSetting(Context context, Boolean useSpeaker) {
        if (!getPiezoSpkState()) {
            Log.w(TAG, "sendPiezoSpeakerSetting(): bumper case detached. Ignore sending event.");
            return;
        }
        final Intent intent = new Intent(ACTION_SOUND_SETTING);
        intent.putExtra(EXTRA_POPUP_DISPLAYED, useSpeaker != null);
        if (useSpeaker != null) {
            intent.putExtra(EXTRA_USE_SPEAKER, useSpeaker.booleanValue());
        }
        // the receiver is in this package (stock: Settings); a manifest receiver needs it named
        intent.setPackage(context.getPackageName());
        context.sendBroadcast(intent);
    }
}
