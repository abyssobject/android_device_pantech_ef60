/*
 * ef60-timekeepd: keep the wall clock across reboots without writing the RTC.
 *
 * The PM8941 RTC of this phone has never been set: it is a counter that started at 1970 and keeps
 * running while the battery is in (the vendor system never writes it either - its time daemon
 * stores "real time minus RTC" and adds it back at boot). Mainline leaves the RTC read-only, the
 * kernel starts in 1970 and Android then jumps to the ROM's build time; without a network or a
 * SIM the clock stayed there (2026-12-01: 11 minutes behind after an install, the build being 11
 * minutes old; it would be days behind for an older build).
 *
 * This daemon does what the vendor's did:
 *   at start   system time = RTC counter + saved offset, if that is later than the current time
 *   afterwards saves "system time - RTC counter" whenever it has changed (network time, the
 *              user setting the clock), checked once a minute
 * The RTC itself is only read. The offset is one number in /data/vendor/ef60_time/offset.
 */
#define LOG_TAG "ef60-timekeepd"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <log/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RTC_EPOCH "/sys/class/rtc/rtc0/since_epoch"
#define OFFSET_FILE "/data/vendor/ef60_time/offset"
#define OFFSET_TMP OFFSET_FILE ".tmp"
#define CHECK_SECONDS 60
#define SAVE_THRESHOLD 2 /* seconds of change worth a write to flash */
/* an offset that puts the clock before this is not a real time (2024-01-01) */
#define MIN_VALID_TIME INT64_C(1704067200)

static int read_int64(const char *path, int64_t *out) {
    char buf[32];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    char *end;
    errno = 0;
    long long v = strtoll(buf, &end, 10);
    if (errno || end == buf) return -1;
    *out = v;
    return 0;
}

static int save_offset(int64_t offset) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRId64 "\n", offset);
    int fd = open(OFFSET_TMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int ok = write(fd, buf, len) == len && fsync(fd) == 0;
    close(fd);
    if (!ok || rename(OFFSET_TMP, OFFSET_FILE) != 0) {
        unlink(OFFSET_TMP);
        return -1;
    }
    return 0;
}

int main(void) {
    int64_t rtc = 0, offset = 0;
    bool have_offset = read_int64(OFFSET_FILE, &offset) == 0;

    if (read_int64(RTC_EPOCH, &rtc) != 0) {
        ALOGE("cannot read %s: %s; nothing to do", RTC_EPOCH, strerror(errno));
        for (;;) sleep(3600); /* stay alive: init would only restart us in a loop */
    }

    int64_t now = time(NULL);
    if (have_offset && rtc + offset >= MIN_VALID_TIME && rtc + offset > now + 1) {
        struct timespec ts = {.tv_sec = rtc + offset, .tv_nsec = 0};
        if (clock_settime(CLOCK_REALTIME, &ts) == 0) {
            ALOGI("clock set from the RTC counter: %" PRId64 " -> %" PRId64 " (+%" PRId64 " s)", now,
                  (int64_t)ts.tv_sec, (int64_t)ts.tv_sec - now);
        } else {
            ALOGE("clock_settime: %s", strerror(errno));
        }
    } else {
        ALOGI("clock left as it is (now %" PRId64 ", RTC %" PRId64 ", saved offset %s%" PRId64 ")",
              now, rtc, have_offset ? "" : "none ", have_offset ? offset : 0);
    }

    for (;;) {
        if (read_int64(RTC_EPOCH, &rtc) == 0) {
            int64_t current = (int64_t)time(NULL) - rtc;
            int64_t diff = current - offset;
            /* a clock still at the build time must not replace a better offset: only ever save
             * an offset that moves the clock forward, or any offset when there is none yet.
             * (Setting the clock back by hand is then not remembered across a reboot.) */
            if (current + rtc >= MIN_VALID_TIME &&
                (!have_offset || diff >= SAVE_THRESHOLD)) {
                if (save_offset(current) == 0) {
                    ALOGI("offset saved: %" PRId64 " (was %s%" PRId64 ")", current,
                          have_offset ? "" : "none ", have_offset ? offset : 0);
                    offset = current;
                    have_offset = true;
                } else {
                    ALOGE("cannot save the offset: %s", strerror(errno));
                }
            }
        }
        sleep(CHECK_SECONDS);
    }
}
