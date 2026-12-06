/*
 * Dynamic vibration for the ef60: the ongoing notification shown while the vibration is syncing
 * with media audio, as the Xperia app does (MediaVibration.apk, MediaVibrationNotification):
 * channel "Notification while vibration syncing" (low importance, no lights, no vibration, no
 * badge, secret on the lock screen), title "Vibration syncing with media audio", text "Tap to learn
 * more", the Xperia's small icon and logo, ongoing; a tap opens the Dynamic Vibration page.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.dynvib;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.res.Resources;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.util.TypedValue;
import android.view.ContextThemeWrapper;

final class DynVibNotification {
    private static final String CHANNEL_ID = "MEDIA_VIBRATION";
    private static final int NOTIFICATION_ID = 2;

    private final Context mContext;
    private final NotificationManager mManager;
    private Bitmap mLargeIcon;
    private boolean mShown;

    DynVibNotification(Context context) {
        mContext = context;
        mManager = context.getSystemService(NotificationManager.class);
        NotificationChannel channel = new NotificationChannel(CHANNEL_ID,
                context.getString(R.string.media_vibration_channel_text),
                NotificationManager.IMPORTANCE_LOW);
        channel.enableLights(false);
        channel.enableVibration(false);
        channel.setShowBadge(false);
        channel.setLockscreenVisibility(Notification.VISIBILITY_SECRET);
        channel.setBlockable(true);
        mManager.createNotificationChannel(channel);
    }

    void show() {
        if (mShown) {
            return;
        }
        Resources res = mContext.getResources();
        Intent page = new Intent(mContext, DynVibSettingsActivity.class)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        PendingIntent open = PendingIntent.getActivity(mContext, 0, page,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        Notification n = new Notification.Builder(mContext, CHANNEL_ID)
                .setSmallIcon(R.drawable.media_vibration_small)
                .setTicker(res.getString(R.string.media_vibration_app_name))
                .setContentTitle(res.getString(R.string.media_vibration_notification_title_text))
                .setContentText(res.getString(R.string.media_vibration_notification_desc_text))
                .setLargeIcon(largeIcon())
                .setColor(accentColor())
                .setOngoing(true)
                .setVisibility(Notification.VISIBILITY_SECRET)
                .setContentIntent(open)
                .build();
        mManager.notify(NOTIFICATION_ID, n);
        mShown = true;
    }

    void hide() {
        if (!mShown) {
            return;
        }
        mManager.cancel(NOTIFICATION_ID);
        mShown = false;
    }

    private Bitmap largeIcon() {
        if (mLargeIcon == null) {
            mLargeIcon = BitmapFactory.decodeResource(mContext.getResources(),
                    R.drawable.media_vibration_logo);
        }
        return mLargeIcon;
    }

    private int accentColor() {
        Context themed = new ContextThemeWrapper(mContext,
                android.R.style.Theme_DeviceDefault_Settings);
        TypedValue accent = new TypedValue();
        themed.getTheme().resolveAttribute(android.R.attr.colorAccent, accent, true);
        return accent.data;
    }
}
