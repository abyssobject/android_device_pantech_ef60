/*
 * Sound case for the ef60: stock FlipCaseAgent FlipCaseReceiver. An attach or detach event is
 * acted on one second after the last one (EVENT_REPEAT_DELAY); attached: the popup, or just the
 * saved setting when the popup was dismissed for good or a call is active; detached: the
 * "case removed" popup if the popup is still on screen.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.soundcase;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.Handler;
import android.os.Looper;
import android.telephony.TelephonyManager;
import android.util.Log;

public class FlipCaseReceiver extends BroadcastReceiver {
    private static final int EVENT_SOUND_ATTACHED = 1;
    private static final int EVENT_SOUND_DETACHED = 2;
    private static final long EVENT_REPEAT_DELAY = 1000;

    private static final Handler sHandler = new Handler(Looper.getMainLooper());
    private static int sEventReceived;
    private static int sEventPending;

    @Override
    public void onReceive(Context context, Intent intent) {
        if (!SoundCase.ACTION_BACK_COVER_PIEZO_SPK_STATE.equals(intent.getAction())) {
            return;
        }
        final Context app = context.getApplicationContext();
        // keeps the process until the delayed event has been handled
        final PendingResult result = goAsync();

        sEventReceived = intent.getBooleanExtra(SoundCase.EXTRA_STATE, false)
                ? EVENT_SOUND_ATTACHED : EVENT_SOUND_DETACHED;
        sEventPending++;
        sHandler.postDelayed(() -> {
            try {
                sEventPending--;
                if (sEventPending < 1) {
                    sendEvent(app, sEventReceived);
                }
            } finally {
                result.finish();
            }
        }, EVENT_REPEAT_DELAY);
    }

    private static boolean doNotDisplayPopupInCall(Context context) {
        final TelephonyManager telephony = context.getSystemService(TelephonyManager.class);
        return telephony != null
                && telephony.getCallState() == TelephonyManager.CALL_STATE_OFFHOOK;
    }

    private static void sendEvent(Context context, int event) {
        final FlipCaseAgent agent = FlipCaseAgent.getInstance();

        if (event == EVENT_SOUND_ATTACHED) {
            if (SoundCase.getDismissSound(context) || doNotDisplayPopupInCall(context)) {
                SoundCase.sendPiezoSpeakerSetting(context, null);
                return;
            }
            SoundCase.setLastAttachedType(context, SoundCase.CASE_TYPE_SOUND);
            // a popup that is still there is closed first
            long delay = 1;
            if (agent != null) {
                agent.finish();
                delay = 1000;
            }
            sHandler.postDelayed(() -> {
                final Intent popup = new Intent(SoundCase.ACTION_FLIP_CASE_POPUP);
                popup.setClass(context, FlipCaseAgent.class);
                popup.putExtra(SoundCase.EXTRA_FLIP_CASE_TYPE, SoundCase.CASE_TYPE_SOUND);
                popup.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                try {
                    context.startActivity(popup);
                } catch (RuntimeException e) {
                    Log.e(SoundCase.TAG, "cannot show the sound case popup", e);
                }
            }, delay);
        } else if (agent != null && agent.isPopupDisplayed() && !agent.isRemovePopupDisplayed()) {
            agent.displayRemovedPopup();
        }
    }
}
