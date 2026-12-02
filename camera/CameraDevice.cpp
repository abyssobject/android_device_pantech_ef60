/*
 * Copyright (C) 2023 The Android Open Source Project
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

#define FAILURE_DEBUG_PREFIX "CameraDevice"

#include <mutex>
#include <string_view>

#include <system/camera_metadata.h>
#include <system/graphics.h>

#include "CameraDevice.h"
#include "CameraDeviceSession.h"
#include "Torch.h"
#include "debug.h"

namespace android {
namespace hardware {
namespace camera {
namespace provider {
namespace implementation {
namespace {
const uint32_t kExtraResultKeys[] = {
    ANDROID_COLOR_CORRECTION_GAINS,
    ANDROID_COLOR_CORRECTION_TRANSFORM,
    ANDROID_CONTROL_AE_STATE,
    ANDROID_CONTROL_AF_STATE,
    ANDROID_CONTROL_AWB_STATE,
    ANDROID_FLASH_STATE,
    ANDROID_LENS_FOCUS_DISTANCE,
    ANDROID_LENS_STATE,
    ANDROID_REQUEST_PIPELINE_DEPTH,
    ANDROID_SENSOR_TIMESTAMP, // populate with zero, CameraDeviceSession will put an actual value
    ANDROID_SENSOR_ROLLING_SHUTTER_SKEW,
    ANDROID_STATISTICS_SCENE_FLICKER,
    // ef60: no neutral colour point, noise profile or lens shading map: the
    // emulator's values were invented and there is no calibration to report.
};

std::vector<uint32_t> getSortedKeys(const CameraMetadataMap& m) {
    std::vector<uint32_t> keys;
    keys.reserve(m.size());
    for (const auto& [tag, unused] : m) {
        keys.push_back(tag);
    }
    std::sort(keys.begin(), keys.end());
    return keys;
}

camera_metadata_enum_android_control_capture_intent_t
MapRequestTemplateToIntent(const RequestTemplate tpl) {
    switch (tpl) {
    case RequestTemplate::PREVIEW:
        return ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    case RequestTemplate::STILL_CAPTURE:
        return ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
    case RequestTemplate::VIDEO_RECORD:
        return ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
    case RequestTemplate::VIDEO_SNAPSHOT:
        return ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
    case RequestTemplate::ZERO_SHUTTER_LAG:
        return ANDROID_CONTROL_CAPTURE_INTENT_ZERO_SHUTTER_LAG;
    case RequestTemplate::MANUAL:
        return ANDROID_CONTROL_CAPTURE_INTENT_MANUAL;
    default:
        return ANDROID_CONTROL_CAPTURE_INTENT_CUSTOM;
    }
}

}  // namespace

using aidl::android::hardware::camera::common::Status;
using hw::HwCameraFactoryProduct;

// Torch mode: the camera light without a camera session. One light, next to the rear
// camera; while a session of that camera is open the light belongs to its requests
// (ANDROID_FLASH_MODE, flash for stills) and torch mode is refused.
namespace {
std::mutex gTorchMutex;
bool gFlashCameraOpen = false;
int gTorchStrength = torch::kDefaultLevel;
}  // namespace

CameraDevice::CameraDevice(HwCameraFactoryProduct hwCamera)
        : mHwCamera(std::move(hwCamera)) {}

CameraDevice::~CameraDevice() {}

ScopedAStatus CameraDevice::getCameraCharacteristics(CameraMetadata* metadata) {
    CameraMetadataMap m;

    {
        m[ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES]
            .add<uint8_t>(ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF);
    }
    {   // ANDROID_CONTROL_...
        // ef60: the software AE does nothing about mains flicker
        m[ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES]
            .add<uint8_t>(ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF);
        {
            auto& aeModes = m[ANDROID_CONTROL_AE_AVAILABLE_MODES];
            aeModes.add<uint8_t>(ANDROID_CONTROL_AE_MODE_OFF)
                   .add<uint8_t>(ANDROID_CONTROL_AE_MODE_ON);
            if (hasFlash()) {
                aeModes.add<uint8_t>(ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH)
                       .add<uint8_t>(ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH);
            }
        }
        {
            auto& ranges = m[ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES];
            for (const auto& r : mHwCamera->getTargetFpsRanges()) {
                ranges.add<int32_t>(r.first).add<int32_t>(r.second);
            }
        }
        {
            const auto aeCompensationRange = mHwCamera->getAeCompensationRange();
            m[ANDROID_CONTROL_AE_COMPENSATION_RANGE]
                .add<int32_t>(std::get<0>(aeCompensationRange))
                .add<int32_t>(std::get<1>(aeCompensationRange));

            const camera_metadata_rational_t aeCompensationStep = {
                .numerator = std::get<2>(aeCompensationRange),
                .denominator = std::get<3>(aeCompensationRange),
            };
            m[ANDROID_CONTROL_AE_COMPENSATION_STEP] = aeCompensationStep;
        }
        // ef60: autofocus where the kernel has the lens actuator (rear camera)
        {
            auto& afModes = m[ANDROID_CONTROL_AF_AVAILABLE_MODES];
            afModes.add<uint8_t>(ANDROID_CONTROL_AF_MODE_OFF);
            if (mHwCamera->getMinimumFocusDistance() > 0) {
                afModes.add<uint8_t>(ANDROID_CONTROL_AF_MODE_AUTO)
                       .add<uint8_t>(ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO)
                       .add<uint8_t>(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
            }
        }
        m[ANDROID_CONTROL_AVAILABLE_EFFECTS]
            .add<uint8_t>(ANDROID_CONTROL_EFFECT_MODE_OFF);
        m[ANDROID_CONTROL_AVAILABLE_SCENE_MODES]
            .add<uint8_t>(ANDROID_CONTROL_SCENE_MODE_DISABLED);
        m[ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES]
            .add<uint8_t>(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF);
        m[ANDROID_CONTROL_AWB_AVAILABLE_MODES]
            .add<uint8_t>(ANDROID_CONTROL_AWB_MODE_OFF)
            .add<uint8_t>(ANDROID_CONTROL_AWB_MODE_AUTO);
        m[ANDROID_CONTROL_MAX_REGIONS]
            .add<int32_t>(0)    // AE
            .add<int32_t>(0)    // AWB
            .add<int32_t>(0);   // AF
        m[ANDROID_CONTROL_AE_LOCK_AVAILABLE] =
            uint8_t(ANDROID_CONTROL_AE_LOCK_AVAILABLE_FALSE);
        m[ANDROID_CONTROL_AWB_LOCK_AVAILABLE] =
            uint8_t(ANDROID_CONTROL_AWB_LOCK_AVAILABLE_FALSE);
        m[ANDROID_CONTROL_AVAILABLE_MODES]
            .add<uint8_t>(ANDROID_CONTROL_MODE_OFF)
            .add<uint8_t>(ANDROID_CONTROL_MODE_AUTO);
        {
            const auto zoomRatioRange = mHwCamera->getZoomRatioRange();
            m[ANDROID_CONTROL_ZOOM_RATIO_RANGE]
                .add<float>(zoomRatioRange.first)
                .add<float>(zoomRatioRange.second);
        }
    }
    {   // ANDROID_EDGE_...
        m[ANDROID_EDGE_AVAILABLE_EDGE_MODES]
            .add<uint8_t>(ANDROID_EDGE_MODE_OFF);
    }
    {   // ANDROID_FLASH_INFO_...
        const auto supportedFlashStrength = mHwCamera->getSupportedFlashStrength();
        if (supportedFlashStrength.first > 0) {
            m[ANDROID_FLASH_INFO_AVAILABLE] = uint8_t(ANDROID_FLASH_INFO_AVAILABLE_TRUE);
            m[ANDROID_FLASH_INFO_STRENGTH_MAXIMUM_LEVEL] =
                int32_t(supportedFlashStrength.first);
            m[ANDROID_FLASH_INFO_STRENGTH_DEFAULT_LEVEL] =
                int32_t(supportedFlashStrength.second);
        } else {
            m[ANDROID_FLASH_INFO_AVAILABLE] = uint8_t(ANDROID_FLASH_INFO_AVAILABLE_FALSE);
        }
    }
    {   // ANDROID_HOT_PIXEL_...
        m[ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES]
            .add<uint8_t>(ANDROID_HOT_PIXEL_MODE_OFF);
    }
    {   // ANDROID_JPEG_...
        {
            auto& v = m[ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES];
            for (const auto sz : mHwCamera->getAvailableThumbnailSizes()) {
                v.add<int32_t>(sz.width).add<int32_t>(sz.height);
            }
        }
        m[ANDROID_JPEG_MAX_SIZE] = int32_t(mHwCamera->getJpegMaxSize());
    }
    {   // ANDROID_LENS_...
        m[ANDROID_LENS_FACING] = uint8_t(mHwCamera->isBackFacing() ?
            ANDROID_LENS_FACING_BACK : ANDROID_LENS_FACING_FRONT);

        m[ANDROID_LENS_INFO_AVAILABLE_APERTURES]
            .add<float>(mHwCamera->getAperture());
        m[ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS]
            .add<float>(mHwCamera->getFocalLength());

        m[ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION]
            .add<uint8_t>(ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF);
        // ef60: 0 = fixed focus. With the actuator the distances are a scale
        // over its travel, not measured ones (UNCALIBRATED); the hyperfocal
        // distance is not known, 0 is the neutral value of this mandatory key.
        m[ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE] = float(0);
        m[ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE] =
            float(mHwCamera->getMinimumFocusDistance());
        m[ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION] =
            uint8_t(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED);
        // no lens shading map (see STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES),
        // 1x1 is the smallest size the key allows
        m[ANDROID_LENS_INFO_SHADING_MAP_SIZE].add<int32_t>(1).add<int32_t>(1);
    }
    {   // ANDROID_NOISE_REDUCTION_...
        m[ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES]
            .add<uint8_t>(ANDROID_NOISE_REDUCTION_MODE_OFF);
    }
    {   // ANDROID_REQUEST_...
        {
            const auto maxNumOutputStreams = mHwCamera->getMaxNumOutputStreams();
            m[ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS]
                .add<int32_t>(std::get<0>(maxNumOutputStreams))
                .add<int32_t>(std::get<1>(maxNumOutputStreams))
                .add<int32_t>(std::get<2>(maxNumOutputStreams));
        }

        m[ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS] = int32_t(0);
        m[ANDROID_REQUEST_PIPELINE_MAX_DEPTH] = uint8_t(mHwCamera->getPipelineMaxDepth());
        m[ANDROID_REQUEST_PARTIAL_RESULT_COUNT] = int32_t(1);
        {
            auto& availableCaps = m[ANDROID_REQUEST_AVAILABLE_CAPABILITIES];
            uint32_t availableCapsBitmap =
                mHwCamera->getAvailableCapabilitiesBitmap();

            for (int i = 0; availableCapsBitmap; ++i, availableCapsBitmap >>= 1) {
                if (availableCapsBitmap & 1) {
                    availableCaps.add<uint8_t>(i);
                }
            }
        }
    }
    {   // ANDROID_SCALER_...
        m[ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM] =
            float(mHwCamera->getMaxDigitalZoom());

        {
            auto& streamConfigurations = m[ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS];
            auto& minFrameDurations = m[ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS];
            auto& stallDurations = m[ANDROID_SCALER_AVAILABLE_STALL_DURATIONS];

            const int64_t minFrameDurationNs = mHwCamera->getMinFrameDurationNs();
            const int64_t stallFrameDurationNs = mHwCamera->getStallFrameDurationNs();
            const auto supportedFormats = mHwCamera->getSupportedPixelFormats();

            for (const auto& res : mHwCamera->getSupportedResolutions()) {
                for (const auto fmt : supportedFormats) {
                    const int32_t fmti = static_cast<int32_t>(fmt);

                    streamConfigurations
                        .add<int32_t>(fmti)
                        .add<int32_t>(res.width).add<int32_t>(res.height)
                        .add<int32_t>(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT);
                    minFrameDurations
                        .add<int64_t>(fmti)
                        .add<int64_t>(res.width).add<int64_t>(res.height)
                        .add<int64_t>(minFrameDurationNs);
                    stallDurations
                        .add<int64_t>(fmti)
                        .add<int64_t>(res.width).add<int64_t>(res.height)
                        .add<int64_t>((fmt == PixelFormat::BLOB) ? stallFrameDurationNs : 0);
                }
            }

            // ef60: still sizes above the streaming mode of the sensor, JPEG only
            for (const auto& res : mHwCamera->getSupportedStillResolutions()) {
                const int32_t fmti = static_cast<int32_t>(PixelFormat::BLOB);

                streamConfigurations
                    .add<int32_t>(fmti)
                    .add<int32_t>(res.width).add<int32_t>(res.height)
                    .add<int32_t>(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT);
                minFrameDurations
                    .add<int64_t>(fmti)
                    .add<int64_t>(res.width).add<int64_t>(res.height)
                    .add<int64_t>(minFrameDurationNs);
                stallDurations
                    .add<int64_t>(fmti)
                    .add<int64_t>(res.width).add<int64_t>(res.height)
                    .add<int64_t>(mHwCamera->getStillStallDurationNs());
            }
        }

        m[ANDROID_SCALER_CROPPING_TYPE] =
            uint8_t(ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY);
    }
    {   // ANDROID_SENSOR_...
        m[ANDROID_SENSOR_ORIENTATION] =
            int32_t(mHwCamera->getSensorOrientation());
        {
            const int32_t blackLevel = mHwCamera->getSensorBlackLevel();
            m[ANDROID_SENSOR_BLACK_LEVEL_PATTERN]
                .add<int32_t>(blackLevel).add<int32_t>(blackLevel)
                .add<int32_t>(blackLevel).add<int32_t>(blackLevel);
        }
        // ef60: no reference illuminant, calibration/colour transform or
        // forward matrix: they are RAW keys, RAW is not offered and the
        // emulator's matrices do not describe these sensors.

        m[ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES]
            .add<int32_t>(ANDROID_SENSOR_TEST_PATTERN_MODE_OFF);

        {
            const auto sensorSize = mHwCamera->getSensorSize();
            const auto physicalSize = mHwCamera->getSensorPhysicalSize();

            m[ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE]
                .add<int32_t>(0).add<int32_t>(0)
                .add<int32_t>(sensorSize.width)
                .add<int32_t>(sensorSize.height);
            m[ANDROID_SENSOR_INFO_PHYSICAL_SIZE]
                .add<float>(physicalSize.first)
                .add<float>(physicalSize.second);
            m[ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE]
                .add<int32_t>(sensorSize.width)
                .add<int32_t>(sensorSize.height);
            m[ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE]
                .add<int32_t>(0).add<int32_t>(0)
                .add<int32_t>(sensorSize.width)
                .add<int32_t>(sensorSize.height);
        }
        {
            const auto senitivityRange = mHwCamera->getSensorSensitivityRange();

            m[ANDROID_SENSOR_INFO_SENSITIVITY_RANGE]
                .add<int32_t>(senitivityRange.first)
                .add<int32_t>(senitivityRange.second);

            // ef60: the whole range is analogue gain, there is no digital gain
            m[ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY] =
                int32_t(senitivityRange.second);
        }

        m[ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT] =
            uint8_t(mHwCamera->getSensorColorFilterArrangement());

        {
            const auto exposureTimeRange = mHwCamera->getSensorExposureTimeRange();

            m[ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE]
                .add<int64_t>(exposureTimeRange.first)
                .add<int64_t>(exposureTimeRange.second);
        }

        m[ANDROID_SENSOR_INFO_MAX_FRAME_DURATION] =
            int64_t(mHwCamera->getSensorMaxFrameDuration());
        m[ANDROID_SENSOR_INFO_WHITE_LEVEL] = int32_t(mHwCamera->getSensorWhiteLevel());
        m[ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE] =
            uint8_t(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN);  // SYSTEM_TIME_MONOTONIC
    }
    {   // ANDROID_SHADING_...
        // ef60: no lens shading correction is applied
        m[ANDROID_SHADING_AVAILABLE_MODES]
            .add<uint8_t>(ANDROID_SHADING_MODE_OFF);
    }
    {   // ANDROID_STATISTICS_...
        m[ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES]
            .add<uint8_t>(ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
        m[ANDROID_STATISTICS_INFO_MAX_FACE_COUNT] = int32_t(0);
        m[ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES]
            .add<uint8_t>(ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF);
        m[ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES]
            .add<uint8_t>(ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF);
    }
    {   // ANDROID_INFO_...
        m[ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL] =
            uint8_t(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED);
    }
    {   // ANDROID_SYNC_
        m[ANDROID_SYNC_MAX_LATENCY] = ANDROID_SYNC_MAX_LATENCY_UNKNOWN;
    }
    {   // ANDROID_DISTORTION_CORRECTION_...
        m[ANDROID_DISTORTION_CORRECTION_AVAILABLE_MODES]
            .add<uint8_t>(ANDROID_DISTORTION_CORRECTION_MODE_OFF);
    }

    ////////////////////////////////////////////////////////////////////////////
    {
        const std::vector<uint32_t> keys = getSortedKeys(m);
        CameraMetadataValue& val = m[ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS];
        for (const uint32_t key : keys) {
            val.add<int32_t>(key);
        }
    }
    {
        CameraMetadataMap r = constructDefaultRequestSettingsImpl(RequestTemplate::PREVIEW);

        {
            const std::vector<uint32_t> keys = getSortedKeys(r);
            CameraMetadataValue& val = m[ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS];
            for (const uint32_t key : keys) {
                val.add<int32_t>(key);
            }
        }

        for (const uint32_t key : kExtraResultKeys) {
            r[key];
        }

        {
            const std::vector<uint32_t> keys = getSortedKeys(r);
            CameraMetadataValue& val = m[ANDROID_REQUEST_AVAILABLE_RESULT_KEYS];
            for (const uint32_t key : keys) {
                val.add<int32_t>(key);
            }
        }
    }

    auto maybeMetadata = serializeCameraMetadataMap(m);
    if (maybeMetadata) {
        *metadata = std::move(maybeMetadata.value());
        return ScopedAStatus::ok();
    } else {
        return toScopedAStatus(Status::INTERNAL_ERROR);
    }
}

ScopedAStatus CameraDevice::getPhysicalCameraCharacteristics(
        const std::string& /*physicalCameraId*/, CameraMetadata* /*metadata*/) {
    return toScopedAStatus(FAILURE(Status::OPERATION_NOT_SUPPORTED));
}

