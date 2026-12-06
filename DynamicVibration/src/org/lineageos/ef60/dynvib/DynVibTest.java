/*
 * Dynamic vibration for the ef60: the TEST button of the synchronisation block, as on the Xperia
 * page (MediaVibrationSettingsActivity): audio focus, media volume set to the middle step and the
 * effect at its highest level while it plays, a 16 s rhythm, then everything as it was.
 *
 * The Xperia plays res/raw/haptic_av_sync_test.wav (Sony's file, not redistributable). This plays
 * a signal made here with the same timing and levels as that file (measured: 16 hits, one per
 * second, alternating a strong ~100 Hz hit of ~50 ms and a weaker, brighter one of ~40 ms at about
 * 0.6 of its level). It is media like any other, so the vibration comes from the real conversion
 * in the audio HAL. Only ever started by a tap on the button.
 * SPDX-License-Identifier: Apache-2.0
 */
package org.lineageos.ef60.dynvib;

import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioTrack;
import android.os.Handler;
import android.os.Looper;

final class DynVibTest {
    private static final int RATE = 48000;
    private static final int HITS = 16;
    private static final int HIT_EVERY_MS = 1000;
    /** the Xperia waits a second between taking the focus and starting the sound */
    private static final int START_DELAY_MS = 1000;

    interface Listener {
        void onTestStateChanged();
    }

    private static final AudioAttributes ATTRS = new AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_MEDIA)
            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build();

    private final Context mContext;
    private final AudioManager mAudio;
    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final Listener mListener;

    private boolean mActive;
    private AudioTrack mTrack;
    private AudioFocusRequest mFocus;
    private int mVolumeBefore = -1;

    DynVibTest(Context context, Listener listener) {
        mContext = context.getApplicationContext();
        mAudio = mContext.getSystemService(AudioManager.class);
        mListener = listener;
    }

    private DynVibController controller() {
        return ((DynVibApp) mContext).getController();
    }

    boolean isPlaying() {
        return mActive;
    }

    void start() {
        if (mActive) {
            return;
        }
        mActive = true;
        mFocus = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                .setAudioAttributes(ATTRS)
                .setAcceptsDelayedFocusGain(true)
                .setWillPauseWhenDucked(false)
                .setOnAudioFocusChangeListener(change -> { })
                .build();
        mAudio.requestAudioFocus(mFocus);
        mVolumeBefore = mAudio.getStreamVolume(AudioManager.STREAM_MUSIC);
        controller().setTestActive(true);
        mListener.onTestStateChanged();
        mHandler.postDelayed(this::play, START_DELAY_MS);
    }

    private void play() {
        if (!mActive) {
            return;
        }
        int max = mAudio.getStreamMaxVolume(AudioManager.STREAM_MUSIC);
        int min = mAudio.getStreamMinVolume(AudioManager.STREAM_MUSIC);
        mAudio.setStreamVolume(AudioManager.STREAM_MUSIC, (max - min) / 2, 0);

        short[] pcm = rhythm();
        AudioTrack track = new AudioTrack.Builder()
                .setAudioAttributes(ATTRS)
                .setAudioFormat(new AudioFormat.Builder()
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .setSampleRate(RATE)
                        .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).build())
                .setTransferMode(AudioTrack.MODE_STATIC)
                .setBufferSizeInBytes(pcm.length * 2)
                .build();
        track.write(pcm, 0, pcm.length);
        track.setNotificationMarkerPosition(pcm.length / 2);
        track.setPlaybackPositionUpdateListener(new AudioTrack.OnPlaybackPositionUpdateListener() {
            @Override
            public void onMarkerReached(AudioTrack t) {
                if (t == mTrack) {
                    stop();
                }
            }

            @Override
            public void onPeriodicNotification(AudioTrack t) {
            }
        }, mHandler);
        mTrack = track;
        track.play();
    }

    void stop() {
        if (!mActive) {
            return;
        }
        mActive = false;
        mHandler.removeCallbacksAndMessages(null);
        AudioTrack track = mTrack;
        mTrack = null;
        if (track != null) {
            try {
                track.stop();
            } catch (IllegalStateException ignored) {
            }
            track.release();
        }
        if (mVolumeBefore >= 0) {
            mAudio.setStreamVolume(AudioManager.STREAM_MUSIC, mVolumeBefore, 0);
            mVolumeBefore = -1;
        }
        if (mFocus != null) {
            mAudio.abandonAudioFocusRequest(mFocus);
            mFocus = null;
        }
        controller().setTestActive(false);
        mListener.onTestStateChanged();
    }

    /** 16 hits, one per second: even ones strong and low, odd ones weaker and brighter. */
    private static short[] rhythm() {
        int every = RATE * HIT_EVERY_MS / 1000;
        short[] pcm = new short[every * HITS * 2];
        for (int h = 0; h < HITS; h++) {
            boolean strong = h % 2 == 0;
            int len = RATE * (strong ? 50 : 40) / 1000;
            int tail = len * 2;                  // decay after the hit
            double amp = strong ? 0.85 : 0.52;
            double phase = 0, phase2 = 0;
            for (int i = 0; i < len + tail; i++) {
                double t = (double) i / len;
                double f = strong ? 100 + 40 * Math.exp(-8 * t) : 100 + 30 * Math.exp(-8 * t);
                phase += 2 * Math.PI * f / RATE;
                phase2 += 2 * Math.PI * (strong ? 2 * f : 190) / RATE;
                double env = (i < len ? 1.0 : Math.exp(-4.0 * (i - len) / len))
                        * Math.min(1.0, i / (RATE * 0.001));
                double v = strong
                        ? Math.sin(phase) + 0.2 * Math.sin(phase2)
                        : 0.6 * Math.sin(phase) + 0.6 * Math.sin(phase2);
                v *= amp * env;
                short s = (short) Math.round(Math.max(-1, Math.min(1, v)) * 32767);
                int at = (h * every + i) * 2;
                pcm[at] = s;
                pcm[at + 1] = s;
            }
        }
        return pcm;
    }
}
