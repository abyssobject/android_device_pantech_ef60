/*
 * Dynamic vibration for the ef60.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.dynvib;

import android.app.Application;

public class DynVibApp extends Application {
    private DynVibController mController;

    @Override
    public void onCreate() {
        super.onCreate();
        mController = new DynVibController(this);
        mController.start();
    }

    DynVibController getController() {
        return mController;
    }
}
