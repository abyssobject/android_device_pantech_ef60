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

#include <log/log.h>
#include "Ef60Camera.h"
#include "service_entry.h"

int main() {
    using ::android::hardware::camera::provider::implementation::hw::Ef60Camera;
    using ::android::hardware::camera::provider::implementation::hw::HwCameraFactory;
    using ::android::hardware::camera::provider::implementation::Span;

    // camera id 0 = rear (imx135), 1 = front (s5k6b2yx)
    const std::vector<HwCameraFactory> availableCameras = {
        [](){ return std::make_unique<Ef60Camera>(Ef60Camera::kRear); },
        [](){ return std::make_unique<Ef60Camera>(Ef60Camera::kFront); },
    };

    return serviceEntry(
        0,
        Span<const HwCameraFactory>(availableCameras.begin(),
                                    availableCameras.end()),
        4);
}
