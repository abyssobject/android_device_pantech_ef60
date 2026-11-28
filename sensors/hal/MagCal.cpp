/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "MagCal.h"

#include <math.h>
#include <stdio.h>

namespace ef60 {

/*
 * Least squares sphere through the stored samples:
 *   |p|^2 = 2 c.p + (r^2 - |c|^2)   is linear in (2c, r^2 - |c|^2).
 * The samples are shifted by their mean first (the raw offsets are much larger than the field).
 */
bool MagCal::fit(double centre[3], double* radius, double* rms) const {
    if (mCount < kMinSamples) return false;

    double mean[3] = {0, 0, 0};
    for (size_t i = 0; i < mCount; i++)
        for (int k = 0; k < 3; k++) mean[k] += mSamples[i][k];
    for (int k = 0; k < 3; k++) mean[k] /= mCount;

    double m[4][5] = {};
    for (size_t i = 0; i < mCount; i++) {
        double row[4] = {mSamples[i][0] - mean[0], mSamples[i][1] - mean[1],
                         mSamples[i][2] - mean[2], 1.0};
        double rhs = row[0] * row[0] + row[1] * row[1] + row[2] * row[2];
        for (int a = 0; a < 4; a++) {
            for (int b = 0; b < 4; b++) m[a][b] += row[a] * row[b];
            m[a][4] += row[a] * rhs;
        }
    }
    // Gaussian elimination with partial pivoting
    for (int col = 0; col < 4; col++) {
        int pivot = col;
        for (int r = col + 1; r < 4; r++)
            if (fabs(m[r][col]) > fabs(m[pivot][col])) pivot = r;
        if (fabs(m[pivot][col]) < 1e-6) return false;
        if (pivot != col)
            for (int k = 0; k < 5; k++) {
                double t = m[col][k];
                m[col][k] = m[pivot][k];
                m[pivot][k] = t;
            }
        for (int r = 0; r < 4; r++) {
            if (r == col) continue;
            double f = m[r][col] / m[col][col];
            for (int k = col; k < 5; k++) m[r][k] -= f * m[col][k];
        }
    }
    double sol[4];
    for (int k = 0; k < 4; k++) sol[k] = m[k][4] / m[k][k];

    double c[3] = {sol[0] / 2, sol[1] / 2, sol[2] / 2};
    double r2 = sol[3] + c[0] * c[0] + c[1] * c[1] + c[2] * c[2];
    if (!(r2 > 0)) return false;
    double r = sqrt(r2);

    double sum = 0;
    for (size_t i = 0; i < mCount; i++) {
        double dx = mSamples[i][0] - mean[0] - c[0];
        double dy = mSamples[i][1] - mean[1] - c[1];
        double dz = mSamples[i][2] - mean[2] - c[2];
        double e = sqrt(dx * dx + dy * dy + dz * dz) - r;
        sum += e * e;
    }
    for (int k = 0; k < 3; k++) centre[k] = c[k] + mean[k];
    *radius = r;
    *rms = sqrt(sum / mCount);
    return true;
}

void MagCal::addSample(float x, float y, float z) {
    // only samples that differ from all stored ones (a phone at rest adds nothing)
    for (size_t i = 0; i < mCount; i++) {
        float dx = mSamples[i][0] - x, dy = mSamples[i][1] - y, dz = mSamples[i][2] - z;
        if (dx * dx + dy * dy + dz * dz < kMinDistance * kMinDistance) return;
    }
    size_t at;
    if (mCount < kMaxSamples) {
        at = mCount++;
    } else {
        at = mNext;
        mNext = (mNext + 1) % kMaxSamples;
    }
    mSamples[at][0] = x;
    mSamples[at][1] = y;
    mSamples[at][2] = z;

    double c[3], r, rms;
    if (!fit(c, &r, &rms)) return;

    // How much of the sphere do the samples cover? Range per axis relative to the radius.
    double lo[3], hi[3];
    for (int k = 0; k < 3; k++) lo[k] = hi[k] = mSamples[0][k];
    for (size_t i = 1; i < mCount; i++)
        for (int k = 0; k < 3; k++) {
            if (mSamples[i][k] < lo[k]) lo[k] = mSamples[i][k];
            if (mSamples[i][k] > hi[k]) hi[k] = mSamples[i][k];
        }
    double minSpan = 1e9, maxSpan = 0;
    for (int k = 0; k < 3; k++) {
        double span = (hi[k] - lo[k]) / r;
        if (span < minSpan) minSpan = span;
        if (span > maxSpan) maxSpan = span;
    }

    bool good = r >= kMinRadius && r <= kMaxRadius && rms <= 0.12 * r && minSpan >= 0.4 &&
                maxSpan >= 1.0;
    if (!good) {
        if (mCount == kMaxSamples && ++mBadFits >= kMaxBadFits) {
            // the stored samples do not lie on one sphere (the offsets changed, or a magnet
            // was near): start over
            mCount = 0;
            mNext = 0;
            mBadFits = 0;
        }
        return;
    }
    mBadFits = 0;
    int accuracy = (minSpan >= 1.0 && rms <= 0.06 * r) ? HIGH : MEDIUM;
    // a stored or earlier fit of the same quality is only replaced by a fit that differs
    double d = 0;
    for (int k = 0; k < 3; k++) d += (c[k] - mOffset[k]) * (c[k] - mOffset[k]);
    if (accuracy < mAccuracy && sqrt(d) < 0.25 * r) return;
    if (accuracy != mAccuracy || sqrt(d) > 1.0) mChanged = true;
    for (int k = 0; k < 3; k++) mOffset[k] = c[k];
    mRadius = r;
    mAccuracy = accuracy;
    mOffSphere = 0;
}

int MagCal::apply(float* x, float* y, float* z) {
    addSample(*x, *y, *z);
    if (mAccuracy == UNRELIABLE) return UNRELIABLE;

    *x -= static_cast<float>(mOffset[0]);
    *y -= static_cast<float>(mOffset[1]);
    *z -= static_cast<float>(mOffset[2]);

    // Far off the sphere for a while: the calibration no longer fits (or the field is disturbed).
    double len = sqrt(static_cast<double>(*x) * *x + static_cast<double>(*y) * *y +
                      static_cast<double>(*z) * *z);
    if (len < 0.5 * mRadius || len > 1.6 * mRadius) {
        if (mOffSphere < kMaxOffSphere) mOffSphere++;
    } else if (mOffSphere > 0) {
        mOffSphere--;
    }
    if (mOffSphere >= kMaxOffSphere) return LOW;
    return mAccuracy;
}

bool MagCal::load(const char* path) {
    FILE* f = fopen(path, "re");
    if (!f) return false;
    double o[3], r;
    int n = fscanf(f, "%lf %lf %lf %lf", &o[0], &o[1], &o[2], &r);
    fclose(f);
    if (n != 4 || !(r >= kMinRadius && r <= kMaxRadius)) return false;
    for (int k = 0; k < 3; k++) {
        if (!(fabs(o[k]) < 1e5)) return false;
        mOffset[k] = o[k];
    }
    mRadius = r;
    // from an earlier run: usable, but a new fit of any quality may replace it
    mAccuracy = MEDIUM;
    return true;
}

bool MagCal::save(const char* path) const {
    if (mAccuracy == UNRELIABLE) return false;
    char tmp[256];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= static_cast<int>(sizeof(tmp))) return false;
    FILE* f = fopen(tmp, "we");
    if (!f) return false;
    int n = fprintf(f, "%.3f %.3f %.3f %.3f\n", mOffset[0], mOffset[1], mOffset[2], mRadius);
    if (fclose(f) != 0 || n < 0) {
        remove(tmp);
        return false;
    }
    return rename(tmp, path) == 0;
}

}  // namespace ef60