ScopedAStatus CameraDevice::getResourceCost(CameraResourceCost* cost) {
    cost->resourceCost = 100;
    return ScopedAStatus::ok();
}

ScopedAStatus CameraDevice::isStreamCombinationSupported(
        const StreamConfiguration& cfg, bool* support) {
    *support = CameraDeviceSession::isStreamCombinationSupported(cfg, *mHwCamera);
    return ScopedAStatus::ok();
}

ScopedAStatus CameraDevice::isStreamCombinationWithSettingsSupported(
        const StreamConfiguration& streams, bool* support) {
    return isStreamCombinationSupported(streams, support);
}

ScopedAStatus CameraDevice::open(const std::shared_ptr<ICameraDeviceCallback>& callback,
        std::shared_ptr<ICameraDeviceSession>* session) {
    if (hasFlash()) {
        // the light goes to the session; a torch that is on is switched off
        {
            std::lock_guard<std::mutex> guard(gTorchMutex);
            gFlashCameraOpen = true;
            torch::set(0);
        }
        torch::notify(mName, torch::Status::kNotAvailable);
    }
    *session = ndk::SharedRefBase::make<CameraDeviceSession>(
        mSelf.lock(), callback, *mHwCamera);
    return ScopedAStatus::ok();
}

ScopedAStatus CameraDevice::openInjectionSession(
        const std::shared_ptr<ICameraDeviceCallback>& /*callback*/,
        std::shared_ptr<ICameraInjectionSession>* /*session*/) {
    return toScopedAStatus(FAILURE(Status::OPERATION_NOT_SUPPORTED));
}

