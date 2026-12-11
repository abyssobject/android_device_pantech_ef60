#define LOG_TAG "lights-ef60"

#include "Lights.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <string.h>

using aidl::android::hardware::light::Lights;

int main(int argc, char** argv) {
    // init, post-fs-data: the panel gets the level it had before this boot (see Lights.cpp)
    if (argc > 1 && !strcmp(argv[1], "--restore")) {
        ndk::SharedRefBase::make<Lights>(/* restoreOnly= */ true)->restoreBacklight();
        return 0;
    }
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    std::shared_ptr<Lights> lights = ndk::SharedRefBase::make<Lights>();
    const std::string instance = std::string(Lights::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(lights->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK);
    lights->startMusic();
    ABinderProcess_joinThreadPool();
    return 1;
}
