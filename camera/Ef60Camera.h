/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <deque>
#include <mutex>
#include <vector>

#include "CamssPipeline.h"
#include "HwCamera.h"
#include "metadata_utils.h"
#include "RawImage.h"

namespace android {
namespace hardware {
namespace camera {
namespace provider {
namespace implementation {
namespace hw {

// The two cameras of the Pantech IM-A900 on the mainline qcom-camss driver: RAW10
// Bayer frames from the VFE RDI path, debayered, scaled and white balanced on the
// CPU, with a software auto exposure driving the sensor's exposure/gain controls.
// See README.ef60.
struct Ef60Camera : public HwCamera {
    enum Id { kRear, kFront };
    struct Sensor;  // the fixed facts of one camera module, Ef60Camera.cpp

    explicit Ef60Camera(Id id);
    ~Ef60Camera() override;

    std::tuple<PixelFormat, BufferUsage, Dataspace, int32_t>
        overrideStreamParams(PixelFormat, BufferUsage, Dataspace) const override;

    bool configure(const CameraMetadata& sessionParams, size_t nStreams,
                   const Stream* streams, const HalStream* halStreams) override;
    void close() override;

    std::tuple<int64_t, int64_t, CameraMetadata, std::vector<StreamBuffer>,
               std::vector<DelayedStreamBuffer>>
        processCaptureRequest(CameraMetadata, Span<CachedStreamBuffer*>) override;

    int64_t getShutterTimestampNs() const override { return mShutterTimestampNs; }

    // metadata
    Span<const std::pair<int32_t, int32_t>> getTargetFpsRanges() const override;
    std::tuple<int32_t, int32_t, int32_t, int32_t> getAeCompensationRange() const override;
    Span<const Rect<uint16_t>> getAvailableThumbnailSizes() const override;
    bool isBackFacing() const override;
    std::pair<int, int> getSupportedFlashStrength() const override;
    float getMinimumFocusDistance() const override;
    float getAperture() const override;
    float getFocalLength() const override;
    std::tuple<int32_t, int32_t, int32_t> getMaxNumOutputStreams() const override;
    Span<const PixelFormat> getSupportedPixelFormats() const override;
    Span<const Rect<uint16_t>> getSupportedResolutions() const override;
    Span<const Rect<uint16_t>> getSupportedStillResolutions() const override;
    int64_t getMinFrameDurationNs() const override;
    int64_t getStallFrameDurationNs() const override;
    int64_t getStillStallDurationNs() const override;
    int32_t getSensorOrientation() const override;
    Rect<uint16_t> getSensorSize() const override;
    std::pair<float, float> getSensorPhysicalSize() const override;
    uint8_t getSensorColorFilterArrangement() const override;
    int32_t getSensorBlackLevel() const override;
    int32_t getSensorWhiteLevel() const override;
    std::pair<int32_t, int32_t> getSensorSensitivityRange() const override;
    std::pair<int64_t, int64_t> getSensorExposureTimeRange() const override;
    int64_t getSensorMaxFrameDuration() const override;

    std::pair<int32_t, int32_t> getDefaultTargetFpsRange(RequestTemplate) const override;
    int32_t getDefaultSensorSensitivity() const override;
    int64_t getDefaultSensorExpTime() const override;
    int64_t getDefaultSensorFrameDuration() const override;

private:
    struct StreamInfo {
        int32_t id;
        uint32_t blobBufferSize;
        PixelFormat format;
        bool narrowRange;       // 4:2:0 stream for a display/GLES consumer (BT601_625)
        bool still;             // JPEG larger than the streaming mode: taken in the still mode
        Rect<uint16_t> size;
        raw::Scaler scaler;     // from the streaming mode's frame (still: from the still mode's)
        // The rows of this stream are rows of that one (index in mStreams, -1: none),
        // from firstRow on: filled by that stream's conversion when a request has both.
        int rowsOf = -1;
        unsigned firstRow = 0;
    };