bool CameraDevice::hasFlash() const {
    return mHwCamera->getSupportedFlashStrength().first > 0;
}

void CameraDevice::onSessionClosed() {
    if (!hasFlash()) {
        return;
    }
    {
        std::lock_guard<std::mutex> guard(gTorchMutex);
        if (!gFlashCameraOpen) {
            return;
        }
        gFlashCameraOpen = false;
        torch::set(0);
    }
    torch::notify(mName, torch::Status::kOff);
}

ScopedAStatus CameraDevice::setTorchMode(const bool on) {
    if (!hasFlash()) {
        return toScopedAStatus(FAILURE(Status::OPERATION_NOT_SUPPORTED));
    }
    {
        std::lock_guard<std::mutex> guard(gTorchMutex);
        if (gFlashCameraOpen) {
            return toScopedAStatus(FAILURE(Status::CAMERA_IN_USE));
        }
        if (!torch::set(on ? gTorchStrength : 0)) {
            return toScopedAStatus(FAILURE(Status::INTERNAL_ERROR));
        }
    }
    torch::notify(mName, on ? torch::Status::kOn : torch::Status::kOff);
    return ScopedAStatus::ok();
}

ScopedAStatus CameraDevice::turnOnTorchWithStrengthLevel(const int32_t strength) {
    if (!hasFlash()) {
        return toScopedAStatus(FAILURE(Status::OPERATION_NOT_SUPPORTED));
    }
    if ((strength < 1) || (strength > torch::kMaxLevel)) {
        return toScopedAStatus(FAILURE(Status::ILLEGAL_ARGUMENT));
    }
    {
        std::lock_guard<std::mutex> guard(gTorchMutex);
        if (gFlashCameraOpen) {
            return toScopedAStatus(FAILURE(Status::CAMERA_IN_USE));
        }
        if (!torch::set(strength)) {
            return toScopedAStatus(FAILURE(Status::INTERNAL_ERROR));
        }
        gTorchStrength = strength;
    }
    torch::notify(mName, torch::Status::kOn);
    return ScopedAStatus::ok();
}

