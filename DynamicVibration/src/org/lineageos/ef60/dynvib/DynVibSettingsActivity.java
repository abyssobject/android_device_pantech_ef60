/*
 * Dynamic vibration for the ef60: the page under Settings > Sound.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.dynvib;

import android.os.Bundle;

import androidx.preference.Preference;
import androidx.preference.PreferenceFragmentCompat;
import androidx.preference.SeekBarPreference;

import com.android.settingslib.collapsingtoolbar.CollapsingToolbarBaseActivity;
import com.android.settingslib.widget.MainSwitchPreference;

public class DynVibSettingsActivity extends CollapsingToolbarBaseActivity {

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

    public static class SettingsFragment extends PreferenceFragmentCompat {
        @Override
        public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
            // the same file the controller reads (device protected storage)
            getPreferenceManager().setStorageDeviceProtected();
            getPreferenceManager().setSharedPreferencesName(DynVibController.PREFS);
            setPreferencesFromResource(R.xml.dynvib_settings, rootKey);

            MainSwitchPreference main = findPreference(DynVibController.KEY_ENABLED);
            SeekBarPreference level = findPreference(DynVibController.KEY_LEVEL);

            level.setMin(DynVibController.LEVEL_MIN);
            level.setMax(DynVibController.LEVEL_MAX);
            level.setEnabled(main.isChecked());
            SeekBarPreference btDelay = findPreference(DynVibController.KEY_BT_DELAY);
            btDelay.setMin(DynVibController.BT_DELAY_MIN);
            btDelay.setMax(DynVibController.BT_DELAY_MAX);
            btDelay.setEnabled(main.isChecked());
            updateLevelSummary(level, level.getValue());
            level.setOnPreferenceChangeListener((Preference p, Object value) -> {
                updateLevelSummary(level, (Integer) value);
                return true;
            });
            main.addOnSwitchChangeListener((button, checked) -> {
                level.setEnabled(checked);
                btDelay.setEnabled(checked);
            });
        }

        private void updateLevelSummary(SeekBarPreference level, int value) {
            final int[] names = {R.string.level_1, R.string.level_2, R.string.level_3};
            int i = Math.max(DynVibController.LEVEL_MIN, Math.min(DynVibController.LEVEL_MAX, value));
            level.setSummary(names[i - 1]);
        }
    }
}
