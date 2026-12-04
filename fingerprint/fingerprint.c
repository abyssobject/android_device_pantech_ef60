/*
 * Fingerprint HAL (legacy module 2.1, served by
 * android.hardware.biometrics.fingerprint@2.1-service) for the FPC1080 rear
 * swipe sensor of the Pantech IM-A900, with the stock CrucialTec matcher
 * (libfpc1080_jni.so of firmware S0223237).
 *
 * Security model (see docs/FINGERPRINT.md):
 *  - The device has no TEE: matching runs in this process, so the sensor is
 *    declared BIOMETRIC_WEAK (config_biometric_sensors). Authentication tokens
 *    carry no HMAC; they cannot unlock Keystore keys, which WEAK sensors never
 *    may anyway. Lockout is enforced by the framework (HIDL sensors).
 *  - Templates live in credential encrypted storage, /data/vendor_ce/<user>/fpdata
 *    (FBE CE key, unlocked only by the user's PIN/pattern/password), SELinux
 *    type fingerprint_vendor_data_file, mode 0600. Before the first unlock after
 *    boot the templates cannot be read, so no finger can match.
 *  - The device encrypted directory /data/vendor_de/<user>/fpdata only holds the
 *    enrolled finger ids, the authenticator id and the secure user id, so the
 *    framework sees the enrollments before the first unlock.
 *  - Raw frames exist only in this process while one swipe is matched and are
 *    wiped afterwards; nothing image-like is written to storage.
 *  - Enrollment needs an auth token of the user's credential for the
 *    challenge handed out by pre_enroll.
 */

#define LOG_TAG "fpc1080_hal"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <hardware/fingerprint.h>
#include <hardware/hardware.h>
#include <log/log.h>

/* stock CrucialTec matcher (libfpc1080_jni.so) */
int CS_Enrol(unsigned char* frames, int count, int finger, int trial, const char* path);
int CS_Verify(unsigned char* frames, int count, const char* path);
void CS_SetSecurityLevel(int level);
int CS_GetDefaultSecurityLevel(void);
int CS_IsEnrolled(int finger, const char* path);
int CS_GetEnrolledFingerList(const char* path, int* list, int size);
int CS_DeleteTemplate(int finger, const char* path);

#define CS_ERROR_NO_MATCH (-60006)
/* CS_VerifyUUIDWithAdaptiveMode: the swipe was reconstructed but no ridge feature was found. */
#define CS_ERROR_NO_FEATURES (-60007)
#define CS_ERROR_IMAGE_TOO_SHORT (-60011)

/* kernel driver drivers/misc/fpc1080.c */
#define FPC1080_DEVICE "/dev/fpc1080"
#define FPC1080_IOCTL_START_CAPTURE _IO(0xfc, 0)
#define FPC1080_IOCTL_ABORT_CAPTURE _IO(0xfc, 1)
#define FPC1080_FRAME_SIZE 1024
#define FPC1080_MAX_FRAMES 500

#define MAX_FINGERS 5
#define ENROLL_SAMPLES 3
#define TEMPLATE_NAME "csfp.tpl"
#define META_NAME "fpc1080.meta"
#define DE_FMT "/data/vendor_de/%d/fpdata"
#define CE_FMT "/data/vendor_ce/%d/fpdata"

typedef enum { STATE_IDLE = 0, STATE_ENROLL, STATE_SCAN, STATE_EXIT } worker_state_t;

/* Persistent, non-biometric state of one user (DE storage). */
typedef struct {
    uint32_t enrolled;       /* bit n: finger id n is enrolled */
    uint32_t pending_delete; /* removed while CE was locked */
    uint64_t authenticator_id;
    uint64_t secure_user_id;
} meta_t;

typedef struct {
    fingerprint_device_t device; /* must be first */

    pthread_t worker;
    pthread_mutex_t lock;        /* everything below */
    pthread_mutex_t engine_lock; /* serializes the matcher and template files */
    pthread_cond_t cond;
    int wake_fd; /* eventfd: the requested operation changed */

    worker_state_t state;
    uint32_t generation;
    uint64_t op_id;
    uint64_t challenge;
    uint32_t enroll_fid;
    uint32_t enroll_timeout_sec;

    int user_id; /* -1 until set_active_group */
    uint32_t gid;
    char de_dir[PATH_MAX];
    char ce_dir[PATH_MAX];
    char template_path[PATH_MAX];
    meta_t meta;

    int security_level;
    uint8_t* frames;
} fpc_dev_t;

/******************************************************************************/

static void secure_wipe(void* p, size_t n) {
    volatile uint8_t* v = (volatile uint8_t*)p;
    while (n--)
        *v++ = 0;
}

