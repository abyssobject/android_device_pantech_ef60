/*
 * Dynamic vibration for the ef60: the page under Settings > Sound with the items of the Xperia 5 V
 * page (MediaVibration.apk): switch, description, synchronisation with TEST, how to use / tips,
 * shown with the standard Android 16 SettingsLib widgets. The strength is set per app in the volume
 * panel while media plays, as on the Xperia.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.dynvib;

import android.content.SharedPreferences;
import android.os.Bundle;

import androidx.preference.PreferenceFragmentCompat;

import com.android.settingslib.collapsingtoolbar.CollapsingToolbarBaseActivity;
import com.android.settingslib.widget.ButtonPreference;
import com.android.settingslib.widget.MainSwitchPreference;
import com.android.settingslib.widget.SliderPreference;

public class DynVibSettingsActivity extends CollapsingToolbarBaseActivity {

    private static final String KEY_SYNC_SLIDER = "bt_sync_slider";
    private static final String KEY_SYNC_TEST = "bt_sync_test";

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

    public static class SettingsFragment extends PreferenceFragmentCompat
            implements DynVibTest.Listener {
        private DynVibTest mTest;
        private MainSwitchPreference mMain;
        private SliderPreference mSync;
        private ButtonPreference mTestButton;

        @Override
        public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
            // the same file the controller reads (device protected storage)
            getPreferenceManager().setStorageDeviceProtected();
            getPreferenceManager().setSharedPreferencesName(DynVibController.PREFS);
            SharedPreferences prefs = getPreferenceManager().getSharedPreferences();
            DynVibController.migrate(prefs);
            setPreferencesFromResource(R.xml.dynvib_settings, rootKey);
            mTest = new DynVibTest(requireContext(), this);

            mMain = findPreference(DynVibController.KEY_ENABLED);
            mSync = findPreference(KEY_SYNC_SLIDER);
            mTestButton = findPreference(KEY_SYNC_TEST);

            // Xperia: position = 500 - delay (left = vibration delayed, right = early)
            int delay = Math.max(DynVibController.BT_SYNC_MIN, Math.min(DynVibController.BT_SYNC_MAX,
                    prefs.getInt(DynVibController.KEY_BT_SYNC, DynVibController.BT_SYNC_CENTER)));
            mSync.setValue(DynVibController.BT_SYNC_MAX - delay);
            // called when the finger is lifted (updatesContinuously false), as the Xperia stores it
            mSync.setOnPreferenceChangeListener((p, value) -> {
                prefs.edit().putInt(DynVibController.KEY_BT_SYNC,
                        DynVibController.BT_SYNC_MAX - (Integer) value).apply();
                return true;
            });
            mTestButton.setOnClickListener(v -> {
                if (mTest.isPlaying()) {
                    mTest.stop();
                } else {
                    mTest.start();
                }
            });
            mMain.addOnSwitchChangeListener((button, checked) -> {
                if (!checked) {
                    mTest.stop();
                }
                updateState(checked);
            });
            updateState(mMain.isChecked());
        }

        @Override
        public void onPause() {
            mTest.stop();
            super.onPause();
        }

        @Override
        public void onTestStateChanged() {
            updateState(mMain.isChecked());
        }

        /** The slider is locked while the test plays; the button reads TEST or STOP. */
        private void updateState(boolean on) {
            boolean playing = mTest.isPlaying();
            mSync.setEnabled(on && !playing);
            mTestButton.setEnabled(on);
            mTestButton.setTitle(getString(playing ? R.string.test_stop : R.string.test_play));
        }
    }
}