ScopedAStatus CameraDevice::getTorchStrengthLevel(int32_t* strength) {
    if (!hasFlash()) {
        return toScopedAStatus(FAILURE(Status::OPERATION_NOT_SUPPORTED));
    }
    std::lock_guard<std::mutex> guard(gTorchMutex);
    *strength = gTorchStrength;
    return ScopedAStatus::ok();
}

ScopedAStatus CameraDevice::constructDefaultRequestSettings(const RequestTemplate tpl,
                                                            CameraMetadata* metadata) {
    auto maybeMetadata = serializeCameraMetadataMap(
        constructDefaultRequestSettingsImpl(tpl));
    if (maybeMetadata) {
        *metadata = std::move(maybeMetadata.value());
        return ScopedAStatus::ok();
    } else {
        return toScopedAStatus(Status::INTERNAL_ERROR);
    }
}

ScopedAStatus CameraDevice::getSessionCharacteristics(
          const StreamConfiguration& /*sessionConfig*/,
          CameraMetadata* metadata) {
    CameraMetadataMap m;

    {
        const auto zoomRatioRange = mHwCamera->getZoomRatioRange();
        m[ANDROID_CONTROL_ZOOM_RATIO_RANGE]
            .add<float>(zoomRatioRange.first)
            .add<float>(zoomRatioRange.second);
    }

    m[ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM] =
        float(mHwCamera->getMaxDigitalZoom());

    auto maybeMetadata = serializeCameraMetadataMap(m);
    if (maybeMetadata) {
        *metadata = std::move(maybeMetadata.value());
        return ScopedAStatus::ok();
    } else {
        return toScopedAStatus(Status::INTERNAL_ERROR);
    }
}

