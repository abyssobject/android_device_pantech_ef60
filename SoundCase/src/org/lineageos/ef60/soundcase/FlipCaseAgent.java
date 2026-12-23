/*
 * Sound case for the ef60: stock FlipCaseAgent, the popup shown when a sound case is attached.
 * The steps the stock build reaches for a sound case (its getNextStep() always answers 6):
 *   2 "Sound Case":  picture, description, check box "Use Vibrating Speaker" (off);
 *                    Cancel -> 7, Next -> 6
 *   6 "Complete":    the result is sent when the popup is built; "do not show again"; Done
 *   7 "Cancel":      "do not show again"; No -> back to 2, Yes -> close, nothing is sent
 *   8 "Remove Case": shown when the case is detached while the popup is up; closes itself
 *                    after 4 s
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.soundcase;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.KeyguardManager;
import android.content.DialogInterface;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.util.Log;
import android.view.KeyEvent;
import android.view.View;
import android.widget.CheckBox;
import android.widget.TextView;
import android.widget.Toast;

public class FlipCaseAgent extends Activity {
    private static final String TAG = "FlipCaseAgent";

    private static final int STEP_PIEZO_SPEAKER = 2;
    private static final int STEP_SETUP_COMPLETED = 6;
    private static final int STEP_POPUP_CANCEL = 7;
    private static final int STEP_CASE_REMOVED = 8;
    private static final long POPUP_CLOSE_DELAY = 4000;

    private static final String STATE_STEP = "step";
    private static final String STATE_USE_PIEZO = "use_piezo";
    private static final String STATE_SEND_SOUND = "send_sound";

    private static FlipCaseAgent sInstance;

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final Runnable mPopupCloseCB = this::finish;

    private int mPopupStep = -1;
    private boolean mUsePiezoSpeaker;
    private boolean mSendSoundSetting;
    private boolean mPopupDisplayed;
    private boolean mRemovePopupDisplayed;
    private boolean mExiting;
    private AlertDialog mDialog;
    private CheckBox mCheck1;

    static FlipCaseAgent getInstance() {
        return sInstance;
    }

    boolean isPopupDisplayed() {
        return mPopupDisplayed;
    }

    boolean isRemovePopupDisplayed() {
        return mRemovePopupDisplayed;
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        sInstance = this;

        if (savedInstanceState != null && savedInstanceState.getInt(STATE_STEP, -1) > -1) {
            mPopupStep = savedInstanceState.getInt(STATE_STEP);
            mUsePiezoSpeaker = savedInstanceState.getBoolean(STATE_USE_PIEZO);
            mSendSoundSetting = savedInstanceState.getBoolean(STATE_SEND_SOUND);
            mPopupDisplayed = mPopupStep != STEP_CASE_REMOVED;
            mRemovePopupDisplayed = mPopupStep == STEP_CASE_REMOVED;
            return;
        }
        final Intent intent = getIntent();
        if (intent == null || !SoundCase.ACTION_FLIP_CASE_POPUP.equals(intent.getAction())
                || !SoundCase.CASE_TYPE_SOUND.equals(
                        intent.getStringExtra(SoundCase.EXTRA_FLIP_CASE_TYPE))) {
            Log.e(TAG, "onCreate() - Invalid access. finish!");
            finish();
            return;
        }
        mPopupStep = STEP_PIEZO_SPEAKER;
        mPopupDisplayed = true;
        mRemovePopupDisplayed = false;
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        super.onSaveInstanceState(outState);
        outState.putInt(STATE_STEP, mPopupStep);
        outState.putBoolean(STATE_USE_PIEZO, mUsePiezoSpeaker);
        outState.putBoolean(STATE_SEND_SOUND, mSendSoundSetting);
    }

    /* The dialog is taken down while the activity is paused and put up again when it resumes,
     * as the stock activity does. */
    @Override
    protected void onResume() {
        super.onResume();
        if (mPopupStep > -1 && mDialog == null && !isFinishing()) {
            showStep(mPopupStep);
        }
    }

    @Override
    protected void onPause() {
        super.onPause();
        dismissDialog();
    }

    @Override
    protected void onDestroy() {
        mHandler.removeCallbacks(mPopupCloseCB);
        dismissDialog();
        if (sInstance == this) {
            sInstance = null;
        }
        mPopupDisplayed = false;
        mRemovePopupDisplayed = false;
        super.onDestroy();
    }

    /* The stock popup takes the Home key itself (a window flag of the Pantech framework): a
     * toast, the result so far is sent, and it closes. The platform reports Home to the activity
     * it leaves this way. It also reports it for a popup that is started while the display is
     * off or behind the lock screen, as at boot with the case attached (the pause is then the
     * device sleeping or locked, not Home): that popup stays and is put up again when it can
     * be seen. */
    @Override
    protected void onUserLeaveHint() {
        super.onUserLeaveHint();
        if (mExiting || isFinishing() || mPopupStep < 0
                || !getSystemService(PowerManager.class).isInteractive()
                || getSystemService(KeyguardManager.class).isKeyguardLocked()) {
            return;
        }
        Toast.makeText(this, R.string.exit_toast_msg, Toast.LENGTH_SHORT).show();
        sendResult();
        exit();
    }

    private void exit() {
        mExiting = true;
        finish();
    }

    private void dismissDialog() {
        if (mDialog != null) {
            mDialog.setOnDismissListener(null);
            mDialog.dismiss();
            mDialog = null;
        }
        mCheck1 = null;
    }

    private void sendResult() {
        if (mSendSoundSetting) {
            SoundCase.sendPiezoSpeakerSetting(this, mUsePiezoSpeaker);
            mSendSoundSetting = false;
        }
    }

    /** stock displayRemovedPopup() */
    void displayRemovedPopup() {
        mPopupDisplayed = false;
        mRemovePopupDisplayed = true;
        showStep(STEP_CASE_REMOVED);
        mHandler.postDelayed(mPopupCloseCB, POPUP_CLOSE_DELAY);
    }

    private View setupPopupBody(int step) {
        final String item = getString(R.string.item_sound);
        final View body;

        if (step == STEP_PIEZO_SPEAKER) {
            body = getLayoutInflater().inflate(R.layout.piezo_speaker, null);
            mCheck1 = body.findViewById(R.id.chkOption1);
            mCheck1.setChecked(mUsePiezoSpeaker);
            body.findViewById(R.id.txtCheckDesc1).setOnClickListener(v -> mCheck1.toggle());
            return body;
        }
        body = getLayoutInflater().inflate(R.layout.popup_message, null);
        final TextView description = body.findViewById(R.id.txtDescription);
        final TextView checkDescription = body.findViewById(R.id.txtCheckDesc1);
        mCheck1 = body.findViewById(R.id.chkOption1);
        switch (step) {
            case STEP_SETUP_COMPLETED:
                description.setText(getString(R.string.done_desc, item));
                break;
            case STEP_POPUP_CANCEL:
                description.setText(String.format(getString(R.string.cancel_desc), item));
                break;
            case STEP_CASE_REMOVED:
            default:
                description.setText(
                        getString(R.string.removed_desc, getString(R.string.removed_sound)));
                mCheck1.setVisibility(View.GONE);
                checkDescription.setVisibility(View.GONE);
                mCheck1 = null;
                return body;
        }
        mCheck1.setChecked(false);
        checkDescription.setText(String.format(getString(R.string.check_dismiss), item));
        checkDescription.setOnClickListener(v -> mCheck1.toggle());
        return body;
    }

    private void showStep(int step) {
        int title;
        int positive;
        int negative = 0;

        dismissDialog();
        mPopupStep = step;
        switch (step) {
            case STEP_PIEZO_SPEAKER:
                // stock clearData()
                mSendSoundSetting = false;
                title = R.string.title_sound;
                negative = R.string.cancel;
                positive = R.string.next;
                break;
            case STEP_SETUP_COMPLETED:
                title = R.string.title_done;
                positive = R.string.done;
                sendResult();
                break;
            case STEP_POPUP_CANCEL:
                title = R.string.title_cancel;
                negative = R.string.no;
                positive = R.string.yes;
                break;
            case STEP_CASE_REMOVED:
            default:
                title = R.string.title_removed;
                positive = R.string.close;
                sendResult();
                break;
        }

        final AlertDialog.Builder builder = new AlertDialog.Builder(this)
                .setTitle(title)
                .setView(setupPopupBody(step))
                .setCancelable(false)
                .setPositiveButton(positive, (dialog, which) -> nextStep())
                .setOnKeyListener(this::onDialogKey);
        if (negative != 0) {
            builder.setNegativeButton(negative, (dialog, which) -> prevStep());
        }
        mDialog = builder.create();
        mDialog.show();
    }

    /** stock mDialogKeyListener: Back, released within half a second, is the negative button */
    private boolean onDialogKey(DialogInterface dialog, int keyCode, KeyEvent event) {
        if (keyCode == KeyEvent.KEYCODE_BACK && event.getAction() == KeyEvent.ACTION_UP
                && event.getEventTime() - event.getDownTime() < 500) {
            prevStep();
            return true;
        }
        return false;
    }

    private boolean isChecked() {
        return mCheck1 != null && mCheck1.isChecked();
    }

    /** stock nextStep(): the positive button */
    private void nextStep() {
        switch (mPopupStep) {
            case STEP_PIEZO_SPEAKER:
                // stock saveData()
                mSendSoundSetting = true;
                mUsePiezoSpeaker = isChecked();
                showStep(STEP_SETUP_COMPLETED);
                break;
            case STEP_SETUP_COMPLETED:
            case STEP_POPUP_CANCEL:
                SoundCase.setDismissSound(this, isChecked());
                exit();
                break;
            case STEP_CASE_REMOVED:
            default:
                mHandler.removeCallbacks(mPopupCloseCB);
                exit();
                break;
        }
    }

    /** stock prevStep(): the negative button and Back */
    private void prevStep() {
        switch (mPopupStep) {
            case STEP_PIEZO_SPEAKER:
                showStep(STEP_POPUP_CANCEL);
                break;
            case STEP_POPUP_CANCEL:
                showStep(STEP_PIEZO_SPEAKER);
                break;
            default:
                exit();
                break;
        }
    }
}
