/*
 * Dynamic vibration for the ef60: the state of the volume panel row (SystemUI,
 * VolumeDialogDynamicVibrationViewBinder), as the Xperia media vibration stream row: whether it is
 * shown, the app the effect belongs to and its level 0..3. SystemUI sets the level with update().
 * Only the status bar may use it (android.permission.STATUS_BAR_SERVICE, see the manifest).
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.dynvib;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;

public class DynVibPanelProvider extends ContentProvider {
    static final String AUTHORITY = "org.lineageos.ef60.dynvib.panel";
    static final Uri URI = Uri.parse("content://" + AUTHORITY + "/state");

    private static final String COL_AVAILABLE = "available";
    private static final String COL_PACKAGE = "package";
    private static final String COL_LABEL = "label";
    private static final String COL_TITLE = "title";
    private static final String COL_LEVEL = "level";
    private static final String COL_MAX = "max";

    private DynVibController controller() {
        return getContext().getApplicationContext() instanceof DynVibApp app
                ? app.getController() : null;
    }

    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs,
            String sortOrder) {
        MatrixCursor c = new MatrixCursor(new String[] {
                COL_AVAILABLE, COL_PACKAGE, COL_LABEL, COL_TITLE, COL_LEVEL, COL_MAX});
        DynVibController ctl = controller();
        DynVibController.PanelState s = ctl != null ? ctl.panelState() : null;
        boolean available = s != null && s.available;
        c.addRow(new Object[] {
                available ? 1 : 0,
                s != null ? s.packageName : null,
                s != null ? s.label : null,
                getContext().getString(R.string.media_vibration_app_name),
                s != null ? s.level : DynVibController.LEVEL_DEFAULT,
                DynVibController.LEVEL_MAX});
        c.setNotificationUri(getContext().getContentResolver(), URI);
        return c;
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        DynVibController ctl = controller();
        Integer level = values != null ? values.getAsInteger(COL_LEVEL) : null;
        if (ctl == null || level == null) {
            return 0;
        }
        ctl.setPanelLevel(level);
        return 1;
    }

    @Override
    public String getType(Uri uri) {
        return null;
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        throw new UnsupportedOperationException();
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException();
    }
}