static uint64_t now_ms(clockid_t clock) {
    struct timespec ts;
    clock_gettime(clock, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static uint64_t rand64(void) {
    uint64_t r = 0;
    while (r == 0)
        arc4random_buf(&r, sizeof(r));
    return r;
}

static void notify_msg(fpc_dev_t* dev, const fingerprint_msg_t* msg) {
    fingerprint_notify_t notify;
    pthread_mutex_lock(&dev->lock);
    notify = dev->device.notify;
    pthread_mutex_unlock(&dev->lock);
    if (notify)
        notify(msg);
}

static uint32_t active_gid(fpc_dev_t* dev) {
    uint32_t gid;
    pthread_mutex_lock(&dev->lock);
    gid = dev->gid;
    pthread_mutex_unlock(&dev->lock);
    return gid;
}

static void send_error(fpc_dev_t* dev, fingerprint_error_t err) {
    fingerprint_msg_t msg = {0};
    msg.type = FINGERPRINT_ERROR;
    msg.data.error = err;
    ALOGI("error %d", (int)err);
    notify_msg(dev, &msg);
}

static void send_acquired(fpc_dev_t* dev, fingerprint_acquired_info_t info) {
    fingerprint_msg_t msg = {0};
    msg.type = FINGERPRINT_ACQUIRED;
    msg.data.acquired.acquired_info = info;
    notify_msg(dev, &msg);
}

static void send_enroll(fpc_dev_t* dev, uint32_t fid, uint32_t remaining) {
    fingerprint_msg_t msg = {0};
    msg.type = FINGERPRINT_TEMPLATE_ENROLLING;
    msg.data.enroll.finger.gid = active_gid(dev);
    msg.data.enroll.finger.fid = fid;
    msg.data.enroll.samples_remaining = remaining;
    notify_msg(dev, &msg);
}

/* fid 0 reports a rejected finger. */
static void send_authenticated(fpc_dev_t* dev, uint32_t fid) {
    fingerprint_msg_t msg = {0};
    msg.type = FINGERPRINT_AUTHENTICATED;
    msg.data.authenticated.finger.gid = active_gid(dev);
    msg.data.authenticated.finger.fid = fid;
    if (fid != 0) {
        hw_auth_token_t* hat = &msg.data.authenticated.hat;
        hat->version = HW_AUTH_TOKEN_VERSION;
        hat->authenticator_type = htobe32(HW_AUTH_FINGERPRINT);
        pthread_mutex_lock(&dev->lock);
        hat->challenge = dev->op_id;
        hat->user_id = dev->meta.secure_user_id;
        hat->authenticator_id = dev->meta.authenticator_id;
        pthread_mutex_unlock(&dev->lock);
        hat->timestamp = htobe64(now_ms(CLOCK_BOOTTIME));
        /* hat->hmac stays zero: there is no key shared with a secure world. */
    }
    notify_msg(dev, &msg);
}

static void send_removed(fpc_dev_t* dev, uint32_t fid, uint32_t remaining) {
    fingerprint_msg_t msg = {0};
    msg.type = FINGERPRINT_TEMPLATE_REMOVED;
    msg.data.removed.finger.gid = active_gid(dev);
    msg.data.removed.finger.fid = fid;
    msg.data.removed.remaining_templates = remaining;
    notify_msg(dev, &msg);
}

static void send_enumerated(fpc_dev_t* dev, uint32_t fid, uint32_t remaining) {
    fingerprint_msg_t msg = {0};
    msg.type = FINGERPRINT_TEMPLATE_ENUMERATING;
    msg.data.enumerated.finger.gid = active_gid(dev);
    msg.data.enumerated.finger.fid = fid;
    msg.data.enumerated.remaining_templates = remaining;
    notify_msg(dev, &msg);
}

static int count_bits(uint32_t v) {
    return __builtin_popcount(v);
}

/******************************************************************************/
/* metadata (DE) */

static int meta_load(const char* de_dir, meta_t* m) {
    char path[PATH_MAX], line[128];
    FILE* f;

    memset(m, 0, sizeof(*m));
    snprintf(path, sizeof(path), "%s/%s", de_dir, META_NAME);
    f = fopen(path, "re");
    if (f == NULL)
        return errno == ENOENT ? 0 : -errno;
    while (fgets(line, sizeof(line), f)) {
        unsigned int u;
        uint64_t v;
        if (sscanf(line, "enrolled %x", &u) == 1)
            m->enrolled = u & (((1u << MAX_FINGERS) - 1) << 1);
        else if (sscanf(line, "pending_delete %x", &u) == 1)
            m->pending_delete = u;
        else if (sscanf(line, "authenticator_id %" SCNx64, &v) == 1)
            m->authenticator_id = v;
        else if (sscanf(line, "secure_user_id %" SCNx64, &v) == 1)
            m->secure_user_id = v;
    }
    fclose(f);
    return 0;
}

/* Atomic replace: write a temporary file, fsync, rename, fsync the directory. */
static int meta_store(const char* de_dir, const meta_t* m) {
    char path[PATH_MAX], tmp[PATH_MAX];
    int fd, dfd, ret = 0;
    FILE* f;

    snprintf(path, sizeof(path), "%s/%s", de_dir, META_NAME);
    snprintf(tmp, sizeof(tmp), "%s/%s.tmp", de_dir, META_NAME);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -errno;
    f = fdopen(fd, "w");
    if (f == NULL) {
        ret = -errno;
        close(fd);
        unlink(tmp);
        return ret;
    }
    fprintf(f, "version 1\nenrolled %x\npending_delete %x\nauthenticator_id %" PRIx64
               "\nsecure_user_id %" PRIx64 "\n",
            m->enrolled, m->pending_delete, m->authenticator_id, m->secure_user_id);
    if (fflush(f) != 0 || fsync(fd) != 0)
        ret = -errno;
    fclose(f);
    if (ret == 0 && rename(tmp, path) != 0)
        ret = -errno;
    if (ret != 0) {
        unlink(tmp);
        return ret;
    }
    dfd = open(de_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    return 0;
}

/******************************************************************************/
/* templates (CE) - call with engine_lock held */

/* The CE directory exists (created by vold) and is readable only after the first unlock. */
static bool ce_ready(const char* ce_dir) {
    return ce_dir[0] != '\0' && access(ce_dir, R_OK | W_OK | X_OK) == 0;
}

static uint32_t engine_enrolled(const char* tpl) {
    int list[MAX_FINGERS + 4], n;
    uint32_t mask = 0;

    if (access(tpl, F_OK) != 0)
        return 0;
    n = CS_GetEnrolledFingerList(tpl, list, MAX_FINGERS + 4);
    if (n < 0) {
        ALOGE("CS_GetEnrolledFingerList: %d", n);
        return 0;
    }
    if (n > MAX_FINGERS + 4)
        n = MAX_FINGERS + 4;
    for (int i = 0; i < n; i++)
        if (list[i] >= 1 && list[i] <= MAX_FINGERS)
            mask |= 1u << list[i];
    return mask;
}

static void engine_delete(const char* tpl, uint32_t fid) {
    int ret = CS_DeleteTemplate((int)fid, tpl);
    ALOGI("CS_DeleteTemplate(%u): %d", fid, ret);
}

/*
 * With no finger left the template file goes away entirely, together with the
 * copy the matcher keeps next to it (<template>.bak, rewritten on every store):
 * a leftover copy would still hold the last deleted finger.
 */
static void engine_drop_if_empty(const char* tpl) {
    char bak[PATH_MAX];

    if (access(tpl, F_OK) == 0 && engine_enrolled(tpl) != 0)
        return;
    if (unlink(tpl) != 0 && errno != ENOENT)
        ALOGE("unlink template: %s", strerror(errno));
    if (snprintf(bak, sizeof(bak), "%s.bak", tpl) < (int)sizeof(bak) &&
        unlink(bak) != 0 && errno != ENOENT)
        ALOGE("unlink template copy: %s", strerror(errno));
}

/*
 * Brings the CE templates in line with the DE metadata once CE is readable:
 * deletions made while CE was locked are applied, and templates the metadata
 * does not list (an interrupted enrollment) are removed.
 * Call with engine_lock held, not dev->lock.
 */
static void sync_templates(fpc_dev_t* dev) {
    char ce[PATH_MAX], de[PATH_MAX], tpl[PATH_MAX];
    meta_t m;
    uint32_t have, stale;

    pthread_mutex_lock(&dev->lock);
    strlcpy(ce, dev->ce_dir, sizeof(ce));
    strlcpy(de, dev->de_dir, sizeof(de));
    strlcpy(tpl, dev->template_path, sizeof(tpl));
    m = dev->meta;
    pthread_mutex_unlock(&dev->lock);

    if (!ce_ready(ce))
        return;
    have = engine_enrolled(tpl);
    stale = have & ~m.enrolled;
    for (uint32_t fid = 1; fid <= MAX_FINGERS; fid++)
        if (stale & (1u << fid))
            engine_delete(tpl, fid);
    if (stale)
        engine_drop_if_empty(tpl);

    /* Fingers listed in the metadata whose template is gone cannot match any more. */
    if ((m.enrolled & ~have) || m.pending_delete) {
        m.enrolled &= have;
        m.pending_delete = 0;
        if (meta_store(de, &m) == 0) {
            pthread_mutex_lock(&dev->lock);
            dev->meta = m;
            pthread_mutex_unlock(&dev->lock);
        }
    }
}

/******************************************************************************/
/* capture */

static bool operation_active(fpc_dev_t* dev, uint32_t generation) {
    bool active;
    pthread_mutex_lock(&dev->lock);
    active = dev->generation == generation;
    pthread_mutex_unlock(&dev->lock);
    return active;
}

static void finish_operation(fpc_dev_t* dev, uint32_t generation) {
    pthread_mutex_lock(&dev->lock);
    if (dev->generation == generation)
        dev->state = STATE_IDLE;
    pthread_mutex_unlock(&dev->lock);
}

static void drain_wake(fpc_dev_t* dev) {
    uint64_t v;
    while (read(dev->wake_fd, &v, sizeof(v)) == sizeof(v))
        ;
}

/*
 * One swipe into dev->frames; returns the number of frames (0: the capture
 * ended without a swipe, e.g. on system suspend), -ECANCELED or -ETIMEDOUT.
 * Blocks in poll() without a timeout unless a deadline is given.
 */
static int capture_swipe(fpc_dev_t* dev, uint32_t generation, uint64_t deadline_ms) {
    const size_t capacity = (size_t)FPC1080_MAX_FRAMES * FPC1080_FRAME_SIZE;
    uint8_t scrap[FPC1080_FRAME_SIZE];
    size_t off = 0;
    int ret = 0, fd;

    fd = open(FPC1080_DEVICE, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ret = -errno;
        ALOGE("open %s: %s", FPC1080_DEVICE, strerror(errno));
        return ret;
    }
    if (ioctl(fd, FPC1080_IOCTL_START_CAPTURE, 0) != 0) {
        ret = -errno;
        ALOGE("start capture: %s", strerror(errno));
        close(fd);
        return ret;
    }

    for (;;) {
        struct pollfd p[2] = {{.fd = fd, .events = POLLIN}, {.fd = dev->wake_fd, .events = POLLIN}};
        int timeout = -1, n;

        if (!operation_active(dev, generation)) {
            ret = -ECANCELED;
            break;
        }
        if (deadline_ms) {
            uint64_t now = now_ms(CLOCK_MONOTONIC);
            if (now >= deadline_ms) {
                ret = -ETIMEDOUT;
                break;
            }
            timeout = (int)(deadline_ms - now);
        }
        n = poll(p, 2, timeout);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ret = -errno;
            break;
        }
        if (p[1].revents & POLLIN) {
            drain_wake(dev);
            continue;
        }
        if (p[0].revents & POLLIN) {
            uint8_t* dst = off < capacity ? dev->frames + off : scrap;
            size_t space = off < capacity ? capacity - off : sizeof(scrap);
            ssize_t r = read(fd, dst, space);
            if (r < 0) {
                if (errno == EINTR)
                    continue;
                ret = -errno;
                break;
            }
            if (dst != scrap)
                off += (size_t)r;
            else
                secure_wipe(scrap, sizeof(scrap));
            continue;
        }
        if (p[0].revents & (POLLHUP | POLLERR)) {
            if (p[0].revents & POLLERR) {
                ssize_t r = read(fd, scrap, sizeof(scrap));
                ret = r < 0 ? -errno : -EIO;
                ALOGE("capture failed: %d", ret);
            }
            break;
        }
    }

    if (ret == -ECANCELED || ret == -ETIMEDOUT)
        ioctl(fd, FPC1080_IOCTL_ABORT_CAPTURE, 0);
    close(fd); /* the driver puts the sensor into deep sleep */
    if (ret < 0) {
        secure_wipe(dev->frames, off);
        return ret;
    }
    return (int)(off / FPC1080_FRAME_SIZE);
}

/* An operation was replaced by cancel(): report it. */
static void report_canceled(fpc_dev_t* dev) {
    worker_state_t state;
    pthread_mutex_lock(&dev->lock);
    state = dev->state;
    pthread_mutex_unlock(&dev->lock);
    if (state == STATE_IDLE)
        send_error(dev, FINGERPRINT_ERROR_CANCELED);
}

/******************************************************************************/
/* operations (worker thread) */

static void do_enroll(fpc_dev_t* dev, uint32_t generation) {
    char tpl[PATH_MAX], de[PATH_MAX];
    uint32_t fid, timeout_sec;
    uint64_t deadline = 0;
    int trial = 0;

    pthread_mutex_lock(&dev->lock);
    fid = dev->enroll_fid;
    timeout_sec = dev->enroll_timeout_sec;
    strlcpy(tpl, dev->template_path, sizeof(tpl));
    strlcpy(de, dev->de_dir, sizeof(de));
    pthread_mutex_unlock(&dev->lock);
    if (timeout_sec)
        deadline = now_ms(CLOCK_MONOTONIC) + (uint64_t)timeout_sec * 1000;

    /* A leftover of an interrupted enrollment of this id must not be extended. */
    pthread_mutex_lock(&dev->engine_lock);
    if (access(tpl, F_OK) == 0 && CS_IsEnrolled((int)fid, tpl) > 0)
        engine_delete(tpl, fid);
    pthread_mutex_unlock(&dev->engine_lock);

    while (trial < ENROLL_SAMPLES) {
        int frames, ret;

        frames = capture_swipe(dev, generation, deadline);
        if (frames == 0)
            continue;
        if (frames < 0) {
            pthread_mutex_lock(&dev->engine_lock);
            if (trial > 0)
                engine_delete(tpl, fid);
            engine_drop_if_empty(tpl);
            pthread_mutex_unlock(&dev->engine_lock);
            if (frames == -ECANCELED) {
                report_canceled(dev);
                return;
            }
            send_error(dev, frames == -ETIMEDOUT ? FINGERPRINT_ERROR_TIMEOUT
                                                 : FINGERPRINT_ERROR_HW_UNAVAILABLE);
            finish_operation(dev, generation);
            return;
        }

        pthread_mutex_lock(&dev->engine_lock);
        ret = CS_Enrol(dev->frames, frames, (int)fid, trial, tpl);
        pthread_mutex_unlock(&dev->engine_lock);
        secure_wipe(dev->frames, (size_t)frames * FPC1080_FRAME_SIZE);
        ALOGI("enroll fid %u sample %d: %d frames, result %d", fid, trial, frames, ret);

        if (ret == CS_ERROR_IMAGE_TOO_SHORT) {
            send_acquired(dev, FINGERPRINT_ACQUIRED_PARTIAL);
            continue;
        }
        if (ret != 0) {
            send_acquired(dev, FINGERPRINT_ACQUIRED_INSUFFICIENT);
            continue;
        }

        trial++;
        send_acquired(dev, FINGERPRINT_ACQUIRED_GOOD);
        if (trial < ENROLL_SAMPLES) {
            send_enroll(dev, fid, ENROLL_SAMPLES - trial);
            continue;
        }

        /* Last sample: record the finger in the metadata before reporting success. */
        pthread_mutex_lock(&dev->lock);
        meta_t m = dev->meta;
        pthread_mutex_unlock(&dev->lock);
        m.enrolled |= 1u << fid;
        m.pending_delete &= ~(1u << fid);
        m.authenticator_id = rand64();
        if (meta_store(de, &m) != 0) {
            ALOGE("cannot store metadata");
            pthread_mutex_lock(&dev->engine_lock);
            engine_delete(tpl, fid);
            engine_drop_if_empty(tpl);
            pthread_mutex_unlock(&dev->engine_lock);
            send_error(dev, FINGERPRINT_ERROR_UNABLE_TO_PROCESS);
            finish_operation(dev, generation);
            return;
        }
        pthread_mutex_lock(&dev->lock);
        dev->meta = m;
        pthread_mutex_unlock(&dev->lock);
        send_enroll(dev, fid, 0);
    }
    finish_operation(dev, generation);
}

static void do_scan(fpc_dev_t* dev, uint32_t generation) {
    char tpl[PATH_MAX], ce[PATH_MAX];
    int level;

    pthread_mutex_lock(&dev->lock);
    strlcpy(tpl, dev->template_path, sizeof(tpl));
    strlcpy(ce, dev->ce_dir, sizeof(ce));
    level = dev->security_level;
    pthread_mutex_unlock(&dev->lock);

    for (;;) {
        uint32_t enrolled;
        int frames, ret = CS_ERROR_NO_MATCH;

        frames = capture_swipe(dev, generation, 0);
        if (frames == 0)
            continue;
        if (frames == -ECANCELED) {
            report_canceled(dev);
            return;
        }
        if (frames < 0) {
            send_error(dev, FINGERPRINT_ERROR_HW_UNAVAILABLE);
            finish_operation(dev, generation);
            return;
        }

        pthread_mutex_lock(&dev->lock);
        enrolled = dev->meta.enrolled;
        pthread_mutex_unlock(&dev->lock);

        pthread_mutex_lock(&dev->engine_lock);
        if (ce_ready(ce)) {
            sync_templates(dev);
            CS_SetSecurityLevel(level);
            ret = CS_Verify(dev->frames, frames, tpl);
        } else {
            /* Credential storage still locked: no template is readable, nothing can match. */
            ALOGI("templates locked until the first unlock");
        }
        pthread_mutex_unlock(&dev->engine_lock);
        secure_wipe(dev->frames, (size_t)frames * FPC1080_FRAME_SIZE);
        ALOGI("verify: %d frames, result %d", frames, ret);

        if (!operation_active(dev, generation)) {
            report_canceled(dev);
            return;
        }
        /*
         * Unusable swipes are not match attempts: tell the user to swipe again instead of
         * counting a failure towards the lockout.
         */
        if (ret == CS_ERROR_IMAGE_TOO_SHORT) {
            send_acquired(dev, FINGERPRINT_ACQUIRED_PARTIAL);
            continue;
        }
        if (ret == CS_ERROR_NO_FEATURES) {
            send_acquired(dev, FINGERPRINT_ACQUIRED_INSUFFICIENT);
            continue;
        }
        send_acquired(dev, FINGERPRINT_ACQUIRED_GOOD);
        if (ret >= 1 && ret <= MAX_FINGERS && (enrolled & (1u << ret))) {
            send_authenticated(dev, (uint32_t)ret);
            finish_operation(dev, generation);
            return;
        }
        if (ret > 0)
            ALOGW("matcher returned finger %d, which is not enrolled", ret);
        else if (ret != CS_ERROR_NO_MATCH && ret != 0)
            ALOGE("CS_Verify: %d", ret);
        /* Rejected: the framework counts the failure and keeps listening. */
        send_authenticated(dev, 0);
    }
}

static void* worker_main(void* data) {
    fpc_dev_t* dev = (fpc_dev_t*)data;

    for (;;) {
        worker_state_t state;
        uint32_t generation;

        pthread_mutex_lock(&dev->lock);
        while (dev->state == STATE_IDLE)
            pthread_cond_wait(&dev->cond, &dev->lock);
        state = dev->state;
        generation = dev->generation;
        pthread_mutex_unlock(&dev->lock);

        drain_wake(dev);
        if (state == STATE_EXIT)
            break;
        if (state == STATE_ENROLL)
            do_enroll(dev, generation);
        else if (state == STATE_SCAN)
            do_scan(dev, generation);
    }
    return NULL;
}

/* Call with dev->lock held. */
static void request_state_locked(fpc_dev_t* dev, worker_state_t state) {
    uint64_t one = 1;
    dev->state = state;
    dev->generation++;
    pthread_cond_broadcast(&dev->cond);
    if (write(dev->wake_fd, &one, sizeof(one)) != sizeof(one))
        ALOGE("wake: %s", strerror(errno));
}

/******************************************************************************/
/* fingerprint_device_t */

static uint64_t fpc_pre_enroll(struct fingerprint_device* device) {
    fpc_dev_t* dev = (fpc_dev_t*)device;
    uint64_t challenge = rand64();
    pthread_mutex_lock(&dev->lock);
    dev->challenge = challenge;
    pthread_mutex_unlock(&dev->lock);
    return challenge;
}

static int fpc_post_enroll(struct fingerprint_device* device) {
    fpc_dev_t* dev = (fpc_dev_t*)device;
    pthread_mutex_lock(&dev->lock);
    dev->challenge = 0;
    pthread_mutex_unlock(&dev->lock);
    return 0;
}

static int fpc_enroll(struct fingerprint_device* device, const hw_auth_token_t* hat, uint32_t gid,
                      uint32_t timeout_sec) {
    fpc_dev_t* dev = (fpc_dev_t*)device;
    uint32_t used, fid;

    if (hat == NULL || hat->version != HW_AUTH_TOKEN_VERSION)
        return -EPROTONOSUPPORT;

    pthread_mutex_lock(&dev->lock);
    /* Only a token of the user's credential for our challenge allows enrolling. */
    if (dev->challenge == 0 || hat->challenge != dev->challenge ||
        !(be32toh(hat->authenticator_type) & HW_AUTH_PASSWORD)) {
        pthread_mutex_unlock(&dev->lock);
        ALOGE("enroll: auth token does not match the pending challenge");
        return -EPERM;
    }
    if (dev->user_id < 0 || gid != dev->gid) {
        pthread_mutex_unlock(&dev->lock);
        return -EINVAL;
    }
    if (!ce_ready(dev->ce_dir)) {
        pthread_mutex_unlock(&dev->lock);
        ALOGE("enroll: credential storage %s not available", dev->ce_dir);
        send_error(dev, FINGERPRINT_ERROR_UNABLE_TO_PROCESS);
        return 0;
    }
    used = dev->meta.enrolled;
    for (fid = 1; fid <= MAX_FINGERS; fid++)
        if (!(used & (1u << fid)))
            break;
    if (fid > MAX_FINGERS) {
        pthread_mutex_unlock(&dev->lock);
        send_error(dev, FINGERPRINT_ERROR_NO_SPACE);
        return 0;
    }
    dev->meta.secure_user_id = hat->user_id;
    dev->enroll_fid = fid;
    dev->enroll_timeout_sec = timeout_sec;
    request_state_locked(dev, STATE_ENROLL);
    pthread_mutex_unlock(&dev->lock);
    return 0;
}

static uint64_t fpc_get_authenticator_id(struct fingerprint_device* device) {
    fpc_dev_t* dev = (fpc_dev_t*)device;
    uint64_t id;
    pthread_mutex_lock(&dev->lock);
    id = dev->meta.enrolled ? dev->meta.authenticator_id : 0;
    pthread_mutex_unlock(&dev->lock);
    return id;
}

static int fpc_cancel(struct fingerprint_device* device) {
    fpc_dev_t* dev = (fpc_dev_t*)device;
    bool idle;

    pthread_mutex_lock(&dev->lock);
    idle = dev->state == STATE_IDLE;
    if (!idle)
        request_state_locked(dev, STATE_IDLE);
    pthread_mutex_unlock(&dev->lock);
    /* Otherwise the worker reports it once the capture has been aborted. */
    if (idle)
        send_error(dev, FINGERPRINT_ERROR_CANCELED);
    return 0;
}

static int fpc_enumerate(struct fingerprint_device* device) {
    fpc_dev_t* dev = (fpc_dev_t*)device;
    uint32_t enrolled;
    int remaining;

    pthread_mutex_lock(&dev->engine_lock);
    sync_templates(dev);
    pthread_mutex_unlock(&dev->engine_lock);

    pthread_mutex_lock(&dev->lock);
    enrolled = dev->meta.enrolled;
    pthread_mutex_unlock(&dev->lock);

    remaining = count_bits(enrolled);
    if (remaining == 0) {
        send_enumerated(dev, 0, 0);
        return 0;
    }
    for (uint32_t fid = 1; fid <= MAX_FINGERS; fid++)
        if (enrolled & (1u << fid))
            send_enumerated(dev, fid, (uint32_t)--remaining);
    return 0;
}

static int fpc_remove(struct fingerprint_device* device, uint32_t gid, uint32_t fid) {
    fpc_dev_t* dev = (fpc_dev_t*)device;
    char de[PATH_MAX], ce[PATH_MAX], tpl[PATH_MAX];
    uint32_t removing, left;
    meta_t m;
    int ret;

    if (fid > MAX_FINGERS) {
        /* not ours: nothing to remove */
        pthread_mutex_lock(&dev->lock);
        left = (uint32_t)count_bits(dev->meta.enrolled);
        pthread_mutex_unlock(&dev->lock);
        send_removed(dev, fid, left);
        return 0;
    }

    pthread_mutex_lock(&dev->engine_lock);
    pthread_mutex_lock(&dev->lock);
    strlcpy(de, dev->de_dir, sizeof(de));
    strlcpy(ce, dev->ce_dir, sizeof(ce));
    strlcpy(tpl, dev->template_path, sizeof(tpl));
    m = dev->meta;
    pthread_mutex_unlock(&dev->lock);

    removing = fid == 0 ? m.enrolled : (m.enrolled & (1u << fid));
    m.enrolled &= ~removing;
    m.authenticator_id = rand64();
    if (ce_ready(ce)) {
        for (uint32_t f = 1; f <= MAX_FINGERS; f++)
            if ((removing | m.pending_delete) & (1u << f))
                engine_delete(tpl, f);
        m.pending_delete = 0;
        engine_drop_if_empty(tpl);
    } else {
        /* applied by sync_templates() after the next unlock; the metadata already
         * keeps the finger from matching */
        m.pending_delete |= removing;
    }
    ret = meta_store(de, &m);
    if (ret == 0) {
        pthread_mutex_lock(&dev->lock);
        dev->meta = m;
        pthread_mutex_unlock(&dev->lock);
    }
    pthread_mutex_unlock(&dev->engine_lock);

    if (ret != 0) {
        ALOGE("remove: cannot store metadata: %d", ret);
        send_error(dev, FINGERPRINT_ERROR_UNABLE_TO_REMOVE);
        return 0;
    }

    left = (uint32_t)count_bits(m.enrolled);
    if (fid != 0) {
        send_removed(dev, fid, left);
    } else if (removing == 0) {
        send_removed(dev, 0, 0);
    } else {
        int n = count_bits(removing);
        for (uint32_t f = 1; f <= MAX_FINGERS; f++)
            if (removing & (1u << f))
                send_removed(dev, f, (uint32_t)--n);
    }
    return 0;
}

static int fpc_set_active_group(struct fingerprint_device* device, uint32_t gid,
                                const char* store_path) {
    fpc_dev_t* dev = (fpc_dev_t*)device;
    char de[PATH_MAX], ce[PATH_MAX];
    int user = -1, ret;
    meta_t m;

    if (store_path == NULL || sscanf(store_path, DE_FMT, &user) != 1 || user < 0)
        return -EINVAL;
    snprintf(de, sizeof(de), DE_FMT, user);
    if (strcmp(de, store_path) != 0)
        return -EINVAL;
    snprintf(ce, sizeof(ce), CE_FMT, user);

    ret = meta_load(de, &m);
    if (ret != 0) {
        ALOGE("set_active_group: metadata of user %d: %d", user, ret);
        return ret;
    }

    pthread_mutex_lock(&dev->engine_lock);
    pthread_mutex_lock(&dev->lock);
    dev->user_id = user;
    dev->gid = gid;
    strlcpy(dev->de_dir, de, sizeof(dev->de_dir));
    strlcpy(dev->ce_dir, ce, sizeof(dev->ce_dir));
    snprintf(dev->template_path, sizeof(dev->template_path), "%s/%s", ce, TEMPLATE_NAME);
    dev->meta = m;
    pthread_mutex_unlock(&dev->lock);
    sync_templates(dev);
    pthread_mutex_unlock(&dev->engine_lock);

    ALOGI("active user %d: %d fingers, credential storage %s", user, count_bits(m.enrolled),
          ce_ready(ce) ? "unlocked" : "locked");
    return 0;
}

static int fpc_authenticate(struct fingerprint_device* device, uint64_t operation_id,
                            uint32_t gid) {
    fpc_dev_t* dev = (fpc_dev_t*)device;

    pthread_mutex_lock(&dev->lock);
    if (dev->user_id < 0 || gid != dev->gid) {
        pthread_mutex_unlock(&dev->lock);
        return -EINVAL;
    }
    dev->op_id = operation_id;
    request_state_locked(dev, STATE_SCAN);
    pthread_mutex_unlock(&dev->lock);
    return 0;
}

static int fpc_set_notify(struct fingerprint_device* device, fingerprint_notify_t notify) {
    fpc_dev_t* dev = (fpc_dev_t*)device;
    if (notify == NULL)
        return -EINVAL;
    pthread_mutex_lock(&dev->lock);
    device->notify = notify;
    pthread_mutex_unlock(&dev->lock);
    return 0;
}

/******************************************************************************/

static void free_dev(fpc_dev_t* dev) {
    if (dev->wake_fd >= 0)
        close(dev->wake_fd);
    pthread_cond_destroy(&dev->cond);
    pthread_mutex_destroy(&dev->engine_lock);
    pthread_mutex_destroy(&dev->lock);
    if (dev->frames) {
        secure_wipe(dev->frames, (size_t)FPC1080_MAX_FRAMES * FPC1080_FRAME_SIZE);
        free(dev->frames);
    }
    free(dev);
}

static int fpc_close(hw_device_t* device) {
    fpc_dev_t* dev = (fpc_dev_t*)device;
    if (dev == NULL)
        return -EINVAL;
    pthread_mutex_lock(&dev->lock);
    request_state_locked(dev, STATE_EXIT);
    pthread_mutex_unlock(&dev->lock);
    pthread_join(dev->worker, NULL);
    free_dev(dev);
    return 0;
}

static int fpc_open(const hw_module_t* module, const char* id, hw_device_t** device) {
    fpc_dev_t* dev;
    int fd;

    if (device == NULL)
        return -EINVAL;

    /* The sensor must be there: no device is offered without one. */
    fd = open(FPC1080_DEVICE, O_RDWR | O_CLOEXEC);
    if (fd < 0 && errno != EBUSY) {
        ALOGE("no sensor: %s: %s", FPC1080_DEVICE, strerror(errno));
        return -ENODEV;
    }
    if (fd >= 0)
        close(fd);

    /* The matcher creates its template files with mode 0666: keep them owner-only. */
    umask(077);

    dev = (fpc_dev_t*)calloc(1, sizeof(*dev));
    if (dev == NULL)
        return -ENOMEM;
    pthread_mutex_init(&dev->lock, NULL);
    pthread_mutex_init(&dev->engine_lock, NULL);
    pthread_cond_init(&dev->cond, NULL);
    dev->user_id = -1;
    dev->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    dev->frames = (uint8_t*)malloc((size_t)FPC1080_MAX_FRAMES * FPC1080_FRAME_SIZE);
    if (dev->wake_fd < 0 || dev->frames == NULL) {
        free_dev(dev);
        return -ENOMEM;
    }
    dev->security_level = CS_GetDefaultSecurityLevel();
    ALOGI("matcher security level %d", dev->security_level);

    dev->device.common.tag = HARDWARE_DEVICE_TAG;
    dev->device.common.version = FINGERPRINT_MODULE_API_VERSION_2_1;
    dev->device.common.module = (struct hw_module_t*)module;
    dev->device.common.close = fpc_close;
    dev->device.pre_enroll = fpc_pre_enroll;
    dev->device.enroll = fpc_enroll;
    dev->device.post_enroll = fpc_post_enroll;
    dev->device.get_authenticator_id = fpc_get_authenticator_id;
    dev->device.set_active_group = fpc_set_active_group;
    dev->device.authenticate = fpc_authenticate;
    dev->device.cancel = fpc_cancel;
    dev->device.enumerate = fpc_enumerate;
    dev->device.remove = fpc_remove;
    dev->device.set_notify = fpc_set_notify;
    dev->state = STATE_IDLE;

    if (pthread_create(&dev->worker, NULL, worker_main, dev) != 0) {
        free_dev(dev);
        return -ENOMEM;
    }
    *device = &dev->device.common;
    return 0;
}

static struct hw_module_methods_t fpc_module_methods = {
    .open = fpc_open,
};

fingerprint_module_t HAL_MODULE_INFO_SYM = {
    .common =
        {
            .tag = HARDWARE_MODULE_TAG,
            .module_api_version = FINGERPRINT_MODULE_API_VERSION_2_1,
            .hal_api_version = HARDWARE_HAL_API_VERSION,
            .id = FINGERPRINT_HARDWARE_MODULE_ID,
            .name = "FPC1080 swipe fingerprint HAL (ef60)",
            .author = "LineageOS ef60 port",
            .methods = &fpc_module_methods,
        },
};
