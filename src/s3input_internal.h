#ifndef S3INPUT_INTERNAL_H_
#define S3INPUT_INTERNAL_H_

#include "s3input.h"

#include <pthread.h>
#include <stdarg.h>

#define S3INPUT_DEFAULT_QUEUE_SIZE 1024
#define S3INPUT_MAX_QUEUE_SIZE     65536
#define S3INPUT_MIN_QUEUE_SIZE     64
#define S3INPUT_DEVICE_ID_BASE 0x53000000u

typedef struct s3input_device_ops {
    int (*set_rumble)(s3input_device_t *device, uint16_t low, uint16_t high,
                      uint32_t duration_ms);
    void (*destroy)(s3input_device_t *device);
} s3input_device_ops_t;

struct s3input_device {
    s3input_context_t *context;
    uint64_t id;
    s3input_device_info_t info;
    s3input_capabilities_t caps;
    s3input_absinfo_t absinfo[S3INPUT_ABS_MAX + 1];
    uint32_t abs_seen[(S3INPUT_ABS_MAX + 32) / 32];
    uint32_t keystate[S3INPUT_KEY_BITS];
    const s3input_device_ops_t *ops;
    void *backend_data;
    struct s3input_device *next;
    int removed;
};

struct s3input_context {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    s3input_event_t *queue;
    unsigned queue_size;
    unsigned head;
    unsigned tail;
    unsigned count;
    uint64_t dropped;
    uint32_t backend_status;
    s3input_device_t *devices;
    s3input_device_t *removed_devices;
    uint64_t next_id;
    int syn_dropped_pending;
    s3input_log_fn log;
    void *log_userdata;
    uint32_t flags;
    int running;
};

void s3input_log(s3input_context_t *context, s3input_log_level_t level,
                 const char *fmt, ...);

s3input_device_t *s3input_device_create(s3input_context_t *context,
                                        uint64_t id,
                                        const s3input_device_info_t *info,
                                        const s3input_capabilities_t *caps,
                                        const s3input_device_ops_t *ops,
                                        void *backend_data);
void s3input_device_announce(s3input_device_t *device);
void s3input_device_destroy(s3input_device_t *device);
void s3input_device_set_abs_info(s3input_device_t *device, uint32_t code,
                                 const s3input_absinfo_t *info);

int s3input_post_event(s3input_context_t *context,
                       const s3input_event_t *event);
int s3input_post_abs(s3input_device_t *device, uint32_t code, int32_t value);
int s3input_post_key(s3input_device_t *device, uint32_t code, uint8_t value);
int s3input_post_rel(s3input_device_t *device, uint32_t code, int32_t value);
int s3input_post_syn(s3input_device_t *device, uint32_t code);

int s3input_hid_init(s3input_context_t *context);
void s3input_hid_quit(s3input_context_t *context);
int s3input_gip_init(s3input_context_t *context);
void s3input_gip_quit(s3input_context_t *context);
int s3input_touch_init(s3input_context_t *context);
void s3input_touch_quit(s3input_context_t *context);

#endif
