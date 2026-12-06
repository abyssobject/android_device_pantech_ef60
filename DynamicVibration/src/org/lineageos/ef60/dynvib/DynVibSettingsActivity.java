/*
 * Dynamic vibration for the ef60: the page under Settings > Sound, ported from the Xperia 5 V
 * app (MediaVibration.apk, MediaVibrationSettingsActivity and layout/media_vibration_settings_activity)
 * with the same items, order, texts and behaviour:
 *  - the switch bar turns the feature on or off and enables or disables the synchronisation
 *    block (its text reads "On" / "Off");
 *  - the slider has the range 0..500, its position is 500 - delay, the delay is stored when the
 *    finger is lifted, the left end reads "Delayed", the right end "Early";
 *  - TEST plays the test sound (the button reads STOP while it plays and the slider is locked);
 *    the test also stops when the page is left or the switch is turned off.
 * The frame (toolbar, theme, switch bar widget) is Android 16 (SettingsLib).
 * The strength (0..3, per app) is not on this page: as on the Xperia it is set in the volume panel
 * while media plays.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.dynvib;

import android.content.SharedPreferences;
import android.os.Bundle;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.SeekBar;
import android.widget.TextView;

import com.android.settingslib.collapsingtoolbar.CollapsingToolbarBaseActivity;
import com.android.settingslib.widget.MainSwitchBar;

public class DynVibSettingsActivity extends CollapsingToolbarBaseActivity
        implements DynVibTest.Listener {
    private static final int MAX_DELAY_VALUE = 500;

    private SharedPreferences mPrefs;
    private DynVibTest mTest;
    private MainSwitchBar mSwitchbar;
    private SeekBar mSeekbar;
    private TextView mTextTitle;
    private TextView mTextDisc;
    private Button mTrialButton;
    private int mDelay;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        ViewGroup content = findViewById(com.android.settingslib.collapsingtoolbar.R.id.content_frame);
        getLayoutInflater().inflate(R.layout.media_vibration_settings_activity, content, true);

        mPrefs = DynVibController.prefs(this);
        DynVibController.migrate(mPrefs);
        mTest = new DynVibTest(this, this);

        mSwitchbar = findViewById(R.id.switch_bar);
        mSeekbar = findViewById(R.id.seekbar);
        mTextTitle = findViewById(R.id.delay_adjust_title);
        mTextDisc = findViewById(R.id.delay_adjust_disc);
        mTrialButton = findViewById(R.id.trial_playback_button);

        mSeekbar.setMax(MAX_DELAY_VALUE);
        mDelay = Math.max(DynVibController.BT_SYNC_MIN, Math.min(DynVibController.BT_SYNC_MAX,
                mPrefs.getInt(DynVibController.KEY_BT_SYNC, DynVibController.BT_SYNC_DEFAULT)));
        mSeekbar.setProgress(MAX_DELAY_VALUE - mDelay);
        mSeekbar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                mDelay = progress;
            }

            @Override
            public void onStartTrackingTouch(SeekBar seekBar) {
            }

            @Override
            public void onStopTrackingTouch(SeekBar seekBar) {
                mPrefs.edit().putInt(DynVibController.KEY_BT_SYNC, MAX_DELAY_VALUE - mDelay)
                        .apply();
            }
        });

        mTrialButton.setOnClickListener(v -> {
            if (mTest.isPlaying()) {
                mSeekbar.setEnabled(true);
                mTest.stop();
            } else {
                mSeekbar.setEnabled(false);
                mTest.start();
            }
        });

        mSwitchbar.addOnSwitchChangeListener((button, checked) -> {
            mPrefs.edit().putBoolean(DynVibController.KEY_ENABLED, checked).apply();
            setEnabledState(checked);
            if (!checked) {
                mTest.stop();
            }
        });
        boolean on = mPrefs.getBoolean(DynVibController.KEY_ENABLED,
                DynVibController.ENABLED_DEFAULT);
        mSwitchbar.setChecked(on);
        mSwitchbar.show();
        setEnabledState(on);
    }

    /** The switch text and the enabled state of the synchronisation block, as the Xperia page. */
    private void setEnabledState(boolean on) {
        mSwitchbar.setTitle(getString(on ? R.string.media_vibration_setting_on_text
                : R.string.media_vibration_setting_off_text));
        mSeekbar.setEnabled(on);
        mTextTitle.setEnabled(on);
        mTextDisc.setEnabled(on);
        mTrialButton.setEnabled(on);
    }

    @Override
    protected void onPause() {
        super.onPause();
        mSeekbar.setEnabled(mSwitchbar.isChecked());
        mTest.stop();
    }

    @Override
    public void onTestStateChanged() {
        mTrialButton.setText(mTest.isPlaying() ? R.string.media_vibration_adjust_sync_stop_text
                : R.string.media_vibration_adjust_sync_play_text);
        if (!mTest.isPlaying()) {
            mSeekbar.setEnabled(mSwitchbar.isChecked());
        }
    }
}
