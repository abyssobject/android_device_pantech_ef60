/*
 * Sound case for the ef60: stock Settings VEGAAccessarySettings ("Accessory"), the entries its
 * page keeps when a sound case is attached: the category "Sound Case" with "Use Vibrating
 * Speaker", and "Tips" below it.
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
import android.widget.Button;
import android.widget.ImageView;
import android.widget.ScrollView;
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

        private static final String KEY_HELP_PAGE = "help_page";
        private static final int[] HELP_IMAGES = {
                R.drawable.popup_img_icon_speaker_02,
                R.drawable.popup_img_icon_speaker_back,
        };

        private SwitchPreference mUsePiezo;
        private boolean mRegistered;
        private AlertDialog mHelpDialog;
        private int mHelpPage;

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
                showHelpDialog(0);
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

        /**
         * stock HelpDialogFactory: two pages (a text and its picture, black drawings). "Prev" is
         * not on the first page, "Next" reads "Done" on the last one and closes the dialog.
         */
        private void showHelpDialog(int firstPage) {
            final Context light = new ContextThemeWrapper(getActivity(),
                    android.R.style.Theme_DeviceDefault_Light_Dialog_Alert);
            final View body = LayoutInflater.from(light).inflate(R.layout.help_dialog, null);
            final String[] text = getResources().getStringArray(R.array.tip_setting_dialog_text);
            final ScrollView scroll = body.findViewById(R.id.mainScroll);
            final TextView message = body.findViewById(R.id.help_text);
            final ImageView image = body.findViewById(R.id.help_image);
            final Button prev = body.findViewById(R.id.help_prev);
            final View divider = body.findViewById(R.id.help_divider);
            final Button next = body.findViewById(R.id.help_next);
            final AlertDialog dialog = new AlertDialog.Builder(light)
                    .setTitle(R.string.tip_setting_dialog_title)
                    .setView(body)
                    .create();
            final Runnable showPage = () -> {
                final boolean first = mHelpPage == 0;

                message.setText(text[mHelpPage]);
                image.setImageResource(HELP_IMAGES[mHelpPage]);
                prev.setVisibility(first ? View.GONE : View.VISIBLE);
                divider.setVisibility(first ? View.GONE : View.VISIBLE);
                next.setText(mHelpPage == text.length - 1 ? R.string.done : R.string.next);
                scroll.setScrollY(0);
            };

            mHelpPage = firstPage;
            mHelpDialog = dialog;
            showPage.run();
            prev.setOnClickListener(v -> {
                mHelpPage--;
                showPage.run();
            });
            next.setOnClickListener(v -> {
                if (mHelpPage >= text.length - 1) {
                    dialog.dismiss();
                } else {
                    mHelpPage++;
                    showPage.run();
                }
            });
            dialog.show();
        }

        @Override
        public void onSaveInstanceState(Bundle outState) {
            super.onSaveInstanceState(outState);
            // stock mHelpDialogPage: an open help dialog comes back on the same page
            if (mHelpDialog != null && mHelpDialog.isShowing()) {
                outState.putInt(KEY_HELP_PAGE, mHelpPage);
            }
        }

        @Override
        public void onActivityCreated(Bundle savedInstanceState) {
            super.onActivityCreated(savedInstanceState);
            if (savedInstanceState != null && savedInstanceState.containsKey(KEY_HELP_PAGE)) {
                showHelpDialog(savedInstanceState.getInt(KEY_HELP_PAGE));
            }
        }

        @Override
        public void onDestroy() {
            if (mHelpDialog != null) {
                mHelpDialog.dismiss();
                mHelpDialog = null;
            }
            super.onDestroy();
        }
    }
}
