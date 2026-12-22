/*
 * Sound case for the ef60: stock Settings VEGAAccessarySettings, the entries its page keeps when
 * a sound case is attached: the category "Sound Case" with "Use Vibrating Speaker" and "Tips".
 * A framework PreferenceFragment, as the stock page.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.soundcase;

import android.app.ActionBar;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.os.Bundle;
import android.preference.Preference;
import android.preference.PreferenceFragment;
import android.preference.SwitchPreference;
import android.view.ContextThemeWrapper;
import android.view.LayoutInflater;
import android.view.MenuItem;
import android.view.View;
import android.widget.TextView;
import android.widget.Toolbar;

public class AccessarySettingsActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.accessary_settings);
        setActionBar((Toolbar) findViewById(R.id.toolbar));
        final ActionBar bar = getActionBar();
        if (bar != null) {
            bar.setDisplayHomeAsUpEnabled(true);
        }
        if (savedInstanceState == null) {
            getFragmentManager().beginTransaction()
                    .replace(R.id.content_frame, new SettingsFragment())
                    .commit();
        }
    }

    @Override
    public boolean onOptionsItemSelected(MenuItem item) {
        if (item.getItemId() == android.R.id.home) {
            finish();
            return true;
        }
        return super.onOptionsItemSelected(item);
    }

    public static class SettingsFragment extends PreferenceFragment
            implements SharedPreferences.OnSharedPreferenceChangeListener {
        private static final String KEY_USE_PIEZO = "use_piezo";
        private static final String KEY_TIP_SETTING = "tip_setting";

        private SwitchPreference mUsePiezo;
        private boolean mRegistered;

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
                    getActivity().finish();
                }
            }
        };

        @Override
        public void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            addPreferencesFromResource(R.xml.sound_case_settings);

            mUsePiezo = (SwitchPreference) findPreference(KEY_USE_PIEZO);
            mUsePiezo.setOnPreferenceChangeListener((preference, value) -> {
                // stock onPreferenceChange(): the value, then the audio
                final boolean use = (Boolean) value;
                final Context context = getActivity();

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
            final Context context = getActivity();

            if (!SoundCase.getPiezoSpkState()) {
                // the stock page has neither entry without a sound case
                getActivity().finish();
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
            mRegistered = true;
        }

        @Override
        public void onPause() {
            super.onPause();
            if (mRegistered) {
                final Context context = getActivity();

                SoundCase.getOracle(context).unregisterOnSharedPreferenceChangeListener(this);
                context.unregisterReceiver(mCaseReceiver);
                mRegistered = false;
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
                    SoundCase.getValue(getActivity(), SoundCase.KEY_USE_PIEZO, "1")));
        }

        /** stock help dialog: the title, two texts and their two pictures (black drawings) */
        private void showHelpDialog() {
            final Context light = new ContextThemeWrapper(getActivity(),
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
