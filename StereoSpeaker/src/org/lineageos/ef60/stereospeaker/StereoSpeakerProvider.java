/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

package org.lineageos.ef60.stereospeaker;

import android.content.Context;
import android.media.AudioManager;

import com.android.settingslib.drawer.EntriesProvider;
import com.android.settingslib.drawer.EntryController;
import com.android.settingslib.drawer.ProviderSwitch;

import java.util.Collections;
import java.util.List;

/**
 * Settings > Sound > Stereo speaker. The state lives in the primary audio HAL (it keeps it in a
 * property and applies it at once); this only asks and tells it.
 */
public class StereoSpeakerProvider extends EntriesProvider {
    private static final String KEY = "ef60_stereo_speaker";
    /** Settings > Sound (SettingsLib CategoryKey.CATEGORY_SOUND; that class is not in the Tile library) */
    private static final String CATEGORY_SOUND = "com.android.settings.category.ia.sound";
    /** below "Dynamic vibration" (-176) */
    private static final int ORDER = -175;

    @Override
    protected List<? extends EntryController> createEntryControllers() {
        return Collections.singletonList(new Controller(getContext()));
    }

    private static final class Controller extends EntryController implements ProviderSwitch {
        private final Context mContext;

        Controller(Context context) {
            mContext = context;
        }

        private boolean read() {
            final AudioManager audio = mContext.getSystemService(AudioManager.class);
            final String reply = audio != null ? audio.getParameters(KEY) : null;
            return reply != null && reply.contains(KEY + "=1");
        }

        @Override
        public String getKey() {
            return KEY;
        }

        @Override
        protected MetaData getMetaData() {
            return new MetaData(CATEGORY_SOUND)
                    .setOrder(ORDER)
                    .setTitle(R.string.stereo_speaker_title)
                    .setSummary(R.string.stereo_speaker_summary);
        }

        @Override
        public boolean isSwitchChecked() {
            return read();
        }

        @Override
        public boolean onSwitchCheckedChanged(boolean checked) {
            final AudioManager audio = mContext.getSystemService(AudioManager.class);
            if (audio == null) {
                return false;
            }
            audio.setParameters(KEY + "=" + (checked ? "1" : "0"));
            return read() == checked;
        }

        @Override
        public String getSwitchErrorMessage(boolean attemptedChecked) {
            return mContext.getString(R.string.stereo_speaker_error);
        }
    }
}
