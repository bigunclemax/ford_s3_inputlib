/*
 * HMI touch backend for s3input.
 *
 * Screen on this unit reports no input devices, so the touch panel is not
 * connected to Screen and SCREEN_EVENT_MTOUCH_* never arrives.  The touch
 * service (SS_TSI) publishes 40-byte packets to the /HMI_SERVICE POSIX
 * message queue instead; this backend reads that queue and posts
 * S3INPUT_EVENT_TOUCH_* events with absolute panel coordinates.
 *
 * /HMI_SERVICE is a work queue, not a broadcast channel: every message is
 * delivered to exactly one reader, so this competes with the HMI.  The
 * reader is enabled by default because it is the only touch source
 * available; set S3INPUT_HMI_TOUCH=0 to disable it.
 *
 * Packet layout (40 bytes, little endian), confirmed by cap_move_finger.log:
 *   0   u32  command type (0)
 *   4   u16  x
 *   6   u16  y
 *   8   u32  zero padding
 *   12  u32  status: 4 = press, 8 = move, 2 = release
 *   16  u32  extension 1
 *   20  u32  extension 2
 *   24  u32  extension 3
 *   28  u32  zero
 *   32  u32  finger id
 *   36  u16  x (duplicate)
 *   38  u16  y (duplicate)
 */

#include "s3input_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define QNX_HMI_QUEUE       "/HMI_SERVICE"
#define QNX_HMI_PACKET_SIZE 40

#define TOUCH_MAX_SLOTS 10

typedef struct {
    int active;
    int finger;
    int32_t x;
    int32_t y;
    int32_t tracking_id;
} touch_slot_t;

static s3input_context_t *g_context;
static s3input_device_t *g_touch_device;
static touch_slot_t g_slots[TOUCH_MAX_SLOTS];
static int32_t g_next_tracking_id = 1;

static mqd_t g_hmi_queue = (mqd_t)-1;
static pthread_t g_hmi_thread;
static volatile int g_hmi_run;
static int g_hmi_active;

static uint16_t qnx_le16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t qnx_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int find_slot_by_finger(int finger)
{
    int i;

    for (i = 0; i < TOUCH_MAX_SLOTS; ++i)
        if (g_slots[i].active && g_slots[i].finger == finger)
            return i;
    return -1;
}

static int alloc_slot(void)
{
    int i;

    for (i = 0; i < TOUCH_MAX_SLOTS; ++i)
        if (!g_slots[i].active)
            return i;
    return -1;
}

static int any_active_slot(void)
{
    int i;

    for (i = 0; i < TOUCH_MAX_SLOTS; ++i)
        if (g_slots[i].active)
            return 1;
    return 0;
}

static void post_touch(int finger, int x, int y, int action)
{
    int slot;

    if (!g_touch_device)
        return;

    slot = find_slot_by_finger(finger);

    if (action == 2) {
        if (slot < 0)
            return;
        s3input_post_abs(g_touch_device, S3INPUT_ABS_MT_SLOT, slot);
        s3input_post_abs(g_touch_device, S3INPUT_ABS_MT_TRACKING_ID, -1);
        g_slots[slot].active = 0;
        g_slots[slot].finger = -1;
        if (!any_active_slot())
            s3input_post_key(g_touch_device, S3INPUT_BTN_TOUCH, 0);
        s3input_post_syn(g_touch_device, S3INPUT_SYN_REPORT);
        return;
    }

    if (slot < 0) {
        slot = alloc_slot();
        if (slot < 0) {
            s3input_log(g_context, S3INPUT_LOG_WARN,
                        "TOUCH: no free MT slot for finger %d", finger);
            return;
        }
        g_slots[slot].active = 1;
        g_slots[slot].finger = finger;
        g_slots[slot].tracking_id = g_next_tracking_id++;
        if (g_next_tracking_id <= 0)
            g_next_tracking_id = 1;
        s3input_post_abs(g_touch_device, S3INPUT_ABS_MT_SLOT, slot);
        s3input_post_abs(g_touch_device, S3INPUT_ABS_MT_TRACKING_ID,
                         g_slots[slot].tracking_id);
        s3input_post_key(g_touch_device, S3INPUT_BTN_TOUCH, 1);
    } else {
        s3input_post_abs(g_touch_device, S3INPUT_ABS_MT_SLOT, slot);
    }

    g_slots[slot].x = x;
    g_slots[slot].y = y;
    s3input_post_abs(g_touch_device, S3INPUT_ABS_MT_POSITION_X, x);
    s3input_post_abs(g_touch_device, S3INPUT_ABS_MT_POSITION_Y, y);
    s3input_post_abs(g_touch_device, S3INPUT_ABS_MT_PRESSURE, 255);
    s3input_post_syn(g_touch_device, S3INPUT_SYN_REPORT);
}