    // an exposure setting and the first frame it shows in
    struct Exposure {
        int32_t lines;
        int32_t gainCode;
        uint32_t firstSequence;
    };

    void applySettings(const CameraMetadata& settings);
    bool startStreaming();
    void setExposure(int32_t lines, int32_t gainCode, uint32_t sequence);
    void runAutoExposure(const raw::Stats& stats, const float wbGains[3], uint32_t sequence);
    void runAutoWhiteBalance(const raw::Stats& stats);
    CameraMetadata makeResultMetadata(const Exposure& exposure, const float wbGains[3]);
    // twin: a buffer of a stream whose rows are rows of this one (or nullptr); *twinOk
    // says whether it was filled
    bool fillBuffer(CachedStreamBuffer* csb, const StreamInfo& si, const raw::Scaler& scaler,
                    const CamssPipeline::Frame& frame, const raw::Tone& tone,
                    CachedStreamBuffer* twin = nullptr, const StreamInfo* twinSi = nullptr,
                    bool* twinOk = nullptr) const;
    const StreamInfo* streamInfoOf(CachedStreamBuffer* csb) const;
    void fillBuffers(Span<CachedStreamBuffer*> csbs, const CamssPipeline::Frame& frame,
                     bool stillFrame, const raw::Tone& tone, const CameraMetadata& resultMetadata,
                     std::vector<StreamBuffer>* outputBuffers,
                     std::vector<DelayedStreamBuffer>* delayedOutputBuffers,
                     uint64_t* pixels) const;
    // one frame in the sensor's full resolution mode for a request with a still JPEG
    std::tuple<int64_t, int64_t, CameraMetadata,
               std::vector<StreamBuffer>, std::vector<DelayedStreamBuffer>>
        processStillRequest(Span<CachedStreamBuffer*> csbs);
    float gainOf(int32_t gainCode) const;
    int32_t gainCodeOf(float gain) const;
    const raw::Mesh* rolloff() const;
    const float* ccm() const;
    void updateIlluminant(bool force);
    const raw::WhitePoints* white() const;
    // the camera light (rear camera only), see Torch.h
    bool torchWanted() const;       // ANDROID_FLASH_MODE_TORCH in the current settings
    bool flashForStill() const;     // the current settings want the light for a still picture
    void setLight(bool on);
    void updateLight();             // once per request

    const Sensor& mSensor;
    const raw::Geometry mGeometry;
    const raw::Geometry mStillGeometry;     // width 0: no still mode
    std::mutex mMutex;      // configure/close (binder threads) vs. the capture thread
    CamssPipeline mPipeline;
    std::vector<StreamInfo> mStreams;
    CameraMetadataMap mResultMap;   // the request settings every result repeats
    int64_t mShutterTimestampNs = 0;
    bool mFirstFrame = true;

    // request settings
    bool mAeAuto = true;
    bool mAwbAuto = true;
    int32_t mAeCompensation = 0;
    int64_t mManualExposureNs = 0;
    int32_t mManualSensitivity = 0;
    uint8_t mAeMode = 1;            // ANDROID_CONTROL_AE_MODE_ON
    uint8_t mFlashMode = 0;         // ANDROID_FLASH_MODE_OFF

