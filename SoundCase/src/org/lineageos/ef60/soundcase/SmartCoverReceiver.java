/*
 * Sound case for the ef60: stock Settings VEGASmartCoverReceiver.onReceive(), the part that
 * decides between the loudspeaker and loudspeaker + piezo speaker.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.soundcase;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

public class SmartCoverReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context context, Intent intent) {
        final String action = intent.getAction();
        final boolean caseEvent = SoundCase.ACTION_BACK_COVER_PIEZO_SPK_STATE.equals(action);
        final boolean boot = Intent.ACTION_BOOT_COMPLETED.equals(action);

        if (caseEvent || boot) {
            SoundCase.updateSettingsEntry(context);
            SoundCase.updateQuickSetting(context);
        }

        if (SoundCase.ACTION_SOUND_SETTING.equals(action)
                || (caseEvent && intent.getBooleanExtra(SoundCase.EXTRA_STATE, false))
                || (boot && SoundCase.getPiezoSpkState())) {
            if (intent.getBooleanExtra(SoundCase.EXTRA_POPUP_DISPLAYED, false)) {
                // the popup's answer
                if (intent.getBooleanExtra(SoundCase.EXTRA_USE_SPEAKER, false)) {
                    SoundCase.setSmartCoverAudio(context,
                            SoundCase.AUDIO_PIEZO_AND_DEFALUT_SPEAKER, true);
                } else {
                    SoundCase.setSmartCoverAudio(context, SoundCase.AUDIO_DEFALUT_SPEAKER, true);
                }
            } else if ("1".equalsIgnoreCase(
                    SoundCase.getValue(context, SoundCase.KEY_USE_PIEZO, "1"))) {
                // attached (or no popup): what was chosen last
                SoundCase.setSmartCoverAudio(context,
                        SoundCase.AUDIO_PIEZO_AND_DEFALUT_SPEAKER, false);
            } else {
                SoundCase.setSmartCoverAudio(context, SoundCase.AUDIO_DEFALUT_SPEAKER, false);
            }
        } else if (SoundCase.ACTION_PIEZO_SERVICE.equals(action)) {
            // the quick setting
            if (intent.getBooleanExtra(SoundCase.EXTRA_SET_PIEZO, false)) {
                SoundCase.setSmartCoverAudio(context,
                        SoundCase.AUDIO_PIEZO_AND_DEFALUT_SPEAKER, true);
            } else {
                SoundCase.setSmartCoverAudio(context, SoundCase.AUDIO_DEFALUT_SPEAKER, true);
            }
        } else {
            // detached, or booted without the case: the loudspeaker, the choice is kept
            SoundCase.setSmartCoverAudio(context, SoundCase.AUDIO_DEFALUT_SPEAKER, false);
        }
    }
}