static void *hmi_touch_thread(void *arg)
{
    unsigned char buf[4096];
    unsigned int prio;

    (void)arg;

    while (g_hmi_run) {
        struct timespec ts;
        ssize_t len;

        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000 * 1000; /* 100 ms */
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }

        len = mq_timedreceive(g_hmi_queue, (char *)buf, sizeof(buf), &prio,
                              &ts);
        if (len < 0) {
            if (errno == ETIMEDOUT || errno == EINTR) {
                continue;
            }
            s3input_log(g_context, S3INPUT_LOG_DEBUG,
                        "TOUCH: mq_timedreceive failed (errno %d)", errno);
            break;
        }

        if (len < QNX_HMI_PACKET_SIZE) {
            continue;
        }

        {
            uint32_t status = qnx_le32(buf + 12);
            int finger = (int)qnx_le32(buf + 32);
            int x = qnx_le16(buf + 4);
            int y = qnx_le16(buf + 6);
            int action;

            switch (status) {
            case 4:
                action = 0;
                break;
            case 8:
                action = 1;
                break;
            case 2:
                action = 2;
                break;
            default:
                continue;
            }

            s3input_log(g_context, S3INPUT_LOG_DEBUG,
                        "TOUCH: status=%u finger=%d x=%d y=%d",
                        status, finger, x, y);
            post_touch(finger, x, y, action);
        }
    }

    return NULL;
}

static int touch_disabled(void)
{
    const char *hint = getenv("S3INPUT_HMI_TOUCH");

    if (hint && (hint[0] == '0' ||
                 strcasecmp(hint, "false") == 0)) {
        s3input_log(g_context, S3INPUT_LOG_INFO,
                    "TOUCH: disabled by S3INPUT_HMI_TOUCH=%s", hint);
        return 1;
    }

    return 0;
}

static void start_reader(void)
{
    const char *prio = getenv("S3INPUT_HMI_TOUCH_PRIO");
    pthread_attr_t attr;
    int attr_ok = 0;

    if (touch_disabled()) {
        return;
    }

    g_hmi_queue = mq_open(QNX_HMI_QUEUE, O_RDONLY);
    if (g_hmi_queue == (mqd_t)-1) {
        s3input_log(g_context, S3INPUT_LOG_WARN,
                    "TOUCH: cannot open %s (errno %d)",
                    QNX_HMI_QUEUE, errno);
        return;
    }

    if (pthread_attr_init(&attr) == 0) {
        attr_ok = 1;
    }

    /* A reader with a higher priority wins the race for each message when
     * several processes are blocked on the same queue. */
    if (attr_ok && prio && *prio) {
        struct sched_param sp;
        int value = atoi(prio);

        if (value > 0) {
            memset(&sp, 0, sizeof(sp));
            sp.sched_priority = value;
            pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
            pthread_attr_setschedparam(&attr, &sp);
            pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
        }
    }

    g_hmi_run = 1;
    if (pthread_create(&g_hmi_thread, attr_ok ? &attr : NULL,
                       hmi_touch_thread, NULL) != 0) {
        /* An explicit priority may be refused (EPERM); a plain thread is
         * still better than no touch input at all. */
        if (attr_ok && prio && *prio) {
            s3input_log(g_context, S3INPUT_LOG_WARN,
                        "TOUCH: cannot apply priority %s, retrying with default",
                        prio);
            if (pthread_create(&g_hmi_thread, NULL, hmi_touch_thread,
                               NULL) == 0) {
                if (attr_ok) {
                    pthread_attr_destroy(&attr);
                }
                g_hmi_active = 1;
                s3input_log(g_context, S3INPUT_LOG_INFO,
                            "TOUCH: reading %s (this competes with the HMI process!)",
                            QNX_HMI_QUEUE);
                return;
            }
        }

        g_hmi_run = 0;
        if (attr_ok) {
            pthread_attr_destroy(&attr);
        }
        mq_close(g_hmi_queue);
        g_hmi_queue = (mqd_t)-1;
        s3input_log(g_context, S3INPUT_LOG_WARN,
                    "TOUCH: cannot create thread");
        return;
    }

    if (attr_ok) {
        pthread_attr_destroy(&attr);
    }

    g_hmi_active = 1;
    s3input_log(g_context, S3INPUT_LOG_INFO,
                "TOUCH: reading %s (this competes with the HMI process!)",
                QNX_HMI_QUEUE);
}

