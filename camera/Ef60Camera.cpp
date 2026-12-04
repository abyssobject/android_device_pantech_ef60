/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Stream negotiation (overrideStreamParams) and the JPEG path follow
 * BaseQemuCamera/MinigbmQemuCamera of the goldfish camera HAL,
 * Copyright (C) 2023-2025 The Android Open Source Project, Apache-2.0.
 */

#define FAILURE_DEBUG_PREFIX "Ef60Camera"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <memory>
#include <string>

#include <linux/media-bus-format.h>
#include <linux/videodev2.h>

#include <cutils/properties.h>
#include <log/log.h>
#include <system/camera_metadata.h>
#include <ui/GraphicBufferMapper.h>
#include <ui/GraphicTypes.h>

#include "ChromatixTables.h"
#include "Ef60Camera.h"
#include "Torch.h"

#include "debug.h"
#include "yuv.h"

namespace android {
namespace hardware {
namespace camera {
namespace provider {
namespace implementation {
namespace hw {

struct Ef60Camera::Sensor {
    CamssPipeline::Config pipeline;
    uint8_t redX, redY;             // parity of the red pixels in the Bayer pattern
    uint8_t colorFilterArrangement;
    int32_t maxExposureLines;       // V4L2_CID_EXPOSURE is 1..max, in lines
    double lineTimeNs;
    int32_t maxGainCode;            // largest V4L2_CID_ANALOGUE_GAIN value, 0: no gain control
    // The two gain laws of the vendor sensor libraries:
    //   gainUnity > 0: gain = code / gainUnity, codes gainUnity..max (S5K6B2YX: 32 = 1x)
    //   gainUnity = 0: gain = 256 / (256 - code), codes 0..max (IMX135)
    int32_t gainUnity;
    int32_t blackLevel;             // of kWhiteLevel
    bool backFacing;
    int32_t orientation;
    float focalLength;              // mm
    float aperture;
    float physicalWidth, physicalHeight;    // mm
    Span<const Rect<uint16_t>> resolutions;
    // Full resolution mode, used for one frame when a JPEG larger than the
    // streaming mode is asked for (stillWidth 0: the sensor has none)
    uint32_t stillWidth, stillHeight;
    int32_t stillMaxExposureLines;
    double stillLineTimeNs;
    Span<const Rect<uint16_t>> stillResolutions;    // JPEG sizes taken in that mode
    // The vendor's colour calibration of the module (ChromatixTables.h): lens roll-off
    // meshes (chromatix::Light) and colour correction matrices (chromatix::Matrix) for
    // its calibration lights, blended by where the white balance sits between them
    // (updateIlluminant()).
    const float (*rolloffs)[chromatix::kChannels][raw::kMeshWidth * raw::kMeshHeight];
    const float (*ccms)[9];
    const raw::WhitePoints* white;  // grey under A, TL84, D50, D65: for the white balance
};

namespace {
constexpr int kFps = 30;    // both sensor modes run at a fixed 30 fps
constexpr int64_t kOneSecondNs = 1000000000;
constexpr int64_t kFrameDurationNs = kOneSecondNs / kFps;
constexpr int32_t kWhiteLevel = 1023;   // 10-bit sensors
constexpr int32_t kBaseSensitivity = 100;   // ISO at analogue gain 1x (a convention, not measured)

// Not measured on the device: an upper estimate of the JPEG encoding time of
// the largest size on one Krait core.
constexpr int64_t kJpegStallNs = 300000000;

// Conventional mounting of a phone's cameras. NOT verified against a picture
// taken with this HAL: if the image comes out rotated, these are the values to fix.
constexpr int32_t kRearSensorOrientation = 90;
constexpr int32_t kFrontSensorOrientation = 270;

// Frames between writing an exposure/gain control and the first frame taken
// with it. An assumption (the usual two frames of a rolling shutter sensor), not
// measured on these sensors.
constexpr uint32_t kExposureLatencyFrames = 2;
// The auto exposure looks at the picture again this many frames after a change,
// so that it never corrects twice for the same error.
constexpr int32_t kAeSettleFrames = kExposureLatencyFrames + 2;
constexpr float kAeTargetLuma = 0.18f;  // mean linear level of the frame
constexpr float kAeEnterBandEv = 0.15f; // converged when the error gets below this,
constexpr float kAeLeaveBandEv = 0.30f; // searching again when it exceeds this
constexpr float kAeDamping = 0.8f;      // part of the error (in EV) corrected in one step
constexpr float kAeCompensationStepEv = 0.5f;

constexpr float kAwbEnterBand = 0.03f;  // relative error of the gains, as for AE
constexpr float kAwbLeaveBand = 0.08f;
constexpr float kAwbDamping = 0.15f;
constexpr float kAwbMaxGain = 4.0f;
constexpr float kAwbMinGreyFraction = 0.02f;    // of the statistics cells
// the calibration is blended anew when the light has moved this far (1 = from one
// calibration light to the next)
constexpr float kIlluminantStep = 0.1f;
constexpr int kAwbDefaultWhitePoint = 2;        // D50 (white points: A, TL84, D50, D65)

// Keep below kFatalDeadlineMs of CameraDeviceSession.cpp: a flush waits for the
// request in progress.
// (two attempts of at most this long each, plus the restart, stay below it)
constexpr int kFirstFrameTimeoutMs = 1000;  // sensor power-up and stream start
constexpr int kFrameTimeoutMs = 500;
constexpr int kCaptureAttempts = 2;
constexpr useconds_t kRestartPauseUs = 150000;  // rails and reset settle before the next power-up
constexpr unsigned kFenceTimeoutMs = 100;
// buffers up to this size stay mapped (CachedStreamBuffer::keepMapped())
constexpr uint32_t kKeepMappedPixels = 1920 * 1088;
constexpr uint32_t kPerfRequests = 60;      // one "perf" log line per this many requests

// Still mode (a JPEG larger than the streaming mode): two V4L2 buffers of
// 16.4 MB instead of four, the third frame after the mode change is the one
// taken, and the whole detour is announced as the stall of those sizes (measured
// on the device: see the "still" log line).
// Focus actuator (WV560, kernel drivers/media/i2c/wv560.c): positions 0..1023 of its
// hall sensor. The lens follows a target within 2 units from 70 to 1020 (66 is the
// mechanical end), and rests near 380 without power (measured 2026-12-02).
constexpr int32_t kLensMin = 70;
constexpr int32_t kLensMax = 1020;
constexpr int32_t kLensRest = 380;
// The module EEPROM holds its infinity and macro positions (this phone: 378, the rest
// position, and 744; kernel wv560.c reads them, sysfs af_calibration). With them the
// scan covers infinity..macro plus a margin for the module's tolerances instead of the
// whole travel (finer steps, shorter scan), and the distance scale is 0 diopters at
// infinity, kLensMaxDiopters at macro. The macro distance (10 cm) is the usual value for
// such modules, not a measurement: LENS_INFO_FOCUS_DISTANCE_CALIBRATION stays
// UNCALIBRATED. Without calibration: the whole travel, 0 at kLensMin.
constexpr float kLensMaxDiopters = 10.0f;
constexpr int32_t kAfCalMargin = 40;
constexpr const char* kLensCalDir = "/sys/bus/i2c/drivers/wv560";
constexpr int32_t kAfCoarseIntervals = 10;  // 11 positions over the scan range
constexpr int32_t kAfFineDivider = 5;       // fine step = coarse step / this
constexpr int32_t kAfSettleFrames = 2;      // frames after a move that are not measured
// "in focus": the sharpest position is this much sharper than the dullest one; a scene
// without detail (a plain wall) changes less over the travel (0.72..0.85, focus-drv1)
constexpr float kAfMinContrastRatio = 1.5f;
// continuous modes: the picture's sharpness has left the last scan's by this factor,
// for this many frames -> the scene has changed, scan again
constexpr float kAfSceneChange = 0.35f;
constexpr int32_t kAfSceneChangeFrames = 20;

// Camera light as a flash: on from the precapture trigger, so that the AE meters the lit
// scene, until the still picture. The precapture sequence takes at least this many frames
// (the light is in none of the frames the AE has seen so far) ...
constexpr int32_t kPrecaptureMinFrames = kAeSettleFrames + 2;
// ... and an application that never takes its picture loses the light after this many.
constexpr int32_t kPrecaptureLightFrames = 5 * kFps;
// the picture needs this much more exposure than the sensor has: "dark" for auto flash
constexpr float kAeDarkEv = 1.0f;
constexpr uint32_t kStillBuffers = 2;
constexpr int kStillSkipFrames = 2;
constexpr int64_t kStillStallNs = 1500000000;

int64_t monotonicNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * INT64_C(1000000000) + ts.tv_nsec;
}

// All sizes fit into the sensor image; other aspect ratios are centre crops.
// 176x144 is the "low" camcorder profile of media_profiles_V1_0.xml.
// (1600x1200 is a JPEG size only, see kRearStillResolutions: as a preview it cost 19-21 ms
// per frame to write, and with the 1280x720 stream of a recording 46-58 ms - 15 fps - while
// the camera app shows the preview on 786x1047 pixels of the panel)
const Rect<uint16_t> kRearResolutions[] = {
    {176, 144}, {320, 240}, {640, 480}, {1280, 720}, {1280, 960},
};
const Rect<uint16_t> kFrontResolutions[] = {
    {176, 144}, {320, 240}, {640, 480}, {1280, 720}, {1920, 1080},
};
// JPEG only. 1600x1200 comes from the streaming mode's frame; the larger ones are
// taken in the IMX135's full resolution mode (4208x3120, 24 fps): the whole sensor
// and the 8 megapixel size of the same 4:3 shape.
const Rect<uint16_t> kRearStillResolutions[] = {
    {1600, 1200}, {3264, 2448}, {4208, 3120},
};
const Rect<uint16_t> kThumbnailSizes[] = {
    {0, 0}, {160, 120}, {320, 180}, {320, 240},
};

// Lens facts are those of the vendor camera library; the kernel side (entities,
// formats, control ranges, line times) was read from the running driver.
const Ef60Camera::Sensor kSensors[] = {
    {   // Ef60Camera::kRear: Sony IMX135, 2x2 binned mode
        .pipeline = {
            .sensorEntity = "imx135 ", .csiphy = 0, .csid = 0,
            .width = 2104, .height = 1560,
            .mbusCode = MEDIA_BUS_FMT_SBGGR10_1X10, .fourcc = V4L2_PIX_FMT_SBGGR10P,
            .numBuffers = 0,
            .lensEntity = "wv560 ",
        },
        .redX = 1, .redY = 1,
        .colorFilterArrangement = ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_BGGR,
        .maxExposureLines = 1932,
        .lineTimeNs = 4572 / 265.6e6 * 1e9,
        .maxGainCode = 224,     // gain = 256 / (256 - code): 1x..8x
        .gainUnity = 0,
        .blackLevel = 64,
        .backFacing = true,
        .orientation = kRearSensorOrientation,
        .focalLength = 4.24f, .aperture = 2.2f,
        .physicalWidth = 4.71f, .physicalHeight = 3.49f,    // 1.12 um pixels
        .resolutions = kRearResolutions,
        // the driver's second mode: frame length 3276 lines, pixel rate 359.68 MHz
        .stillWidth = 4208, .stillHeight = 3120,
        .stillMaxExposureLines = 3272,
        .stillLineTimeNs = 4572 / 359.68e6 * 1e9,
        .stillResolutions = kRearStillResolutions,
        .rolloffs = chromatix::k_imx135_rolloff,
        .ccms = chromatix::k_imx135_ccm,
        .white = &chromatix::k_imx135_white,
    },
    {   // Ef60Camera::kFront: Samsung S5K6B2YX
        .pipeline = {
            .sensorEntity = "s5k6b2yx ", .csiphy = 2, .csid = 2,
            .width = 1920, .height = 1088,
            .mbusCode = MEDIA_BUS_FMT_SGBRG10_1X10, .fourcc = V4L2_PIX_FMT_SGBRG10P,
        },
        .redX = 0, .redY = 1,
        .colorFilterArrangement = ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GBRG,
        .maxExposureLines = 1112,
        .lineTimeNs = 2152 / 73.2e6 * 1e9,
        .maxGainCode = 512,     // gain = code / 32: 1x..16x (vendor library limits)
        .gainUnity = 32,
        .blackLevel = 64,       // ASSUMED equal to the rear sensor, not measured
        .backFacing = false,
        .orientation = kFrontSensorOrientation,
        .focalLength = 1.86f, .aperture = 2.4f,
        .physicalWidth = 2.57f, .physicalHeight = 1.46f,    // 1.34 um pixels
        .resolutions = kFrontResolutions,
        .rolloffs = chromatix::k_s5k6b2yx_rolloff,
        .ccms = chromatix::k_s5k6b2yx_ccm,
        .white = &chromatix::k_s5k6b2yx_white,
    },
};

// Both cameras go through ispif0/rdi0/video0: the one that holds the pipeline.
std::mutex gOwnerMutex;
const Ef60Camera* gOwner = nullptr;

constexpr BufferUsage usageOr(const BufferUsage a, const BufferUsage b) {
    return static_cast<BufferUsage>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
}

constexpr bool usageTest(const BufferUsage a, const BufferUsage b) {
    return (static_cast<uint64_t>(a) & static_cast<uint64_t>(b)) != 0;
}

bool findEntry(const camera_metadata_t* const raw, const uint32_t tag,
               camera_metadata_ro_entry_t* const entry) {
    return !find_camera_metadata_ro_entry(raw, tag, entry) && (entry->count > 0);
}
}  // namespace

Ef60Camera::Ef60Camera(const Id id)
        : mSensor(kSensors[id])
        , mGeometry{uint16_t(mSensor.pipeline.width), uint16_t(mSensor.pipeline.height),
                    mSensor.redX, mSensor.redY, uint8_t(mSensor.blackLevel >> 2)}
        // (the driver declares the same Bayer order for both modes)
        , mStillGeometry{uint16_t(mSensor.stillWidth), uint16_t(mSensor.stillHeight),
                         mSensor.redX, mSensor.redY, uint8_t(mSensor.blackLevel >> 2)}
        , mHasFocus(mSensor.pipeline.lensEntity &&
                    CamssPipeline::entityPresent(mSensor.pipeline.lensEntity))
        , mLensPos(kLensRest)
        , mHasFlash(mSensor.backFacing && torch::present())
        , mLines(mSensor.maxExposureLines / 4)
        , mAeState(ANDROID_CONTROL_AE_STATE_SEARCHING)
        , mAwbState(ANDROID_CONTROL_AWB_STATE_SEARCHING) {
    updateIlluminant(true);
}

Ef60Camera::~Ef60Camera() {
    close();
}

std::tuple<PixelFormat, BufferUsage, Dataspace, int32_t>
Ef60Camera::overrideStreamParams(const PixelFormat format,
                                 const BufferUsage usage,
                                 const Dataspace dataspace) const {
    // ef60: CPU_WRITE only. The frames are written by software; the minigbm allocator of this
    // device refuses CAMERA_OUTPUT for RGBA_8888 ("Unsupported combination", every dequeue of
    // the preview stream failed: p41, 2026-12-01).
    constexpr BufferUsage kExtraUsage = BufferUsage::CPU_WRITE_OFTEN;

    switch (format) {
    case PixelFormat::IMPLEMENTATION_DEFINED:
        // EXPERIMENT debug.ef60.camera.yuv=1: 4:2:0 for every such stream (preview, the
        // app's GLES input). Writing into a gralloc buffer is what a request costs - about
        // 0.4 GB/s per thread into that memory, 19-21 ms for the 7.7 MB of a 1600x1200 RGBA
        // picture (camperf4) - and 4:2:0 is 1.5 bytes per pixel instead of 4.
        // Narrow range BT.601 (BT601_625): Mesa samples a YUV buffer as narrow range whatever
        // its dataspace says, and so does the default colour conversion of an MDP5 plane.
        if (usageTest(usage, BufferUsage::VIDEO_ENCODER)) {
            return {PixelFormat::YCBCR_420_888, usageOr(usage, kExtraUsage),
                    Dataspace::JFIF, 8};
        } else if (property_get_bool("debug.ef60.camera.yuv", false)) {
            return {PixelFormat::YCBCR_420_888, usageOr(usage, kExtraUsage),
                    Dataspace::BT601_625, 4};
        } else {
            return {PixelFormat::RGBA_8888, usageOr(usage, kExtraUsage),
                    Dataspace::UNKNOWN, 4};
        }

    case PixelFormat::YCBCR_420_888:
        return {PixelFormat::YCBCR_420_888, usageOr(usage, kExtraUsage),
                Dataspace::JFIF, usageTest(usage, BufferUsage::VIDEO_ENCODER) ? 8 : 4};

    case PixelFormat::RGBA_8888:
        return {PixelFormat::RGBA_8888, usageOr(usage, kExtraUsage),
                Dataspace::UNKNOWN, usageTest(usage, BufferUsage::VIDEO_ENCODER) ? 8 : 4};

    case PixelFormat::BLOB:
        switch (dataspace) {
        case Dataspace::JFIF:
            return {PixelFormat::BLOB, usageOr(usage, kExtraUsage),
                    Dataspace::JFIF, 4};  // JPEG
        default:
            return {format, usage, dataspace, FAILURE(kErrorBadDataspace)};
        }

    default:
        return {format, usage, dataspace, FAILURE(kErrorBadFormat)};
    }
}

bool Ef60Camera::configure(const CameraMetadata& sessionParams,
                           const size_t nStreams,
                           const Stream* streams,
                           const HalStream* halStreams) {
    std::lock_guard<std::mutex> guard(mMutex);

    std::vector<StreamInfo> newStreams(nStreams);
    for (size_t i = 0; i < nStreams; ++i, ++streams, ++halStreams) {
        LOG_ALWAYS_FATAL_IF(streams->id != halStreams->id);
        StreamInfo& si = newStreams[i];
        si.id = streams->id;
        si.size.width = streams->width;
        si.size.height = streams->height;
        si.blobBufferSize = streams->bufferSize;
        si.format = halStreams->overrideFormat;
        si.narrowRange = (halStreams->overrideDataSpace == Dataspace::BT601_625);

        // A JPEG larger than the streaming mode is taken in the still mode
        si.still = (si.format == PixelFormat::BLOB) && (mStillGeometry.width > 0) &&
                   ((si.size.width > mGeometry.width) || (si.size.height > mGeometry.height));
        const raw::Geometry& geo = si.still ? mStillGeometry : mGeometry;

        if ((si.size.width > geo.width) || (si.size.height > geo.height) ||
                (si.size.width & 1) || (si.size.height & 1)) {
            return FAILURE_V(false, "stream %d: unsupported size %ux%u", si.id,
                             si.size.width, si.size.height);
        }
        si.scaler = raw::Scaler(geo, si.size.width, si.size.height, rolloff());
    }

    // Two RGBA streams of the same width - the app's preview (4:3) and its input for
    // a recording (16:9) - show the same pixels in the rows they share, if the wider
    // one is cut from the same columns: the rear camera's 16:9 crop is all 2104
    // columns, its 4:3 crop 2080 of them. The 16:9 stream gets the 4:3 crop's width
    // (1 % less of the scene at each side) and is then filled by the other stream's
    // conversion: one conversion per request instead of two, of the three things a
    // recording keeps the four cores busy with (p55-rec.txt: 39 + 38 ms, 11 fps).
    // Only if that costs no more than 2 % of the width - not the front camera's 4:3
    // preview, which is a quarter narrower than its sensor.
    for (size_t i = 0; i < nStreams; ++i) {
        StreamInfo& si = newStreams[i];
        if ((si.format != PixelFormat::RGBA_8888) || si.still) {
            continue;
        }
        for (size_t j = 0; j < nStreams; ++j) {
            const StreamInfo& other = newStreams[j];
            if ((j == i) || (other.format != PixelFormat::RGBA_8888) || other.still ||
                    (other.rowsOf >= 0) || (other.size.width != si.size.width) ||
                    (other.size.height <= si.size.height) ||
                    (other.scaler.cropWidth > si.scaler.cropWidth) ||
                    ((si.scaler.cropWidth - other.scaler.cropWidth) * 50 > si.scaler.cropWidth)) {
                continue;
            }
            raw::Scaler shared(mGeometry, si.size.width, si.size.height, rolloff(),
                               other.scaler.cropWidth);
            unsigned firstRow = 0;
            const bool shares = shared.sharesRowsOf(other.scaler, &firstRow);
            ALOGI("stream %d (%ux%u, crop %ux%u) and stream %d (%ux%u, crop %ux%u): %s", si.id,
                  si.size.width, si.size.height, shared.cropWidth, shared.cropHeight, other.id,
                  other.size.width, other.size.height, other.scaler.cropWidth,
                  other.scaler.cropHeight, shares ? "shared rows" : "no shared rows");
            if (shares) {
                si.scaler = std::move(shared);
                si.rowsOf = int(j);
                si.firstRow = firstRow;
                ALOGI("stream %d (%ux%u): rows %u.. of stream %d (%ux%u)", si.id, si.size.width,
                      si.size.height, firstRow, other.id, other.size.width, other.size.height);
                break;
            }
        }
    }

    {
        std::lock_guard<std::mutex> ownerGuard(gOwnerMutex);
        if (gOwner && (gOwner != this)) {
            return FAILURE_V(false, "%s", "the other camera holds the capture pipeline");
        }
        gOwner = this;
    }

    // The capture format does not depend on the streams: a reconfiguration
    // keeps the pipeline (and the sensor, when it is streaming) as it is.
    if (!mPipeline.isOpen() && !mPipeline.open(mSensor.pipeline)) {
        std::lock_guard<std::mutex> ownerGuard(gOwnerMutex);
        gOwner = nullptr;
        return false;
    }

    mStreams = std::move(newStreams);
    if (!sessionParams.metadata.empty()) {
        applySettings(sessionParams);
    }
    return true;
}

void Ef60Camera::close() {
    std::lock_guard<std::mutex> guard(mMutex);

    mPipeline.close();  // stream off: this is what powers the sensor down
    mStreams.clear();
    mPrecapture = false;
    mPrecaptureLight = false;
    mFlashMode = ANDROID_FLASH_MODE_OFF;
    setLight(false);
    mAfScan = AfScan::kIdle;
    mAfLocked = false;
    mAfNeedScan = true;
    mLensApplied = false;
    mLensPos = kLensRest;

    std::lock_guard<std::mutex> ownerGuard(gOwnerMutex);
    if (gOwner == this) {
        gOwner = nullptr;
    }
}

// The module's colour calibration - not for the colour bars of debug.ef60.camera.pattern,
// which are there to show what the path after this does to known colours.
const raw::Mesh* Ef60Camera::rolloff() const {
    return property_get_bool("debug.ef60.camera.pattern", false) ? nullptr : &mMesh;
}

const float* Ef60Camera::ccm() const {
    return property_get_bool("debug.ef60.camera.pattern", false) ? nullptr : mCcm;
}

// The calibration for the light the white balance has settled on. The vendor
// calibrated the roll-off and the colour matrix under three lights - A (2850 K),
// TL84 (4000 K), D65 - because both change with the light's spectrum; the white
// balance gains say which light the scene has. A and D65 are lights with a full
// spectrum, and a lamp, an LED or daylight lies between them: by how warm it is, the
// place of the gains (their logarithms) along the line from A to D65. TL84 is a
// three-band fluorescent tube, greenish: its gains lie off that line, red and blue
// both higher, and only a light off the line on that side gets TL84's tables, by how
// far it is. (Taken as "the light between A and D65 in warmth" TL84's roll-off left
// the middle of the front camera's picture red and its edges green in a room lit by
// something else of that warmth: red/green 0.72..0.87 over the frame, 0.85..0.97
// with A's table - gain-front-512.raw, 2026-12-02.) Only redone when the light has
// moved noticeably - the tables of every stream's scaler are rebuilt then.
void Ef60Camera::updateIlluminant(const bool force) {
    const raw::WhitePoints& w = *mSensor.white;     // A, TL84, D50, D65
    const auto along = [&w](const float r, const float b, float* const offR, float* const offB) {
        const float ax = logf(w[0][0]), ay = logf(w[0][1]);
        const float dx = logf(w[3][0]) - ax, dy = logf(w[3][1]) - ay;
        const float px = logf(r) - ax, py = logf(b) - ay;
        const float s = std::clamp((px * dx + py * dy) / (dx * dx + dy * dy), 0.0f, 1.0f);
        *offR = px - s * dx;
        *offB = py - s * dy;
        return s;
    };
    float tlR, tlB, offR, offB;
    along(w[1][0], w[1][1], &tlR, &tlB);
    const float pos = along(mWbR, mWbB, &offR, &offB);          // 0 = A, 1 = D65
    const float tube = std::clamp((offR * tlR + offB * tlB) /
                                  std::max(tlR * tlR + tlB * tlB, 1e-6f), 0.0f, 1.0f);
    if (!force && (fabsf(pos - mIlluminant) < kIlluminantStep) &&
            (fabsf(tube - mFluorescent) < kIlluminantStep)) {
        return;
    }
    mIlluminant = pos;
    mFluorescent = tube;

    const float wA = (1.0f - tube) * (1.0f - pos), wD = (1.0f - tube) * pos;
    const auto& meshA = mSensor.rolloffs[chromatix::kA];
    const auto& meshD = mSensor.rolloffs[chromatix::kD65];
    const auto& meshT = mSensor.rolloffs[chromatix::kTL84];
    for (int c = 0; c < chromatix::kChannels; ++c) {
        for (int i = 0; i < raw::kMeshWidth * raw::kMeshHeight; ++i) {
            mMesh[c][i] = wA * meshA[c][i] + wD * meshD[c][i] + tube * meshT[c][i];
        }
    }
    const float* const ccmA = mSensor.ccms[chromatix::kCcmA];
    const float* const ccmD = mSensor.ccms[chromatix::kCcmD65];
    const float* const ccmT = mSensor.ccms[chromatix::kCcmTL84];
    for (int i = 0; i < 9; ++i) {
        mCcm[i] = wA * ccmA[i] + wD * ccmD[i] + tube * ccmT[i];
    }
    ALOGI("light %s: gains %.2f %.2f -> A %.2f D65 %.2f TL84 %.2f", mSensor.pipeline.sensorEntity,
          mWbR, mWbB, wA, wD, tube);

    for (StreamInfo& si : mStreams) {
        si.scaler.setShading(si.still ? mStillGeometry : mGeometry, rolloff());
    }
}

const raw::WhitePoints* Ef60Camera::white() const {
    return property_get_bool("debug.ef60.camera.pattern", false) ? nullptr : mSensor.white;
}

float Ef60Camera::gainOf(const int32_t gainCode) const {
    if (mSensor.gainUnity > 0) {
        return float(std::max(gainCode, mSensor.gainUnity)) / mSensor.gainUnity;
    }
    return 256.0f / (256 - gainCode);
}

int32_t Ef60Camera::gainCodeOf(const float gain) const {
    if (mSensor.maxGainCode <= 0) {
        return 0;
    }
    if (mSensor.gainUnity > 0) {
        return std::clamp<int32_t>(lroundf(gain * mSensor.gainUnity),
                                   mSensor.gainUnity, mSensor.maxGainCode);
    }
    return std::clamp<int32_t>(lroundf(256.0f - 256.0f / std::max(gain, 1.0f)),
                               0, mSensor.maxGainCode);
}

void Ef60Camera::applySettings(const CameraMetadata& settings) {
    const camera_metadata_t* const raw =
        reinterpret_cast<const camera_metadata_t*>(settings.metadata.data());
    camera_metadata_ro_entry_t entry;

    const bool controlAuto = !findEntry(raw, ANDROID_CONTROL_MODE, &entry) ||
                             (entry.data.u8[0] != ANDROID_CONTROL_MODE_OFF);
    mAeAuto = controlAuto && (!findEntry(raw, ANDROID_CONTROL_AE_MODE, &entry) ||
                              (entry.data.u8[0] != ANDROID_CONTROL_AE_MODE_OFF));
    mAwbAuto = controlAuto && (!findEntry(raw, ANDROID_CONTROL_AWB_MODE, &entry) ||
                               (entry.data.u8[0] != ANDROID_CONTROL_AWB_MODE_OFF));
    mAeCompensation = findEntry(raw, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, &entry) ?
        entry.data.i32[0] : 0;
    mManualExposureNs = findEntry(raw, ANDROID_SENSOR_EXPOSURE_TIME, &entry) ?
        entry.data.i64[0] : getDefaultSensorExpTime();
    mManualSensitivity = findEntry(raw, ANDROID_SENSOR_SENSITIVITY, &entry) ?
        entry.data.i32[0] : kBaseSensitivity;

    mAeMode = !controlAuto ? uint8_t(ANDROID_CONTROL_AE_MODE_OFF) :
              findEntry(raw, ANDROID_CONTROL_AE_MODE, &entry) ? entry.data.u8[0] :
              uint8_t(ANDROID_CONTROL_AE_MODE_ON);
    mFlashMode = (mHasFlash && findEntry(raw, ANDROID_FLASH_MODE, &entry)) ?
        entry.data.u8[0] : uint8_t(ANDROID_FLASH_MODE_OFF);

    // Focus
    if (mHasFocus) {
        const uint8_t afMode = findEntry(raw, ANDROID_CONTROL_AF_MODE, &entry) ?
            entry.data.u8[0] : uint8_t(ANDROID_CONTROL_AF_MODE_OFF);
        if (afMode != mAfMode) {
            mAfMode = afMode;
            mAfScan = AfScan::kIdle;
            mAfLocked = false;
            mAfNeedScan = true;
            mAfState = ANDROID_CONTROL_AF_STATE_INACTIVE;
        }
        mManualDiopters = findEntry(raw, ANDROID_LENS_FOCUS_DISTANCE, &entry) ?
            entry.data.f[0] : 0.0f;

        if ((mAfMode != ANDROID_CONTROL_AF_MODE_OFF) &&
                findEntry(raw, ANDROID_CONTROL_AF_TRIGGER, &entry)) {
            const bool continuous = (mAfMode != ANDROID_CONTROL_AF_MODE_AUTO);
            switch (entry.data.u8[0]) {
            case ANDROID_CONTROL_AF_TRIGGER_START:
                if (!continuous) {
                    if (mPipeline.isStreaming() && mPipeline.hasLens()) {
                        startFocusScan(true);
                    }
                } else {
                    // hold what the continuous focus has (or is about to have)
                    mAfLocked = true;
                    if (mAfScan == AfScan::kIdle) {
                        mAfState = mAfFocused ? ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED :
                                                ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
                    }
                }
                break;
            case ANDROID_CONTROL_AF_TRIGGER_CANCEL:
                mAfLocked = false;
                if (!continuous) {
                    mAfScan = AfScan::kIdle;
                    mAfState = ANDROID_CONTROL_AF_STATE_INACTIVE;
                } else if (mAfScan == AfScan::kIdle) {
                    mAfState = mAfFocused ? ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED :
                                            ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED;
                }
                break;
            default:
                break;
            }
        }
    }

    // Precapture metering. With a flash wanted the light goes on now and the AE
    // meters the lit scene; the picture is then taken with the light still on.
    if (findEntry(raw, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, &entry)) {
        switch (entry.data.u8[0]) {
        case ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_START:
            mPrecapture = true;
            mPrecaptureFrames = 0;
            mPrecaptureLight = flashForStill();
            break;
        case ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL:
            mPrecapture = false;
            mPrecaptureLight = false;
            break;
        default:
            break;
        }
    }

    mResultMap = parseCameraMetadataMap(settings);
}

// ANDROID_FLASH_MODE counts only without an AE flash mode
bool Ef60Camera::torchWanted() const {
    return mHasFlash && (mFlashMode == ANDROID_FLASH_MODE_TORCH) &&
           ((mAeMode == ANDROID_CONTROL_AE_MODE_ON) || (mAeMode == ANDROID_CONTROL_AE_MODE_OFF));
}

bool Ef60Camera::flashForStill() const {
    if (!mHasFlash) {
        return false;
    }
    switch (mAeMode) {
    case ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH:
        return true;
    case ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH:
        return mAeDark;
    case ANDROID_CONTROL_AE_MODE_ON:
    case ANDROID_CONTROL_AE_MODE_OFF:
        return mFlashMode == ANDROID_FLASH_MODE_SINGLE;
    default:
        return false;
    }
}

void Ef60Camera::setLight(const bool on) {
    if (!mHasFlash || (on == mLightOn)) {
        return;
    }
    if (torch::set(on ? torch::kDefaultLevel : 0)) {
        mLightOn = on;
        if (mAeAuto) {
            mAeState = ANDROID_CONTROL_AE_STATE_SEARCHING;  // the scene just changed
        }
    }
}

void Ef60Camera::updateLight() {
    if (mPrecapture || mPrecaptureLight) {
        ++mPrecaptureFrames;
    }
    if (mPrecaptureLight && (mPrecaptureFrames > kPrecaptureLightFrames)) {
        ALOGW("%s: no still picture %d frames after the precapture trigger, light off",
              __func__, mPrecaptureFrames);
        mPrecaptureLight = false;
        mPrecapture = false;
    }
    setLight(torchWanted() || mPrecaptureLight);
}

bool Ef60Camera::startStreaming() {
    if (!mPipeline.isOpen()) {
        return FAILURE(false);
    }
    if (mPipeline.isStreaming()) {
        return true;
    }

    // The sensor is powered by the stream start; its driver keeps the control
    // values written before and programs them then.
    mPipeline.setSensorControl(V4L2_CID_EXPOSURE, mLines);
    mGainCode = gainCodeOf(gainOf(mGainCode));  // a valid code of this sensor (1x at first)
    if (mSensor.maxGainCode > 0) {
        mPipeline.setSensorControl(V4L2_CID_ANALOGUE_GAIN, mGainCode);
    }
    mExposures.assign(1, {mLines, mGainCode, 0});
    mAeChangePending = false;
    mFirstFrame = true;
    mLensApplied = false;   // the actuator was without power: the lens is at rest

    return mPipeline.start();
}

bool Ef60Camera::moveLens(const int32_t position) {
    const int32_t p = std::clamp(position, kLensMin, kLensMax);
    if (!mPipeline.setLensPosition(p)) {
        return false;
    }
    mLensPos = p;
    return true;
}

float Ef60Camera::lensDiopters() const {
    const bool cal = mLensInfinity >= 0;
    const int32_t far = cal ? mLensInfinity : kLensMin;
    const int32_t near = cal ? mLensMacro : kLensMax;
    return std::clamp(kLensMaxDiopters * float(mLensPos - far) / float(near - far),
                      0.0f, kLensMaxDiopters);
}

int32_t Ef60Camera::lensForDiopters(const float diopters) const {
    const bool cal = mLensInfinity >= 0;
    const int32_t far = cal ? mLensInfinity : kLensMin;
    const int32_t near = cal ? mLensMacro : kLensMax;
    return far + int32_t(lroundf(std::clamp(diopters, 0.0f, kLensMaxDiopters) /
                                 kLensMaxDiopters * float(near - far)));
}

// The driver reads the EEPROM when the actuator first answers (sensor streaming), so this
// is asked again until it has an answer.
void Ef60Camera::readLensCalibration() {
    if (mLensInfinity >= 0) {
        return;
    }
    DIR* d = opendir(kLensCalDir);
    if (d == nullptr) {
        return;
    }
    while (const dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') {
            continue;
        }
        const std::string path = std::string(kLensCalDir) + "/" + e->d_name + "/af_calibration";
        FILE* f = fopen(path.c_str(), "re");
        if (f == nullptr) {
            continue;
        }
        int inf = -1, macro = -1;
        if ((fscanf(f, "%d %d", &inf, &macro) == 2) && (inf >= kLensMin) &&
            (macro <= kLensMax) && (macro > inf)) {
            mLensInfinity = inf;
            mLensMacro = macro;
            ALOGI("focus: module calibration infinity %d, macro %d", inf, macro);
        }
        fclose(f);
        break;
    }
    closedir(d);
}

void Ef60Camera::startFocusScan(const bool active) {
    readLensCalibration();
    if (mLensInfinity >= 0) {
        mAfLow = std::max(mLensInfinity - kAfCalMargin, kLensMin);
        mAfHigh = std::min(mLensMacro + kAfCalMargin, kLensMax);
    } else {
        mAfLow = kLensMin;
        mAfHigh = kLensMax;
    }
    mAfCoarseStep = std::max((mAfHigh - mAfLow) / kAfCoarseIntervals, 1);
    mAfScan = AfScan::kCoarse;
    mAfScanActive = active;
    mAfScanStep = mAfCoarseStep;
    mAfScanEnd = mAfHigh;
    mAfBest = -1.0f;
    mAfWorst = 1e30f;
    mAfBestPos = mLensPos;
    mAfNeedScan = false;
    moveLens(mAfLow);
    mAfWait = kAfSettleFrames + 1;  // (the longest move)
    mAfState = active ? ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN :
                        ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN;
}

// Once per frame of the streaming mode.
void Ef60Camera::runAutoFocus(const CamssPipeline::Frame& frame) {
    if (!mHasFocus || !mPipeline.hasLens()) {
        return;
    }

    if (!mLensApplied) {
        // after a (re)start of the stream: back to where the lens was
        mLensApplied = moveLens(mLensPos);
        mAfWait = kAfSettleFrames;
        mAfReference = 0;
        return;
    }

    if (mAfMode == ANDROID_CONTROL_AF_MODE_OFF) {
        readLensCalibration();
        const int32_t wanted = lensForDiopters(mManualDiopters);
        if (wanted != mLensPos) {
            moveLens(wanted);
        }
        mAfScan = AfScan::kIdle;
        mAfState = ANDROID_CONTROL_AF_STATE_INACTIVE;
        return;
    }

    if (mAfWait > 0) {
        --mAfWait;
        return;
    }
    const float sharp = raw::sharpness(mGeometry, frame.data, frame.bytesPerLine);

    // The camera light going on or off changes what the frame measures, not the
    // scene: the continuous modes take a new reference instead of scanning again.
    if (mLightOn != mAfReferenceLit) {
        mAfReferenceLit = mLightOn;
        mAfReference = 0;
        mAfChangedFrames = 0;
        mAfWait = kAfSettleFrames;      // (the exposure is settling)
        if (mAfScan == AfScan::kIdle) {
            return;
        }
    }

    if (mAfScan != AfScan::kIdle) {
        // this frame shows the lens at mLensPos (a frame that is black or white all
        // over measures 0 and says nothing)
        if (sharp > mAfBest) {
            mAfBest = sharp;
            mAfBestPos = mLensPos;
        }
        if (sharp > 0) {
            mAfWorst = std::min(mAfWorst, sharp);
        }

        if (mLensPos + mAfScanStep <= mAfScanEnd) {
            moveLens(mLensPos + mAfScanStep);
            mAfWait = kAfSettleFrames;
            return;
        }
        if (mAfScan == AfScan::kCoarse) {
            // again, finer, between the neighbours of the best step
            mAfScan = AfScan::kFine;
            mAfScanStep = std::max(mAfCoarseStep / kAfFineDivider, 1);
            mAfScanEnd = std::min(mAfBestPos + mAfCoarseStep, mAfHigh);
            moveLens(std::max(mAfBestPos - mAfCoarseStep, mAfLow));
            mAfWait = kAfSettleFrames + 1;
            return;
        }

        mAfScan = AfScan::kIdle;
        moveLens(mAfBestPos);
        mAfWait = kAfSettleFrames + 1;
        mAfReference = 0;
        mAfChangedFrames = 0;
        mAfFocused = (mAfBest >= kAfMinContrastRatio * mAfWorst);
        const bool continuous = (mAfMode != ANDROID_CONTROL_AF_MODE_AUTO);
        if (!continuous || mAfLocked) {
            mAfState = mAfFocused ? ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED :
                                    ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
        } else {
            mAfState = mAfFocused ? ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED :
                                    ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED;
        }
        ALOGI("focus %s: lens at %d (sharpness %.4f there, %.4f at the dullest position): %s",
              mSensor.pipeline.sensorEntity, mAfBestPos, mAfBest, mAfWorst,
              mAfFocused ? "in focus" : "no distinct maximum");
        return;
    }

    // no scan running: the continuous modes watch the scene
    if ((mAfMode == ANDROID_CONTROL_AF_MODE_AUTO) || mAfLocked) {
        return;
    }
    if (mAfNeedScan) {
        if (!mAeAuto || (mAeState != ANDROID_CONTROL_AE_STATE_SEARCHING)) {
            startFocusScan(false);
        }
        return;
    }
    if (mAfReference <= 0) {
        mAfReference = sharp;
        return;
    }
    const float change = sharp / std::max(mAfReference, 1e-9f);
    if ((change < 1.0f - kAfSceneChange) || (change > 1.0f / (1.0f - kAfSceneChange))) {
        if (++mAfChangedFrames >= kAfSceneChangeFrames) {
            mAfNeedScan = true;
        }
    } else {
        mAfChangedFrames = 0;
    }
}

void Ef60Camera::setExposure(const int32_t lines, const int32_t gainCode,
                             const uint32_t sequence) {
    bool changed = false;

    if ((lines != mLines) && mPipeline.setSensorControl(V4L2_CID_EXPOSURE, lines)) {
        mLines = lines;
        changed = true;
    }

    if ((mSensor.maxGainCode > 0) && (gainCode != mGainCode) &&
            mPipeline.setSensorControl(V4L2_CID_ANALOGUE_GAIN, gainCode)) {
        mGainCode = gainCode;
        changed = true;
    }

    if (changed) {
        mExposures.push_back({mLines, mGainCode, sequence + kExposureLatencyFrames});
        mAeChangeSequence = sequence;
        mAeChangePending = true;
    }
}

void Ef60Camera::runAutoExposure(const raw::Stats& stats, const float wbGains[3],
                                 const uint32_t sequence) {
    const float maxGain = gainOf(mSensor.maxGainCode);

    if (!mAeAuto) {
        const int32_t lines = int32_t(std::clamp<int64_t>(
            llround(mManualExposureNs / mSensor.lineTimeNs), 1, mSensor.maxExposureLines));
        const float gain = std::clamp(float(mManualSensitivity) / kBaseSensitivity,
                                      1.0f, maxGain);
        setExposure(lines, gainCodeOf(gain), sequence);
        mAeState = ANDROID_CONTROL_AE_STATE_INACTIVE;
        return;
    }

    if (mAeChangePending) {
        if (int32_t(sequence - mAeChangeSequence) < kAeSettleFrames) {
            return;     // the last change is not in the picture yet
        }
        mAeChangePending = false;
    }

    // mean luma of the white balanced (still linear) frame
    const float luma = 0.299f * wbGains[0] * stats.allR + 0.587f * wbGains[1] * stats.allG +
                       0.114f * wbGains[2] * stats.allB;
    const float target = kAeTargetLuma * exp2f(mAeCompensation * kAeCompensationStepEv);
    const float errorEv = log2f(target / std::max(luma, 0.001f));
    const float band = (mAeState == ANDROID_CONTROL_AE_STATE_CONVERGED) ?
        kAeLeaveBandEv : kAeEnterBandEv;
    if (fabsf(errorEv) <= band) {
        mAeState = ANDROID_CONTROL_AE_STATE_CONVERGED;
        if (!mLightOn) {
            mAeDark = false;
        }
        return;
    }

    // exposure as lines x gain; all of it in exposure time until that is at its
    // maximum, only then gain
    const float current = mLines * gainOf(mGainCode);
    const float wanted = std::clamp(current * exp2f(errorEv * kAeDamping),
                                    1.0f, mSensor.maxExposureLines * maxGain);
    int32_t lines;
    int32_t gainCode = gainCodeOf(1.0f);
    if (mSensor.maxGainCode > 0) {
        lines = std::clamp(int32_t(wanted), 1, mSensor.maxExposureLines);   // rounded down: gain >= 1
        gainCode = gainCodeOf(wanted / lines);
    } else {
        lines = std::min<int32_t>(lroundf(wanted), mSensor.maxExposureLines);
    }

    if ((lines == mLines) && (gainCode == mGainCode)) {
        // at a limit, or the error is below one step of the controls: this is
        // as close as the sensor gets
        mAeState = ANDROID_CONTROL_AE_STATE_CONVERGED;
        if (!mLightOn) {
            mAeDark = (errorEv > kAeDarkEv);    // (what auto flash goes by)
        }
        return;
    }

    setExposure(lines, gainCode, sequence);
    mAeState = ANDROID_CONTROL_AE_STATE_SEARCHING;
}

// grey world: the gains that make the average of the frame neutral
void Ef60Camera::runAutoWhiteBalance(const raw::Stats& stats) {
    if (!mAwbAuto) {
        mAwbState = ANDROID_CONTROL_AWB_STATE_INACTIVE;     // the gains stay as they are
        return;
    }
    if (!stats.colorValid && (mAwbPrimed || !white())) {
        return;     // too dark or clipped all over: nothing to measure
    }

    float wantedR, wantedB;
    if (!stats.colorValid) {
        // Nothing to measure from the first frame on (a dark room): daylight, not
        // the gains 1.0 the camera starts with - those are no white balance at all,
        // and the sensor's green then stays in the picture until something bright
        // comes into view (front camera at dusk: red/green 0.63, blue/green 0.38 in
        // the middle of a grey ceiling, colour8, 2026-12-02).
        wantedR = (*white())[kAwbDefaultWhitePoint][0];
        wantedB = (*white())[kAwbDefaultWhitePoint][1];
    } else if (white()) {
        // From what could be grey under a real light (RawImage.h). A frame with too
        // little of that - one colour all over - says nothing about the light: the
        // gains stay, or start at daylight (D50).
        if (stats.greyFraction >= kAwbMinGreyFraction) {
            wantedR = stats.greyR;
            wantedB = stats.greyB;
        } else if (!mAwbPrimed) {
            wantedR = (*white())[kAwbDefaultWhitePoint][0];
            wantedB = (*white())[kAwbDefaultWhitePoint][1];
        } else {
            return;
        }
    } else {
        // no calibration (the colour bars): grey world
        wantedR = stats.g / stats.r;
        wantedB = stats.g / stats.b;
    }
    wantedR = std::clamp(wantedR, 1.0f / kAwbMaxGain, kAwbMaxGain);
    wantedB = std::clamp(wantedB, 1.0f / kAwbMaxGain, kAwbMaxGain);
    if (!mAwbPrimed) {
        mAwbPrimed = true;
        mWbR = wantedR;
        mWbB = wantedB;
        mAwbState = ANDROID_CONTROL_AWB_STATE_CONVERGED;
        updateIlluminant(false);
        return;
    }

    const float error = std::max(fabsf(wantedR / mWbR - 1.0f), fabsf(wantedB / mWbB - 1.0f));
    const float band = (mAwbState == ANDROID_CONTROL_AWB_STATE_CONVERGED) ?
        kAwbLeaveBand : kAwbEnterBand;
    if (error <= band) {
        mAwbState = ANDROID_CONTROL_AWB_STATE_CONVERGED;
        return;
    }

    mWbR += kAwbDamping * (wantedR - mWbR);
    mWbB += kAwbDamping * (wantedB - mWbB);
    mAwbState = ANDROID_CONTROL_AWB_STATE_SEARCHING;
    updateIlluminant(false);
}

CameraMetadata Ef60Camera::makeResultMetadata(const Exposure& exposure,
                                              const float wbGains[3]) {
    static const camera_metadata_rational_t kZero = {.numerator = 0, .denominator = 1};
    static const camera_metadata_rational_t kOne = {.numerator = 1, .denominator = 1};
    // the colour correction matrix that was applied (identity for the colour bars)
    camera_metadata_rational_t kIdentity[9] = {
        kOne, kZero, kZero, kZero, kOne, kZero, kZero, kZero, kOne
    };
    if (const float* const matrix = ccm()) {
        for (int i = 0; i < 9; ++i) {
            kIdentity[i] = {.numerator = int32_t(lrintf(matrix[i] * 1024.0f)), .denominator = 1024};
        }
    }
    const float gains[4] = {wbGains[0], wbGains[1], wbGains[1], wbGains[2]};  // R, Geven, Godd, B

    CameraMetadataMap& m = mResultMap;
    m[ANDROID_COLOR_CORRECTION_GAINS] = gains;
    m[ANDROID_COLOR_CORRECTION_TRANSFORM] = kIdentity;
    m[ANDROID_CONTROL_AE_ANTIBANDING_MODE] = uint8_t(ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF);
    {
        // PRECAPTURE from the trigger until the AE has settled on the scene as the
        // picture will see it; FLASH_REQUIRED when it has settled on "too dark"
        uint8_t aeState = mAeState;
        if (mPrecapture) {
            if ((mPrecaptureFrames >= kPrecaptureMinFrames) &&
                    (mAeState != ANDROID_CONTROL_AE_STATE_SEARCHING)) {
                mPrecapture = false;
            } else {
                aeState = ANDROID_CONTROL_AE_STATE_PRECAPTURE;
            }
        }
        if ((aeState == ANDROID_CONTROL_AE_STATE_CONVERGED) && mHasFlash && mAeDark &&
                !mLightOn && mAeAuto) {
            aeState = ANDROID_CONTROL_AE_STATE_FLASH_REQUIRED;
        }
        m[ANDROID_CONTROL_AE_STATE] = aeState;
    }
    m[ANDROID_CONTROL_AWB_STATE] = mAwbState;
    // focus (fixed without the lens actuator: mAfMode stays OFF)
    m[ANDROID_CONTROL_AF_MODE] = mAfMode;
    m[ANDROID_CONTROL_AF_STATE] = mAfState;
    m[ANDROID_CONTROL_AF_TRIGGER] = uint8_t(ANDROID_CONTROL_AF_TRIGGER_IDLE);
    // the camera light: torch mode, or on for a still picture ("fired")
    m[ANDROID_FLASH_MODE] = mFlashMode;
    m[ANDROID_FLASH_STATE] = uint8_t(!mHasFlash ? ANDROID_FLASH_STATE_UNAVAILABLE :
                                     mLightOn ? ANDROID_FLASH_STATE_FIRED :
                                                ANDROID_FLASH_STATE_READY);
    m[ANDROID_LENS_APERTURE] = mSensor.aperture;
    m[ANDROID_LENS_FOCAL_LENGTH] = mSensor.focalLength;
    m[ANDROID_LENS_FOCUS_DISTANCE] = mHasFocus ? lensDiopters() : float(0);
    m[ANDROID_LENS_STATE] = uint8_t(((mAfScan != AfScan::kIdle) || (mAfWait > 0)) ?
        ANDROID_LENS_STATE_MOVING : ANDROID_LENS_STATE_STATIONARY);
    m[ANDROID_REQUEST_PIPELINE_DEPTH] = uint8_t(getPipelineMaxDepth());
    // what the sensor did for this frame, whatever the request asked for
    m[ANDROID_SENSOR_FRAME_DURATION] = kFrameDurationNs;
    m[ANDROID_SENSOR_EXPOSURE_TIME] = int64_t(llround(exposure.lines * mSensor.lineTimeNs));
    m[ANDROID_SENSOR_SENSITIVITY] =
        int32_t(lroundf(kBaseSensitivity * gainOf(exposure.gainCode)));
    m[ANDROID_SENSOR_TIMESTAMP] = int64_t(0);   // set by CameraDeviceSession
    m[ANDROID_SENSOR_ROLLING_SHUTTER_SKEW] =
        int64_t(llround(mSensor.pipeline.height * mSensor.lineTimeNs));
    // mandatory key; flicker is not detected
    m[ANDROID_STATISTICS_SCENE_FLICKER] = uint8_t(ANDROID_STATISTICS_SCENE_FLICKER_NONE);

    return serializeCameraMetadataMap(m).value_or(CameraMetadata());
}

// Packed RAW10 colour bars in the sensor's Bayer order: white, yellow, cyan, green, magenta,
// red, blue, black from left to right at 75 % (the classic bars); the lowest eighth of the
// picture has them in reverse order, which shows the orientation.
const uint8_t* Ef60Camera::testPattern(const raw::Geometry& geo,
                                       const uint32_t bytesPerLine) const {
    const size_t size = size_t(bytesPerLine) * geo.height;
    if (mPattern.size() == size) {
        return mPattern.data();     // (the two modes differ in size)
    }
    mPattern.assign(size, 0);

    const uint8_t on = geo.black + uint8_t((255 - geo.black) * 3 / 4);
    const uint8_t off = geo.black;
    // bit 2 = red, bit 1 = green, bit 0 = blue
    static const uint8_t kBars[8] = {7, 6, 3, 2, 5, 4, 1, 0};

    for (unsigned y = 0; y < geo.height; ++y) {
        uint8_t* const line = mPattern.data() + size_t(y) * bytesPerLine;
        const bool reversed = y >= geo.height - geo.height / 8U;
        for (unsigned x = 0; x < geo.width; ++x) {
            const unsigned bar = std::min(x * 8U / geo.width, 7U);
            const uint8_t colour = kBars[reversed ? (7 - bar) : bar];
            const bool redColumn = (x & 1) == geo.redX;
            const bool redRow = (y & 1) == geo.redY;
            const uint8_t channel = (redColumn && redRow) ? 4 : ((!redColumn && !redRow) ? 1 : 2);
            line[(x >> 2) * 5 + (x & 3)] = (colour & channel) ? on : off;
        }
    }
    return mPattern.data();
}

// The stream of a buffer: cached in the buffer after the first lookup
const Ef60Camera::StreamInfo* Ef60Camera::streamInfoOf(CachedStreamBuffer* const csb) const {
    const StreamInfo* si = csb->getStreamInfo<StreamInfo>();
    if (!si) {
        const int32_t id = csb->getStreamId();
        const auto sii = std::find_if(mStreams.begin(), mStreams.end(),
                                      [id](const StreamInfo& s){ return id == s.id; });
        if (sii == mStreams.end()) {
            ALOGE("%s:%d: could not find stream=%d in the cache", __func__, __LINE__, id);
            return nullptr;
        }
        si = &*sii;
        csb->setStreamInfo(si);
    }
    return si;
}

bool Ef60Camera::fillBuffer(CachedStreamBuffer* const csb, const StreamInfo& si,
                            const raw::Scaler& scaler,
                            const CamssPipeline::Frame& frame,
                            const raw::Tone& tone, CachedStreamBuffer* const twin,
                            const StreamInfo* const twinSi, bool* const twinOk) const {
    GraphicBufferMapper& gbm = GraphicBufferMapper::get();
    const native_handle_t* const buffer = csb->getBuffer();
    const uint32_t usage = static_cast<uint32_t>(BufferUsage::CPU_WRITE_OFTEN);
    const ::android::Rect bounds(si.size.width, si.size.height);

    const int64_t t0 = monotonicNs();
    if (!csb->waitAcquireFence(kFenceTimeoutMs)) {
        return FAILURE(false);
    }
    const int64_t t1 = monotonicNs();
    int64_t t2;

    if (si.format == PixelFormat::RGBA_8888) {
        size_t bytesPerLine = si.size.width * 4U;
        std::vector<ui::PlaneLayout> layouts;
        if ((gbm.getPlaneLayouts(buffer, &layouts) == NO_ERROR) && !layouts.empty() &&
                (size_t(layouts.front().strideInBytes) > bytesPerLine)) {
            bytesPerLine = layouts.front().strideInBytes;
        }

        void* mem = nullptr;
        if (gbm.lock(buffer, usage, bounds, &mem) != NO_ERROR) {
            return FAILURE(false);
        }

        // the other stream's buffer for the rows the two share
        raw::SharedRows second = {nullptr, 0, 0, 0};
        if (twin && twin->waitAcquireFence(kFenceTimeoutMs)) {
            const native_handle_t* const twinBuffer = twin->getBuffer();
            const ::android::Rect twinBounds(twinSi->size.width, twinSi->size.height);
            second.bytesPerLine = twinSi->size.width * 4U;
            std::vector<ui::PlaneLayout> twinLayouts;
            if ((gbm.getPlaneLayouts(twinBuffer, &twinLayouts) == NO_ERROR) &&
                    !twinLayouts.empty() &&
                    (size_t(twinLayouts.front().strideInBytes) > second.bytesPerLine)) {
                second.bytesPerLine = twinLayouts.front().strideInBytes;
            }
            void* twinMem = nullptr;
            if (gbm.lock(twinBuffer, usage, twinBounds, &twinMem) == NO_ERROR) {
                twin->keepMapped(twinSi->size.width, twinSi->size.height);
                second.dst = static_cast<uint8_t*>(twinMem);
                second.firstRow = twinSi->firstRow;
                second.rows = twinSi->size.height;
            }
        }

        t2 = monotonicNs();
        raw::toRGBA(frame.data, frame.bytesPerLine, scaler, tone,
                    static_cast<uint8_t*>(mem), bytesPerLine, second.dst ? &second : nullptr);
        if (second.dst) {
            LOG_ALWAYS_FATAL_IF(gbm.unlock(twin->getBuffer()) != NO_ERROR);
            const size_t twinIndex = twinSi - mStreams.data();
            if (twinIndex < 4) {
                mPerf.streamBuffers[twinIndex]++;   // (its time is in this stream's)
            }
        }
        if (twinOk) {
            *twinOk = (second.dst != nullptr);
        }
        ALOGW_IF(twin && !second.dst, "stream %d: no buffer for the shared rows", twinSi->id);
    } else {
        android_ycbcr ycbcr;
        if (gbm.lockYCbCr(buffer, usage, bounds, &ycbcr) != NO_ERROR) {
            return FAILURE(false);
        }
        t2 = monotonicNs();
        raw::toYCbCr(frame.data, frame.bytesPerLine, scaler, tone, ycbcr, si.narrowRange);
    }
    const int64_t t3 = monotonicNs();

    // (not the buffers of a still picture: few, large, used once in a while)
    if (si.size.width * si.size.height <= kKeepMappedPixels) {
        csb->keepMapped(si.size.width, si.size.height);
    }
    LOG_ALWAYS_FATAL_IF(gbm.unlock(buffer) != NO_ERROR);
    const int64_t t4 = monotonicNs();
    mPerf.fenceNs += t1 - t0;
    mPerf.lockNs += t2 - t1;
    mPerf.convertNs += t3 - t2;
    mPerf.unlockNs += t4 - t3;
    // per stream (the first four of the configuration)
    const size_t streamIndex = &si - mStreams.data();
    if (streamIndex < 4) {
        mPerf.streamConvertNs[streamIndex] += t3 - t2;
        mPerf.streamBuffers[streamIndex]++;
    }
    return true;
}

// The output buffers of one request from one raw frame. stillFrame: the frame is
// of the still mode (every stream is scaled from that geometry then).
void Ef60Camera::fillBuffers(Span<CachedStreamBuffer*> csbs, const CamssPipeline::Frame& frame,
                             const bool stillFrame, const raw::Tone& tone,
                             const CameraMetadata& resultMetadata,
                             std::vector<StreamBuffer>* const outputBuffers,
                             std::vector<DelayedStreamBuffer>* const delayedOutputBuffers,
                             uint64_t* const pixels) const {
    // the buffer of this request, if any, whose stream's rows are rows of that stream
    // (not in a still request: the streams are scaled from another frame then)
    const auto twinOf = [&](const StreamInfo* const si) -> CachedStreamBuffer* {
        if (stillFrame || (si->format != PixelFormat::RGBA_8888)) {
            return nullptr;
        }
        for (CachedStreamBuffer* const other : csbs) {
            const StreamInfo* const osi = other ? streamInfoOf(other) : nullptr;
            if (osi && (osi->rowsOf >= 0) && (&mStreams[osi->rowsOf] == si)) {
                return other;
            }
        }
        return nullptr;
    };
    const auto hasSource = [&](const StreamInfo* const si) {
        if (stillFrame || (si->rowsOf < 0)) {
            return false;
        }
        for (CachedStreamBuffer* const other : csbs) {
            if (other && (streamInfoOf(other) == &mStreams[si->rowsOf])) {
                return true;
            }
        }
        return false;
    };

    for (CachedStreamBuffer* const csb : csbs) {
        LOG_ALWAYS_FATAL_IF(!csb);  // otherwise mNumBuffersInFlight will be hard

        const StreamInfo* const si = streamInfoOf(csb);
        if (!si || (si->still && !stillFrame)) {
            outputBuffers->push_back(csb->finish(false));
            continue;
        }
        if (hasSource(si)) {
            continue;   // filled, and finished, with the buffer of the other stream
        }
        *pixels += uint64_t(si->size.width) * si->size.height;

        // a stream of the streaming mode in a still request: scaled from the still frame
        raw::Scaler stillScaler;
        if (stillFrame && !si->still) {
            stillScaler = raw::Scaler(mStillGeometry, si->size.width, si->size.height,
                                      rolloff());
        }
        const raw::Scaler& scaler = (stillFrame && !si->still) ? stillScaler : si->scaler;

        if (si->format == PixelFormat::BLOB) {
            // YCbCr 4:2:0 now, while the raw frame is here; the slow JPEG
            // encoding runs on the session's delayed thread
            const Rect<uint16_t> imageSize = si->size;
            auto image = std::make_shared<std::vector<uint8_t>>(
                yuv::NV21size(imageSize.width, imageSize.height));
            const android_ycbcr imageYcbcr =
                yuv::NV21init(imageSize.width, imageSize.height, image->data());
            raw::toYCbCr(frame.data, frame.bytesPerLine, scaler, tone, imageYcbcr);

            const size_t jpegBufferSize = si->blobBufferSize;
            delayedOutputBuffers->push_back([image, imageYcbcr, csb, imageSize, jpegBufferSize,
                                             metadata = resultMetadata]
                                            (const bool ok) -> StreamBuffer {
                return csb->finish(ok && csb->waitAcquireFence(kFenceTimeoutMs) &&
                                   compressJpeg(imageSize, imageYcbcr, metadata,
                                                csb->getBuffer(), jpegBufferSize));
            });
        } else {
            CachedStreamBuffer* const twin = twinOf(si);
            const StreamInfo* const twinSi = twin ? streamInfoOf(twin) : nullptr;
            bool twinOk = false;
            const bool ok = fillBuffer(csb, *si, scaler, frame, tone, twin, twinSi, &twinOk);
            outputBuffers->push_back(csb->finish(ok));
            if (twin) {
                if (!twinOk) {
                    // its buffer could not be had together with this one: on its own
                    twinOk = fillBuffer(twin, *twinSi, twinSi->scaler, frame, tone);
                }
                *pixels += uint64_t(twinSi->size.width) * twinSi->size.height;
                outputBuffers->push_back(twin->finish(twinOk));
            }
        }
    }
}

// A request with a JPEG larger than the streaming mode. The sensor is restarted
// in its full resolution mode with the exposure time and gain of the preview,
// the third frame is taken (the first ones of a mode are not trusted), every
// buffer of the request is made from it, and the streaming mode comes back.
// The preview stands still for about a second.
std::tuple<int64_t, int64_t, CameraMetadata,
           std::vector<StreamBuffer>, std::vector<DelayedStreamBuffer>>
Ef60Camera::processStillRequest(Span<CachedStreamBuffer*> csbs) {
    std::vector<StreamBuffer> outputBuffers;
    std::vector<DelayedStreamBuffer> delayedOutputBuffers;
    outputBuffers.reserve(csbs.size());
    const int64_t startNs = monotonicNs();

    // The light for this picture: already on after a precapture sequence (the
    // exposure below was metered with it), or switched on here when the settings
    // ask for a flash without one (the exposure is then the unlit preview's).
    const bool lit = mPrecaptureLight || torchWanted() || flashForStill();
    setLight(lit);

    // what the preview runs with right now, as a time
    const int32_t previewLines = mLines;
    const int64_t exposureNs = llround(previewLines * mSensor.lineTimeNs);
    const int32_t stillLines = std::clamp<int32_t>(
        lround(exposureNs / mSensor.stillLineTimeNs), 1, mSensor.stillMaxExposureLines);

    CamssPipeline::Config cfg = mSensor.pipeline;
    cfg.width = mSensor.stillWidth;
    cfg.height = mSensor.stillHeight;
    cfg.numBuffers = kStillBuffers;

    CamssPipeline::Frame frame;
    bool haveFrame = false;
    for (int attempt = 0; (attempt < kCaptureAttempts) && !haveFrame; ++attempt) {
        mPipeline.close();
        usleep(kRestartPauseUs);
        if (!mPipeline.open(cfg)) {
            break;
        }
        // (the driver programs the control values at the stream start)
        mPipeline.setSensorControl(V4L2_CID_EXPOSURE, stillLines);
        if (mSensor.maxGainCode > 0) {
            mPipeline.setSensorControl(V4L2_CID_ANALOGUE_GAIN, mGainCode);
        }
        haveFrame = mPipeline.start();
        if (haveFrame && mHasFocus && mPipeline.hasLens()) {
            // the actuator lost its power with the mode change: back to the focus
            // of the preview (the frames skipped below give it the time)
            mPipeline.setLensPosition(mLensPos);
        }
        for (int i = 0; haveFrame && (i <= kStillSkipFrames); ++i) {
            haveFrame = mPipeline.acquireNewestFrame(
                &frame, (i == 0) ? kFirstFrameTimeoutMs : kFrameTimeoutMs);
        }
        if (!haveFrame) {
            ALOGW("%s: no still frame from %s (attempt %d)", __func__,
                  mSensor.pipeline.sensorEntity, attempt + 1);
        }
    }
    const int64_t frameNs = monotonicNs();

    CameraMetadata resultMetadata;
    if (haveFrame) {
        if (property_get_bool("debug.ef60.camera.pattern", false)) {
            frame.data = testPattern(mStillGeometry, frame.bytesPerLine);
        }

        mShutterTimestampNs = std::max<int64_t>(
            frame.timestampNs - llround(mSensor.stillHeight * mSensor.stillLineTimeNs) -
                exposureNs,
            mShutterTimestampNs + 1);

        // white balance as the preview has it; exposure and gain are the preview's
        const float wbScale = 1.0f / std::min({mWbR, mWbB, 1.0f});
        const float wbGains[3] = {mWbR * wbScale, wbScale, mWbB * wbScale};
        raw::Tone tone;
        tone.set(mStillGeometry.black, wbGains[0], wbGains[1], wbGains[2], ccm());
        tone.setNoise(gainOf(mGainCode));
        resultMetadata = makeResultMetadata({previewLines, mGainCode, 0}, wbGains);

        uint64_t pixels = 0;
        fillBuffers(csbs, frame, true, tone, resultMetadata,
                    &outputBuffers, &delayedOutputBuffers, &pixels);
        mPipeline.releaseFrame(frame);
    } else {
        for (CachedStreamBuffer* const csb : csbs) {
            LOG_ALWAYS_FATAL_IF(!csb);
            outputBuffers.push_back(csb->finish(false));
        }
    }
    const int64_t filledNs = monotonicNs();

    // the flash is over (torch mode stays)
    mPrecapture = false;
    mPrecaptureLight = false;
    setLight(torchWanted());

    // Back to the streaming mode; the next request starts the stream (and gets
    // the long first-frame timeout). When that fails the requests fail, as after
    // any sensor that does not start.
    mPipeline.close();
    usleep(kRestartPauseUs);
    if (!mPipeline.open(mSensor.pipeline)) {
        ALOGE("%s: %s did not come back to the streaming mode", __func__,
              mSensor.pipeline.sensorEntity);
    }
    mFirstFrame = true;

    ALOGI("still %s: %ux%u frame %s, mode change + frame %lld ms, buffers %lld ms, back %lld ms "
          "(exposure %d lines of the still mode = %lld us, gain code %d, light %s)",
          mSensor.pipeline.sensorEntity, mSensor.stillWidth, mSensor.stillHeight,
          haveFrame ? "taken" : "NOT taken", (long long)((frameNs - startNs) / 1000000),
          (long long)((filledNs - frameNs) / 1000000),
          (long long)((monotonicNs() - filledNs) / 1000000), stillLines,
          (long long)(exposureNs / 1000), mGainCode, lit ? "on" : "off");

    if (!haveFrame) {
        return make_tuple(FAILURE(int64_t(-1)), int64_t(0), CameraMetadata(),
                          std::move(outputBuffers), std::move(delayedOutputBuffers));
    }
    return make_tuple(int64_t(1), exposureNs, std::move(resultMetadata),
                      std::move(outputBuffers), std::move(delayedOutputBuffers));
}

std::tuple<int64_t, int64_t, CameraMetadata,
           std::vector<StreamBuffer>, std::vector<DelayedStreamBuffer>>
Ef60Camera::processCaptureRequest(CameraMetadata metadataUpdate,
                                  Span<CachedStreamBuffer*> csbs) {
    std::lock_guard<std::mutex> guard(mMutex);

    std::vector<StreamBuffer> outputBuffers;
    std::vector<DelayedStreamBuffer> delayedOutputBuffers;
    outputBuffers.reserve(csbs.size());

    if (!metadataUpdate.metadata.empty()) {
        applySettings(metadataUpdate);
    }
    updateLight();

    // A JPEG larger than the streaming mode: this request's frame comes from the
    // sensor's still mode
    for (CachedStreamBuffer* const csb : csbs) {
        const StreamInfo* const si = csb ? streamInfoOf(csb) : nullptr;
        if (si && si->still) {
            return processStillRequest(csbs);
        }
    }

    // The newest frame of the sensor, waiting for one if needed: the sensor's
    // 30 fps pace the requests, and frames that arrive while a request is being
    // processed are dropped here.
    // A sensor that does not start, or stops delivering, gets one more chance
    // with a full power cycle (pipeline closed and opened again). Seen with the
    // front sensor when it is switched on again seconds after it was switched
    // off: no answer on the control bus, or streaming without frames (p44,
    // 2026-12-01: 2 of 4 recordings failed with a "serious device error").
    const int64_t requestStartNs = monotonicNs();
    CamssPipeline::Frame frame;
    bool haveFrame = false;
    for (int attempt = 0; (attempt < kCaptureAttempts) && !haveFrame; ++attempt) {
        if (attempt > 0) {
            ALOGW("%s: no frame from %s, restarting the sensor", __func__,
                  mSensor.pipeline.sensorEntity);
            mPipeline.close();
            usleep(kRestartPauseUs);
            if (!mPipeline.open(mSensor.pipeline)) {
                break;
            }
        }
        haveFrame = startStreaming() &&
            mPipeline.acquireNewestFrame(
                &frame, mFirstFrame ? kFirstFrameTimeoutMs : kFrameTimeoutMs);
    }
    if (!haveFrame) {
        for (CachedStreamBuffer* const csb : csbs) {
            LOG_ALWAYS_FATAL_IF(!csb);
            outputBuffers.push_back(csb->finish(false));
        }
        // Sensor off; the requests still queued fail at once (no pipeline)
        // instead of waiting for a frame each.
        mPipeline.close();
        return make_tuple(FAILURE(int64_t(-1)), int64_t(0), CameraMetadata(),
                          std::move(outputBuffers), std::move(delayedOutputBuffers));
    }
    mFirstFrame = false;
    // Debug only (debug.ef60.camera.pattern=1, never set by the ROM): the sensor's picture
    // is replaced by colour bars, so that what the display path does to known colours can
    // be read off a screenshot. The sensor still runs; exposure control sees the bars.
    if (property_get_bool("debug.ef60.camera.pattern", false)) {
        frame.data = testPattern(mGeometry, frame.bytesPerLine);
    }
    const int64_t frameReadyNs = monotonicNs();

    const raw::Stats stats = raw::measure(mGeometry, frame.data, frame.bytesPerLine, rolloff(),
                                          white());

    // the exposure this frame was taken with, before the AE changes it for later ones
    while ((mExposures.size() > 1) &&
            (int32_t(frame.sequence - mExposures[1].firstSequence) >= 0)) {
        mExposures.pop_front();
    }
    const Exposure exposure = mExposures.front();
    const int64_t exposureNs = llround(exposure.lines * mSensor.lineTimeNs);

    // The driver stamps a frame when its last line has been written. Start of
    // exposure = that - readout time - exposure time (an estimate).
    mShutterTimestampNs = std::max<int64_t>(
        frame.timestampNs - llround(mSensor.pipeline.height * mSensor.lineTimeNs) - exposureNs,
        mShutterTimestampNs + 1);

    // gains relative to green, scaled so that none is below 1: a clipped
    // highlight stays white
    runAutoWhiteBalance(stats);
    const float wbScale = 1.0f / std::min({mWbR, mWbB, 1.0f});
    const float wbGains[3] = {mWbR * wbScale, wbScale, mWbB * wbScale};
    runAutoExposure(stats, wbGains, frame.sequence);    // for the frames to come
    runAutoFocus(frame);
    raw::Tone tone;
    tone.set(mGeometry.black, wbGains[0], wbGains[1], wbGains[2], ccm());
    tone.setNoise(gainOf(exposure.gainCode));

    CameraMetadata resultMetadata = makeResultMetadata(exposure, wbGains);
    const int64_t fillStartNs = monotonicNs();
    uint64_t pixels = 0;

    fillBuffers(csbs, frame, false, tone, resultMetadata,
                &outputBuffers, &delayedOutputBuffers, &pixels);

    mPipeline.releaseFrame(frame);

    // a JPEG of the streaming mode was the picture the precapture light was for
    if (mPrecaptureLight) {
        for (CachedStreamBuffer* const csb : csbs) {
            const StreamInfo* const si = csb ? streamInfoOf(csb) : nullptr;
            if (si && (si->format == PixelFormat::BLOB)) {
                mPrecaptureLight = false;   // off with the next request
                mPrecapture = false;
                break;
            }
        }
    }

    // Where the time goes, once per kPerfRequests requests: the frame rate of a
    // stream is 1 / (wait + copy + prepare + fill), and frames of the sensor
    // that arrive meanwhile are dropped ("sensor frames").
    {
        const int64_t endNs = monotonicNs();
        if (requestStartNs - mPerf.lastEndNs > INT64_C(1000000000)) {
            mPerf = Perf();     // a pause (camera closed, no requests): start a new interval
        }
        mPerf.lastEndNs = endNs;
        if (mPerf.requests == 0) {
            mPerf.startNs = requestStartNs;
            mPerf.firstSequence = frame.sequence;
        }
        mPerf.waitNs += frameReadyNs - requestStartNs - frame.copyNs;
        mPerf.copyNs += frame.copyNs;
        mPerf.prepareNs += fillStartNs - frameReadyNs;
        mPerf.fillNs += endNs - fillStartNs;
        mPerf.pixels += pixels;
        mPerf.buffers += csbs.size();
        if (++mPerf.requests >= kPerfRequests) {
            const float n = mPerf.requests;
            ALOGI("perf %s: %u requests in %lld ms (%.1f fps, %u sensor frames), per request: "
                  "wait %.1f copy %.1f prepare %.1f fill %.1f ms (fence %.1f lock %.1f "
                  "convert %.1f unlock %.1f), %.1f buffers, %.2f Mpixel",
                  mSensor.pipeline.sensorEntity, mPerf.requests,
                  (long long)((endNs - mPerf.startNs) / 1000000),
                  n * 1e9f / float(endNs - mPerf.startNs),
                  // (the driver's sequence starts again when the stream is restarted)
                  uint32_t(std::max<int32_t>(int32_t(frame.sequence - mPerf.firstSequence), 0)) + 1,
                  mPerf.waitNs / n / 1e6f, mPerf.copyNs / n / 1e6f, mPerf.prepareNs / n / 1e6f,
                  mPerf.fillNs / n / 1e6f, mPerf.fenceNs / n / 1e6f, mPerf.lockNs / n / 1e6f,
                  mPerf.convertNs / n / 1e6f, mPerf.unlockNs / n / 1e6f,
                  mPerf.buffers / n, mPerf.pixels / n / 1e6f);
            ALOGI("perf   gain %.1fx, white balance %.2f %.2f", gainOf(mGainCode), mWbR, mWbB);
            for (size_t i = 0; (i < 4) && (i < mStreams.size()); ++i) {
                if (mPerf.streamBuffers[i]) {
                    ALOGI("perf   stream %zu %ux%u format 0x%x: %u buffers, convert %.1f ms each%s", i,
                          mStreams[i].size.width, mStreams[i].size.height,
                          static_cast<unsigned>(mStreams[i].format), mPerf.streamBuffers[i],
                          mPerf.streamConvertNs[i] / 1e6f / mPerf.streamBuffers[i],
                          (mStreams[i].rowsOf >= 0) ? " (rows of another stream)" : "");
                }
            }
            mPerf = Perf();
            mPerf.lastEndNs = endNs;
        }
    }

    // 1 ns as the frame duration: CameraDeviceSession adds no pause of its own,
    // waiting for the sensor's next frame above is the pace
    return make_tuple(int64_t(1), exposureNs, std::move(resultMetadata),
                      std::move(outputBuffers), std::move(delayedOutputBuffers));
}

////////////////////////////////////////////////////////////////////////////////

Span<const std::pair<int32_t, int32_t>> Ef60Camera::getTargetFpsRanges() const {
    // The sensors run at 30 fps and nothing else. {15,30} says that frames may
    // be dropped when the CPU does not keep up, not that the sensor slows down.
    static const std::pair<int32_t, int32_t> targetFpsRanges[] = {
        {kFps / 2, kFps},
        {kFps, kFps},
    };

    return targetFpsRanges;
}

std::tuple<int32_t, int32_t, int32_t, int32_t> Ef60Camera::getAeCompensationRange() const {
    return {-6, 6, 1, 2};   // +-3 EV in steps of kAeCompensationStepEv
}

Span<const Rect<uint16_t>> Ef60Camera::getAvailableThumbnailSizes() const {
    return kThumbnailSizes;
}

bool Ef60Camera::isBackFacing() const {
    return mSensor.backFacing;
}

float Ef60Camera::getMinimumFocusDistance() const {
    return mHasFocus ? kLensMaxDiopters : 0.0f;
}

std::pair<int, int> Ef60Camera::getSupportedFlashStrength() const {
    if (mHasFlash) {
        return {torch::kMaxLevel, torch::kDefaultLevel};
    }
    return {0, 0};
}

float Ef60Camera::getAperture() const {
    return mSensor.aperture;
}

float Ef60Camera::getFocalLength() const {
    return mSensor.focalLength;
}

std::tuple<int32_t, int32_t, int32_t> Ef60Camera::getMaxNumOutputStreams() const {
    return {
        0,  // raw
        2,  // processed
        1,  // jpeg
    };
}

Span<const PixelFormat> Ef60Camera::getSupportedPixelFormats() const {
    // no RAW16: the HAL has no calibration data a RAW consumer needs
    static const PixelFormat supportedPixelFormats[] = {
        PixelFormat::IMPLEMENTATION_DEFINED,
        PixelFormat::YCBCR_420_888,
        PixelFormat::RGBA_8888,
        PixelFormat::BLOB,
    };

    return {supportedPixelFormats};
}

Span<const Rect<uint16_t>> Ef60Camera::getSupportedResolutions() const {
    return mSensor.resolutions;
}

Span<const Rect<uint16_t>> Ef60Camera::getSupportedStillResolutions() const {
    return mSensor.stillResolutions;
}

int64_t Ef60Camera::getStillStallDurationNs() const {
    return kStillStallNs;
}

int64_t Ef60Camera::getMinFrameDurationNs() const {
    return kFrameDurationNs;
}

int64_t Ef60Camera::getStallFrameDurationNs() const {
    return kJpegStallNs;
}

int32_t Ef60Camera::getSensorOrientation() const {
    return mSensor.orientation;
}

Rect<uint16_t> Ef60Camera::getSensorSize() const {
    // the whole pixel array when there is a full resolution mode (the streaming
    // mode of the IMX135 is that array binned 2x2)
    if (mStillGeometry.width > 0) {
        return {mStillGeometry.width, mStillGeometry.height};
    }
    return {mGeometry.width, mGeometry.height};
}

std::pair<float, float> Ef60Camera::getSensorPhysicalSize() const {
    return {mSensor.physicalWidth, mSensor.physicalHeight};
}

uint8_t Ef60Camera::getSensorColorFilterArrangement() const {
    return mSensor.colorFilterArrangement;
}

int32_t Ef60Camera::getSensorBlackLevel() const {
    return mSensor.blackLevel;
}

int32_t Ef60Camera::getSensorWhiteLevel() const {
    return kWhiteLevel;
}

std::pair<int32_t, int32_t> Ef60Camera::getSensorSensitivityRange() const {
    return {kBaseSensitivity,
            int32_t(lroundf(kBaseSensitivity * gainOf(mSensor.maxGainCode)))};
}

std::pair<int64_t, int64_t> Ef60Camera::getSensorExposureTimeRange() const {
    return {llround(mSensor.lineTimeNs),
            llround(mSensor.maxExposureLines * mSensor.lineTimeNs)};
}

int64_t Ef60Camera::getSensorMaxFrameDuration() const {
    return kFrameDurationNs;
}

std::pair<int32_t, int32_t> Ef60Camera::getDefaultTargetFpsRange(const RequestTemplate tpl) const {
    switch (tpl) {
    case RequestTemplate::PREVIEW:
    case RequestTemplate::VIDEO_RECORD:
    case RequestTemplate::VIDEO_SNAPSHOT:
        return {kFps, kFps};

    default:
        return {kFps / 2, kFps};
    }
}

int32_t Ef60Camera::getDefaultSensorSensitivity() const {
    return kBaseSensitivity;
}

int64_t Ef60Camera::getDefaultSensorExpTime() const {
    return kOneSecondNs / 100;
}

int64_t Ef60Camera::getDefaultSensorFrameDuration() const {
    return kFrameDurationNs;
}

}  // namespace hw
}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
