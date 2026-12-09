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

#pragma once

#include <stdint.h>

#include <vector>

namespace aidl {
namespace android {
namespace hardware {
namespace gnss {
namespace implementation {

/*
 * EF60: assistance data for the modem's location engine (QMI LOC, service 16, over QRTR).
 * Each call opens its own QRTR client, so it never competes with the tracking session's socket
 * (GnssHwConn) for responses and indications. Both block until the engine has answered.
 */

// Qualcomm XTRA (predicted orbits) file, e.g. xtra2.bin: QMI LOC inject predicted orbits data,
// 1 KB parts, each confirmed by its indication. True when the engine accepted every part.
bool qmiLocInjectXtra(const std::vector<uint8_t>& data);

// UTC time (ms since 1970-01-01) with its uncertainty: QMI LOC inject UTC time.
bool qmiLocInjectUtcTime(uint64_t utcMs, uint32_t uncertaintyMs);

// Log only: the engine's stored operation mode (one read, answered at once).
void qmiLocLogEngineConfig();

}  // namespace implementation
}  // namespace gnss
}  // namespace hardware
}  // namespace android
}  // namespace aidl