int s3input_touch_init(s3input_context_t *context)
{
    s3input_device_info_t info;
    s3input_capabilities_t caps;
    s3input_absinfo_t ai;
    int i;

    g_context = context;
    memset(g_slots, 0, sizeof(g_slots));
    for (i = 0; i < TOUCH_MAX_SLOTS; ++i)
        g_slots[i].finger = -1;

    memset(&info, 0, sizeof(info));
    info.device_type = S3INPUT_DEVICE_TOUCH;
    info.transport = S3INPUT_TRANSPORT_HMI_TOUCH;
    snprintf(info.name, sizeof(info.name), "%s", "QNX touchscreen");
    snprintf(info.phys, sizeof(info.phys), "%s", "hmi-touch");
    snprintf(info.uniq, sizeof(info.uniq), "%s", "touch0");

    memset(&caps, 0, sizeof(caps));
    caps.evbits = (1u << S3INPUT_EV_ABS) | (1u << S3INPUT_EV_KEY);
    caps.absbits[S3INPUT_ABS_MT_SLOT / 32] |= 1u << (S3INPUT_ABS_MT_SLOT % 32);
    caps.absbits[S3INPUT_ABS_MT_TRACKING_ID / 32] |= 1u << (S3INPUT_ABS_MT_TRACKING_ID % 32);
    caps.absbits[S3INPUT_ABS_MT_POSITION_X / 32] |= 1u << (S3INPUT_ABS_MT_POSITION_X % 32);
    caps.absbits[S3INPUT_ABS_MT_POSITION_Y / 32] |= 1u << (S3INPUT_ABS_MT_POSITION_Y % 32);
    caps.absbits[S3INPUT_ABS_MT_PRESSURE / 32] |= 1u << (S3INPUT_ABS_MT_PRESSURE % 32);
    caps.keybits[S3INPUT_BTN_TOUCH / 32] |= 1u << (S3INPUT_BTN_TOUCH % 32);

    g_touch_device = s3input_device_create(context, 0, &info, &caps, NULL,
                                           NULL);
    if (!g_touch_device)
        return -1;

    memset(&ai, 0, sizeof(ai));
    ai.minimum = 0;
    ai.maximum = TOUCH_MAX_SLOTS - 1;
    s3input_device_set_abs_info(g_touch_device, S3INPUT_ABS_MT_SLOT, &ai);
    ai.minimum = -1;
    ai.maximum = 65535;
    s3input_device_set_abs_info(g_touch_device, S3INPUT_ABS_MT_TRACKING_ID, &ai);
    ai.minimum = 0;
    ai.maximum = 65535;
    s3input_device_set_abs_info(g_touch_device, S3INPUT_ABS_MT_POSITION_X, &ai);
    s3input_device_set_abs_info(g_touch_device, S3INPUT_ABS_MT_POSITION_Y, &ai);
    ai.maximum = 255;
    s3input_device_set_abs_info(g_touch_device, S3INPUT_ABS_MT_PRESSURE, &ai);

    s3input_device_announce(g_touch_device);
    start_reader();
    return 0;
}

void s3input_touch_quit(s3input_context_t *context)
{
    (void)context;

    if (g_hmi_active) {
        g_hmi_run = 0;
        pthread_join(g_hmi_thread, NULL);
        mq_close(g_hmi_queue);
        g_hmi_queue = (mqd_t)-1;
        g_hmi_active = 0;
    }

    if (g_touch_device) {
        s3input_device_destroy(g_touch_device);
        g_touch_device = NULL;
    }

    g_context = NULL;
}
