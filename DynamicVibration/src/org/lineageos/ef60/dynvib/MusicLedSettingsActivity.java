/*
 * Dynamic RGB illumination for the ef60: the page under Settings > Display. The switch, the mode
 * (RGB / one colour), the colour of the one colour mode and the brightness; the settings are
 * kept in device protected storage ("musicled") and read by MusicLedController.
 * The frame (toolbar, theme, preference widgets) is Android 16 (SettingsLib, androidx.preference).
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.dynvib;

import android.os.Bundle;

import androidx.preference.ListPreference;
import androidx.preference.Preference;

import com.android.settingslib.collapsingtoolbar.CollapsingToolbarBaseActivity;
import com.android.settingslib.widget.SettingsBasePreferenceFragment;

public class MusicLedSettingsActivity extends CollapsingToolbarBaseActivity {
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

    /*
     * SettingsBasePreferenceFragment, not a plain PreferenceFragmentCompat: with the expressive
     * design the row layouts of SettingsLib have settingslib_round_background_stateful as their
     * background, which only gets its shape and ripple from the states that the adapter of
     * SettingsLib (SettingsPreferenceGroupAdapter) sets on each row. Without that adapter the
     * drawable falls back to a ripple whose colour is an AppCompat attribute the theme of the
     * page does not have, and RippleDrawable keeps its initial colour, magenta: a long press on
     * a list row was purple (measured 2026-12-12, tools/sineplay/ThemeProbe.java).
     */
    public static class SettingsFragment extends SettingsBasePreferenceFragment {
        @Override
        public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
            getPreferenceManager().setStorageDeviceProtected();
            getPreferenceManager().setSharedPreferencesName(MusicLedController.PREFS);
            setPreferencesFromResource(R.xml.musicled_settings, rootKey);

            ListPreference mode = findPreference(MusicLedController.KEY_MODE);
            Preference colour = findPreference(MusicLedController.KEY_COLOUR);
            if (mode != null && colour != null) {
                colour.setVisible("1".equals(mode.getValue()));
                mode.setOnPreferenceChangeListener((preference, value) -> {
                    colour.setVisible("1".equals(value));
                    return true;
                });
            }
        }
    }
}