    // Focus (rear camera, when the kernel has the lens actuator): contrast autofocus.
    // A scan steps the lens over its travel, coarse then fine around the best step,
    // and leaves it where the middle of the frame was sharpest.
    enum class AfScan { kIdle, kCoarse, kFine };
    void runAutoFocus(const CamssPipeline::Frame& frame);
    void startFocusScan(bool active);
    bool moveLens(int32_t position);
    float lensDiopters() const;
    int32_t lensForDiopters(float diopters) const;
    void readLensCalibration();
    // the module's own infinity and macro positions (EEPROM, through the actuator
    // driver's sysfs af_calibration), -1 while unknown
    int32_t mLensInfinity = -1;
    int32_t mLensMacro = -1;
    int32_t mAfLow = 0;             // scan range and coarse step of this scan
    int32_t mAfHigh = 0;
    int32_t mAfCoarseStep = 0;
    const bool mHasFocus;
    uint8_t mAfMode = 0;            // ANDROID_CONTROL_AF_MODE_OFF
    uint8_t mAfState = 0;           // ANDROID_CONTROL_AF_STATE_INACTIVE
    float mManualDiopters = 0;      // ANDROID_LENS_FOCUS_DISTANCE, for AF_MODE_OFF
    int32_t mLensPos;               // where the lens was told to be
    bool mLensApplied = false;      // ... since the stream was (re)started
    AfScan mAfScan = AfScan::kIdle;
    bool mAfScanActive = false;     // started by a trigger (AF_MODE_AUTO)
    bool mAfLocked = false;         // continuous modes: held by a trigger
    bool mAfFocused = false;        // result of the last scan
    bool mAfNeedScan = true;        // continuous modes: scan when the exposure has settled
    int32_t mAfScanEnd = 0;
    int32_t mAfScanStep = 0;
    int32_t mAfWait = 0;            // frames until the lens has settled
    int32_t mAfBestPos = 0;
    float mAfBest = 0;
    float mAfWorst = 0;
    float mAfReference = 0;         // sharpness after the last scan: the scene to compare with
    bool mAfReferenceLit = false;   // ... taken with the camera light on
    int32_t mAfChangedFrames = 0;

    // camera light
    const bool mHasFlash;
    bool mLightOn = false;
    bool mAeDark = false;           // AE at its limit and the picture still too dark (light off)
    bool mPrecapture = false;       // precapture metering sequence running
    bool mPrecaptureLight = false;  // the light is on for it, until the still picture
    int32_t mPrecaptureFrames = 0;

    // exposure
    std::deque<Exposure> mExposures;    // front: what the current frame was taken with
    int32_t mLines;
    int32_t mGainCode = 0;
    uint32_t mAeChangeSequence = 0;
    bool mAeChangePending = false;
    uint8_t mAeState;

    // white balance (gains relative to green)
    float mWbR = 1.0f;
    float mWbB = 1.0f;
    // the colour calibration in use: blended for a light at mIlluminant between A (0)
    // and D65 (1) that is mFluorescent (0..1) of the way to TL84, see updateIlluminant()
    float mIlluminant = 0.5f;
    float mFluorescent = 0.0f;
    raw::Mesh mMesh;
    float mCcm[9];
    bool mAwbPrimed = false;
    uint8_t mAwbState;

    // where the time of a request goes (logged every kPerfRequests requests)
    struct Perf {
        int64_t lastEndNs = 0;  // end of the previous request
        int64_t startNs = 0;    // first request of the interval
        int64_t waitNs = 0;     // waiting for the sensor's frame
        int64_t copyNs = 0;     // copying it out of the V4L2 buffer
        int64_t prepareNs = 0;  // statistics, AE/AWB, result metadata
        int64_t fillNs = 0;     // converting into the output buffers, made of:
        int64_t fenceNs = 0;    //   waiting for the buffer's acquire fence
        int64_t lockNs = 0;     //   mapping it
        int64_t convertNs = 0;  //   the conversion (computing and writing into the buffer)
        int64_t unlockNs = 0;   //   unmapping it
        int64_t streamConvertNs[4] = {};    // conversion time per stream
        uint32_t streamBuffers[4] = {};
        uint64_t pixels = 0;    // output pixels written
        uint32_t buffers = 0;
        uint32_t requests = 0;
        uint32_t firstSequence = 0;
    };
    mutable Perf mPerf;         // (fillBuffer() is const)

    // debug.ef60.camera.pattern: colour bars instead of the sensor's picture
    const uint8_t* testPattern(const raw::Geometry& geo, uint32_t bytesPerLine) const;
    mutable std::vector<uint8_t> mPattern;
};

}  // namespace hw
}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
