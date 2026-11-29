/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Test tool (debuggable builds only): call the lights HAL directly, to check a light without
 * waiting for the framework to want it (notification blinking, button backlight).
 *
 *   ef60-light-test list
 *   ef60-light-test <id> <aarrggbb hex> [on_ms off_ms]
 * ids of the ef60 HAL: 0 backlight (not allowed here), 1 buttons, 2 notifications, 3 attention,
 * 4 battery. Colour 0 switches the light off.
 */

#include <aidl/android/hardware/light/ILights.h>
#include <android/binder_manager.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using aidl::android::hardware::light::BrightnessMode;
using aidl::android::hardware::light::FlashMode;
using aidl::android::hardware::light::HwLight;
using aidl::android::hardware::light::HwLightState;
using aidl::android::hardware::light::ILights;

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s list | <id> <aarrggbb> [on_ms off_ms]\n", argv[0]);
        return 2;
    }
    const std::string name = std::string(ILights::descriptor) + "/default";
    std::shared_ptr<ILights> lights =
            ILights::fromBinder(ndk::SpAIBinder(AServiceManager_waitForService(name.c_str())));
    if (!lights) {
        printf("RESULT LIGHT_TEST no lights HAL\n");
        return 1;
    }
    if (!strcmp(argv[1], "list")) {
        std::vector<HwLight> list;
        auto st = lights->getLights(&list);
        for (const HwLight& l : list)
            printf("light id %d type %d ordinal %d\n", l.id, static_cast<int>(l.type), l.ordinal);
        printf("RESULT LIGHT_TEST list %zu ok=%d\n", list.size(), st.isOk());
        return st.isOk() ? 0 : 1;
    }
    if (argc < 3) return 2;
    const int id = atoi(argv[1]);
    if (id == 0) {
        // the panel backlight belongs to the display stack; a test tool must not fight it
        printf("RESULT LIGHT_TEST id 0 (backlight) refused\n");
        return 2;
    }
    HwLightState state;
    state.color = static_cast<int32_t>(strtoul(argv[2], nullptr, 16));
    state.flashMode = FlashMode::NONE;
    state.flashOnMs = 0;
    state.flashOffMs = 0;
    state.brightnessMode = BrightnessMode::USER;
    if (argc >= 5) {
        state.flashMode = FlashMode::TIMED;
        state.flashOnMs = atoi(argv[3]);
        state.flashOffMs = atoi(argv[4]);
    }
    auto st = lights->setLightState(id, state);
    printf("RESULT LIGHT_TEST id %d color %08x flash %d/%d ms: %s\n", id,
           static_cast<uint32_t>(state.color), state.flashOnMs, state.flashOffMs,
           st.isOk() ? "ok" : st.getDescription().c_str());
    return st.isOk() ? 0 : 1;
}
