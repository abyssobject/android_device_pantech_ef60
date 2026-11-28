/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Hard iron calibration of the magnetometer. The ADSP Sensor Manager delivers the MS-3R data
 * with the sensor's (large, per unit) offsets and this ADSP has no magnetometer calibration
 * service, so the offsets are estimated here: a sphere is fitted to samples taken in different
 * orientations and its centre is subtracted. No soft iron (scale) correction.
 * Plain C++ without Android dependencies (tested on the build host, see tests/).
 */

#pragma once

#include <stddef.h>

namespace ef60 {

class MagCal {
  public:
    // Accuracy as in Android's SensorStatus: 0 unreliable, 1 low, 2 medium, 3 high.
    enum { UNRELIABLE = 0, LOW = 1, MEDIUM = 2, HIGH = 3 };

    // Raw sample in uT; replaced by the calibrated value. Returns the accuracy.
    int apply(float* x, float* y, float* z);

    // Stored calibration (offset in uT, field strength in uT). Returns false when not usable.
    bool load(const char* path);
    bool save(const char* path) const;

    // True once after every accepted new fit (the caller saves then).
    bool takeChanged() {
        bool c = mChanged;
        mChanged = false;
        return c;
    }

    bool calibrated() const { return mAccuracy > UNRELIABLE; }
    void offset(float out[3]) const {
        for (int i = 0; i < 3; i++) out[i] = static_cast<float>(mOffset[i]);
    }
    float radius() const { return static_cast<float>(mRadius); }

  private:
    static constexpr size_t kMaxSamples = 64;
    static constexpr size_t kMinSamples = 16;
    static constexpr float kMinDistance = 6.0f;   // uT between stored samples
    static constexpr double kMinRadius = 15.0;    // uT, plausible geomagnetic field strength
    static constexpr double kMaxRadius = 90.0;
    static constexpr int kMaxBadFits = 8;         // full buffer, no fit: start over
    static constexpr int kMaxOffSphere = 100;     // samples far from the sphere: demote

    bool fit(double centre[3], double* radius, double* rms) const;
    void addSample(float x, float y, float z);

    float mSamples[kMaxSamples][3] = {};
    size_t mCount = 0;
    size_t mNext = 0;
    int mBadFits = 0;
    int mOffSphere = 0;

    double mOffset[3] = {0, 0, 0};
    double mRadius = 0;
    int mAccuracy = UNRELIABLE;
    bool mChanged = false;
};

}  // namespace ef60
