/*
 * Dynamic vibration for the ef60.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.dynvib;

import android.app.Application;

public class DynVibApp extends Application {
    private DynVibController mController;
    private MusicLedController mMusicLed;

    @Override
    public void onCreate() {
        super.onCreate();
        mController = new DynVibController(this);
        mController.start();
        // dynamic RGB illumination: independent of the dynamic vibration
        mMusicLed = new MusicLedController(this);
        mMusicLed.start();
    }

    DynVibController getController() {
        return mController;
    }
}
