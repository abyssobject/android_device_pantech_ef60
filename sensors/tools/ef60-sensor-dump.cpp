/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Test tool (not part of the ROM image): register one sensor through the Android sensor
 * service and print its events, so that the whole path ADSP -> HAL -> SensorService can be
 * checked from adb without an app.
 *
 *   ef60-sensor-dump <type> [seconds] [rate_hz]
 *   type: 1 accelerometer, 2 magnetic field, 4 gyroscope, 5 light, 8 proximity, ...
 *   ef60-sensor-dump list
 */

#include <android/looper.h>
#include <android/sensor.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <type>|list [seconds] [rate_hz]\n", argv[0]);
        return 2;
    }
    ASensorManager* mgr = ASensorManager_getInstanceForPackage("ef60.sensordump");
    if (!mgr) {
        printf("RESULT SENSOR_DUMP no sensor manager\n");
        return 1;
    }
    if (!strcmp(argv[1], "list")) {
        ASensorList list;
        int n = ASensorManager_getSensorList(mgr, &list);
        for (int i = 0; i < n; i++) {
            printf("type %2d handle %d  %-28s %-8s min_delay %d us  res %.5f\n",
                   ASensor_getType(list[i]), ASensor_getHandle(list[i]), ASensor_getName(list[i]),
                   ASensor_getVendor(list[i]), ASensor_getMinDelay(list[i]),
                   ASensor_getResolution(list[i]));
        }
        printf("RESULT SENSOR_DUMP list %d\n", n);
        return 0;
    }

    int type = atoi(argv[1]);
    double seconds = argc > 2 ? atof(argv[2]) : 3.0;
    int rate = argc > 3 ? atoi(argv[3]) : 10;
    if (rate < 1) rate = 1;

    const ASensor* sensor = ASensorManager_getDefaultSensor(mgr, type);
    if (!sensor) {
        printf("RESULT SENSOR_DUMP type %d: no such sensor\n", type);
        return 1;
    }
    printf("sensor: %s (%s), type %d, handle %d\n", ASensor_getName(sensor),
           ASensor_getVendor(sensor), type, ASensor_getHandle(sensor));

    ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    ASensorEventQueue* queue = ASensorManager_createEventQueue(mgr, looper, 1, nullptr, nullptr);
    if (!queue || ASensorEventQueue_registerSensor(queue, sensor, 1000000 / rate, 0) < 0) {
        printf("RESULT SENSOR_DUMP type %d: register failed\n", type);
        return 1;
    }

    int events = 0;
    double sum[3] = {0, 0, 0}, lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
    int lastAccuracy = -99;
    const double end = now() + seconds;
    while (now() < end) {
        ALooper_pollOnce(200, nullptr, nullptr, nullptr);
        ASensorEvent ev;
        while (ASensorEventQueue_getEvents(queue, &ev, 1) > 0) {
            if (ev.type != type) continue;
            int accuracy = ev.vector.status;
            for (int k = 0; k < 3; k++) {
                double v = ev.data[k];
                sum[k] += v;
                if (!events || v < lo[k]) lo[k] = v;
                if (!events || v > hi[k]) hi[k] = v;
            }
            if (events < 8 || accuracy != lastAccuracy) {
                printf("%14.6f  %10.4f %10.4f %10.4f  accuracy %d\n", ev.timestamp / 1e9,
                       ev.data[0], ev.data[1], ev.data[2], accuracy);
            }
            lastAccuracy = accuracy;
            events++;
        }
    }
    ASensorEventQueue_disableSensor(queue, sensor);
    ASensorManager_destroyEventQueue(mgr, queue);

    if (events) {
        printf("mean %10.4f %10.4f %10.4f\n", sum[0] / events, sum[1] / events, sum[2] / events);
        printf("min  %10.4f %10.4f %10.4f\n", lo[0], lo[1], lo[2]);
        printf("max  %10.4f %10.4f %10.4f\n", hi[0], hi[1], hi[2]);
    }
    printf("RESULT SENSOR_DUMP type %d events %d in %.1f s (%.1f Hz asked %d) last_accuracy %d\n",
           type, events, seconds, events / seconds, rate, lastAccuracy);
    return events ? 0 : 1;
}