CameraMetadataMap CameraDevice::constructDefaultRequestSettingsImpl(const RequestTemplate tpl) const {
    using namespace std::literals;
    const auto sensorSize = mHwCamera->getSensorSize();
    const std::pair<int32_t, int32_t> fpsRange = mHwCamera->getDefaultTargetFpsRange(tpl);

    CameraMetadataMap m;

    m[ANDROID_COLOR_CORRECTION_MODE] =
        uint8_t(ANDROID_COLOR_CORRECTION_MODE_FAST);
    m[ANDROID_COLOR_CORRECTION_ABERRATION_MODE] =
        uint8_t(ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF);
    m[ANDROID_CONTROL_AE_ANTIBANDING_MODE] =
        uint8_t(ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF);
    m[ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION] = int32_t(0);
    m[ANDROID_CONTROL_AE_LOCK] = uint8_t(ANDROID_CONTROL_AE_LOCK_OFF);
    m[ANDROID_CONTROL_AE_MODE] = uint8_t((tpl == RequestTemplate::MANUAL) ?
        ANDROID_CONTROL_AE_MODE_OFF : ANDROID_CONTROL_AE_MODE_ON);
    m[ANDROID_CONTROL_AE_TARGET_FPS_RANGE]
        .add<int32_t>(fpsRange.first).add<int32_t>(fpsRange.second);
    m[ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER] =
        uint8_t(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
    m[ANDROID_CONTROL_AF_MODE] = uint8_t(
        ((mHwCamera->getMinimumFocusDistance() <= 0) || (tpl == RequestTemplate::MANUAL)) ?
            ANDROID_CONTROL_AF_MODE_OFF :
        ((tpl == RequestTemplate::VIDEO_RECORD) || (tpl == RequestTemplate::VIDEO_SNAPSHOT)) ?
            ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO :
            ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    m[ANDROID_CONTROL_AF_TRIGGER] = uint8_t(ANDROID_CONTROL_AF_TRIGGER_IDLE);
    m[ANDROID_CONTROL_AWB_LOCK] = uint8_t(ANDROID_CONTROL_AWB_LOCK_OFF);
    m[ANDROID_CONTROL_AWB_MODE] = uint8_t((tpl == RequestTemplate::MANUAL) ?
        ANDROID_CONTROL_AWB_MODE_OFF : ANDROID_CONTROL_AWB_MODE_AUTO);
    m[ANDROID_CONTROL_CAPTURE_INTENT] = uint8_t(MapRequestTemplateToIntent(tpl));
    m[ANDROID_CONTROL_EFFECT_MODE] = uint8_t(ANDROID_CONTROL_EFFECT_MODE_OFF);
    m[ANDROID_CONTROL_MODE] = uint8_t((tpl == RequestTemplate::MANUAL) ?
        ANDROID_CONTROL_MODE_OFF : ANDROID_CONTROL_MODE_AUTO);
    m[ANDROID_CONTROL_SCENE_MODE] = uint8_t(ANDROID_CONTROL_SCENE_MODE_DISABLED);
    m[ANDROID_CONTROL_VIDEO_STABILIZATION_MODE] =
        uint8_t(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF);
    m[ANDROID_CONTROL_ZOOM_RATIO] = float(mHwCamera->getZoomRatioRange().first);

    m[ANDROID_EDGE_MODE] = uint8_t(ANDROID_EDGE_MODE_OFF);

    m[ANDROID_FLASH_MODE] = uint8_t(ANDROID_FLASH_MODE_OFF);

    m[ANDROID_HOT_PIXEL_MODE] = uint8_t(ANDROID_HOT_PIXEL_MODE_OFF);

    m[ANDROID_JPEG_ORIENTATION] = int32_t(0);
    m[ANDROID_JPEG_QUALITY] = uint8_t(85);
    m[ANDROID_JPEG_THUMBNAIL_QUALITY] = uint8_t(85);
    m[ANDROID_JPEG_THUMBNAIL_SIZE].add<int32_t>(0).add<int32_t>(0);

    m[ANDROID_LENS_APERTURE] = float(mHwCamera->getAperture());
    m[ANDROID_LENS_FOCAL_LENGTH] = float(mHwCamera->getFocalLength());
    m[ANDROID_LENS_FOCUS_DISTANCE] = float(0);  // (used with AF_MODE_OFF only)
    m[ANDROID_LENS_OPTICAL_STABILIZATION_MODE] =
        uint8_t(ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF);

    m[ANDROID_NOISE_REDUCTION_MODE] = uint8_t(ANDROID_NOISE_REDUCTION_MODE_OFF);

    m[ANDROID_SENSOR_TEST_PATTERN_MODE] = int32_t(ANDROID_SENSOR_TEST_PATTERN_MODE_OFF);

    m[ANDROID_REQUEST_ID] = int32_t(0);
    m[ANDROID_REQUEST_METADATA_MODE] = uint8_t(ANDROID_REQUEST_METADATA_MODE_FULL);

    m[ANDROID_SCALER_CROP_REGION]
        .add<int32_t>(0).add<int32_t>(0)
        .add<int32_t>(sensorSize.width - 1)
        .add<int32_t>(sensorSize.height - 1);

    m[ANDROID_SENSOR_EXPOSURE_TIME] = int64_t(mHwCamera->getDefaultSensorExpTime());
    m[ANDROID_SENSOR_FRAME_DURATION] = int64_t(mHwCamera->getDefaultSensorFrameDuration());
    m[ANDROID_SENSOR_SENSITIVITY] = int32_t(mHwCamera->getDefaultSensorSensitivity());

    m[ANDROID_SHADING_MODE] = uint8_t(ANDROID_SHADING_MODE_OFF);

    m[ANDROID_STATISTICS_FACE_DETECT_MODE] =
        uint8_t(ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
    m[ANDROID_STATISTICS_SHARPNESS_MAP_MODE] =
        uint8_t(ANDROID_STATISTICS_SHARPNESS_MAP_MODE_OFF);
    m[ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE] =
        uint8_t(ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF);
    m[ANDROID_STATISTICS_LENS_SHADING_MAP_MODE] =
        uint8_t(ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF);

    m[ANDROID_BLACK_LEVEL_LOCK] = uint8_t(ANDROID_BLACK_LEVEL_LOCK_OFF);
    m[ANDROID_DISTORTION_CORRECTION_MODE] =
        uint8_t(ANDROID_DISTORTION_CORRECTION_MODE_OFF);

    return m;
}

}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
