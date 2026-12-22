/*
 * Sound case for the ef60: stock Settings VEGAAccessarySettings, the entries its page keeps when
 * a sound case is attached: the category "Sound Case" with "Use Vibrating Speaker" and "Tips".
 * The frame (toolbar, theme, preference widgets) is the platform's (SettingsLib).
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.soundcase;

import android.app.AlertDialog;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.os.Bundle;
import android.view.ContextThemeWrapper;
import android.view.LayoutInflater;
import android.view.View;
import android.widget.TextView;

import androidx.preference.Preference;
import androidx.preference.SwitchPreferenceCompat;

import com.android.settingslib.collapsingtoolbar.CollapsingToolbarBaseActivity;
import com.android.settingslib.widget.SettingsBasePreferenceFragment;

public class AccessarySettingsActivity extends CollapsingToolbarBaseActivity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (savedInstanceState == null) {
            getSupportFragmentManager().beginTransaction()
                    .replace(com.android.settingslib.collapsingtoolbar.R.id.content_frame,
                            new SettingsFragment())
                    .commit();
        }
    }

    public static class SettingsFragment extends SettingsBasePreferenceFragment
            implements SharedPreferences.OnSharedPreferenceChangeListener {
        private static final String KEY_USE_PIEZO = "use_piezo";
        private static final String KEY_TIP_SETTING = "tip_setting";

        private SwitchPreferenceCompat mUsePiezo;

        /** stock VEGAAccessarySettings$1: the case comes or goes while the page is open */
        private final BroadcastReceiver mCaseReceiver = new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                if (isInitialStickyBroadcast()) {
                    return;
                }
                if (SoundCase.getPiezoSpkState()) {
                    updateSwitch();
                } else {
                    requireActivity().finish();
                }
            }
        };

        @Override
        public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
            setPreferencesFromResource(R.xml.sound_case_settings, rootKey);

            mUsePiezo = findPreference(KEY_USE_PIEZO);
            mUsePiezo.setOnPreferenceChangeListener((preference, value) -> {
                // stock onPreferenceChange(): the value, then the audio
                final boolean use = (Boolean) value;
                final Context context = requireContext();

                SoundCase.setValue(context, SoundCase.KEY_USE_PIEZO, use ? "1" : "0");
                SoundCase.setSmartCoverAudio(context,
                        use ? SoundCase.AUDIO_PIEZO_AND_DEFALUT_SPEAKER
                                : SoundCase.AUDIO_DEFALUT_SPEAKER, true);
                return true;
            });

            final Preference tip = findPreference(KEY_TIP_SETTING);
            tip.setSummary(getString(R.string.tip_setting_summary,
                    getString(R.string.category_soundcover)));
            tip.setOnPreferenceClickListener(preference -> {
                showHelpDialog();
                return true;
            });
        }

        @Override
        public void onResume() {
            super.onResume();
            final Context context = requireContext();

            if (!SoundCase.getPiezoSpkState()) {
                // the stock page has neither entry without a sound case
                requireActivity().finish();
                return;
            }
            // stock initSmartCoverSettings(): the saved choice is shown and applied again
            final boolean use = "1".equalsIgnoreCase(
                    SoundCase.getValue(context, SoundCase.KEY_USE_PIEZO, "1"));
            mUsePiezo.setChecked(use);
            SoundCase.setSmartCoverAudio(context,
                    use ? SoundCase.AUDIO_PIEZO_AND_DEFALUT_SPEAKER
                            : SoundCase.AUDIO_DEFALUT_SPEAKER, false);

            SoundCase.getOracle(context).registerOnSharedPreferenceChangeListener(this);
            context.registerReceiver(mCaseReceiver,
                    new IntentFilter(SoundCase.ACTION_BACK_COVER_PIEZO_SPK_STATE),
                    Context.RECEIVER_NOT_EXPORTED);
        }

        @Override
        public void onPause() {
            super.onPause();
            final Context context = requireContext();

            SoundCase.getOracle(context).unregisterOnSharedPreferenceChangeListener(this);
            try {
                context.unregisterReceiver(mCaseReceiver);
            } catch (IllegalArgumentException e) {
                // not registered: the page closed itself in onResume()
            }
        }

        /** the quick setting changed the value while the page is open */
        @Override
        public void onSharedPreferenceChanged(SharedPreferences prefs, String key) {
            if (SoundCase.KEY_USE_PIEZO.equals(key)) {
                updateSwitch();
            }
        }

        private void updateSwitch() {
            mUsePiezo.setChecked("1".equalsIgnoreCase(
                    SoundCase.getValue(requireContext(), SoundCase.KEY_USE_PIEZO, "1")));
        }

        /** stock help dialog: the title, two texts and their two pictures (black drawings) */
        private void showHelpDialog() {
            final Context light = new ContextThemeWrapper(requireContext(),
                    android.R.style.Theme_DeviceDefault_Light_Dialog_Alert);
            final View body = LayoutInflater.from(light).inflate(R.layout.help_dialog, null);
            final String[] text = getResources().getStringArray(R.array.tip_setting_dialog_text);

            ((TextView) body.findViewById(R.id.help_text_1)).setText(text[0]);
            ((TextView) body.findViewById(R.id.help_text_2)).setText(text[1]);
            new AlertDialog.Builder(light)
                    .setTitle(R.string.tip_setting_dialog_title)
                    .setView(body)
                    .setPositiveButton(android.R.string.ok, null)
                    .show();
        }
    }
}
