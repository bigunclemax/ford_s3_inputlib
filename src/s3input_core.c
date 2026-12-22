/*
 * s3input core: context, event queue, device registry and properties.
 *
 * Backends translate their transport reports into Linux-evdev-like events
 * and post them here.  No transport or consumer code lives in this file.
 */

#include "s3input_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint32_t s3input_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u +
                      (uint64_t)ts.tv_nsec / 1000000u);
}

static void s3input_vlog(s3input_context_t *context,
                         s3input_log_level_t level, const char *fmt,
                         va_list ap)
{
    static const char *names[] = { "ERROR", "WARN", "INFO", "DEBUG" };
    char message[512];

    if (!context)
        return;

    vsnprintf(message, sizeof(message), fmt, ap);
    if (context->log) {
        context->log(context->log_userdata, level, message);
    } else {
        fprintf(stderr, "S3INPUT: %s: %s\n",
                (level >= S3INPUT_LOG_ERROR && level <= S3INPUT_LOG_DEBUG) ?
                names[level] : "?",
                message);
    }
}

void s3input_log(s3input_context_t *context, s3input_log_level_t level,
                 const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    s3input_vlog(context, level, fmt, ap);
    va_end(ap);
}

static s3input_device_t *find_device_locked(s3input_context_t *context,
                                            s3input_device_t *device)
{
    s3input_device_t *item;

    for (item = context->devices; item; item = item->next) {
        if (item == device)
            return item;
    }
    for (item = context->removed_devices; item; item = item->next) {
        if (item == device)
            return item;
    }
    return NULL;
}

s3input_device_t *s3input_device_create(s3input_context_t *context,
                                        uint64_t id,
                                        const s3input_device_info_t *info,
                                        const s3input_capabilities_t *caps,
                                        const s3input_device_ops_t *ops,
                                        void *backend_data)
{
    s3input_device_t *device;

    if (!context || !info)
        return NULL;

    device = (s3input_device_t *)calloc(1, sizeof(*device));
    if (!device)
        return NULL;

    device->context = context;
    device->info = *info;
    if (caps)
        device->caps = *caps;
    device->ops = ops;
    device->backend_data = backend_data;

    pthread_mutex_lock(&context->lock);

    if (id != 0) {
        s3input_device_t *item;

        for (item = context->devices; item; item = item->next) {
            if (item->id == id) {
                id = 0;
                break;
            }
        }
    }
    if (id == 0) {
        id = context->next_id++;
    } else if (id >= context->next_id) {
        context->next_id = id + 1;
    }

    device->id = id;
    device->next = context->devices;
    context->devices = device;

    pthread_mutex_unlock(&context->lock);

    return device;
}

void s3input_device_announce(s3input_device_t *device)
{
    s3input_context_t *context;
    s3input_event_t event;

    if (!device || !device->context)
        return;
    context = device->context;

    memset(&event, 0, sizeof(event));
    event.type = S3INPUT_EVENT_DEVICE_ADDED;
    event.timestamp_ms = s3input_now_ms();
    event.device = device;
    s3input_post_event(context, &event);

    s3input_log(context, S3INPUT_LOG_INFO, "device added: %s (id %llu)",
                device->info.name[0] ? device->info.name : "(unnamed)",
                (unsigned long long)device->id);
}

void s3input_device_destroy(s3input_device_t *device)
{
    s3input_context_t *context;
    s3input_device_t **link;
    s3input_event_t event;
    int found = 0;

    if (!device)
        return;

    context = device->context;
    if (!context) {
        free(device);
        return;
    }

    pthread_mutex_lock(&context->lock);
    if (device->removed) {
        pthread_mutex_unlock(&context->lock);
        return;
    }

    device->removed = 1;
    for (link = &context->devices; *link; link = &(*link)->next) {
        if (*link == device) {
            *link = device->next;
            found = 1;
            break;
        }
    }
    device->next = context->removed_devices;
    context->removed_devices = device;
    pthread_mutex_unlock(&context->lock);

    if (found) {
        memset(&event, 0, sizeof(event));
        event.type = S3INPUT_EVENT_DEVICE_REMOVED;
        event.timestamp_ms = s3input_now_ms();
        event.device = device;
        s3input_post_event(context, &event);

        s3input_log(context, S3INPUT_LOG_INFO, "device removed: %s (id %llu)",
                    device->info.name[0] ? device->info.name : "(unnamed)",
                    (unsigned long long)device->id);
    }

    if (device->ops && device->ops->destroy)
        device->ops->destroy(device);
}

void s3input_device_set_abs_info(s3input_device_t *device, uint32_t code,
                                 const s3input_absinfo_t *info)
{
    if (!device || !info || code > S3INPUT_ABS_MAX)
        return;
    device->absinfo[code] = *info;
}

static int post_event_locked(s3input_context_t *context,
                             const s3input_event_t *event)
{
    int dropped = 0;

    if (context->count == context->queue_size) {
        context->head = (context->head + 1) % context->queue_size;
        --context->count;
        ++context->dropped;
        context->syn_dropped_pending = 1;
        dropped = 1;
    }

    context->queue[context->tail] = *event;
    context->tail = (context->tail + 1) % context->queue_size;
    ++context->count;
    pthread_cond_signal(&context->cond);

    return dropped;
}

int s3input_post_event(s3input_context_t *context,
                       const s3input_event_t *event)
{
    int dropped;

    if (!context || !event) {
        errno = EINVAL;
        return -1;
    }

    pthread_mutex_lock(&context->lock);
    if (!context->running) {
        pthread_mutex_unlock(&context->lock);
        errno = ECANCELED;
        return -1;
    }
    if (event->device && event->device->removed &&
        event->type != S3INPUT_EVENT_DEVICE_REMOVED) {
        pthread_mutex_unlock(&context->lock);
        errno = ENODEV;
        return -1;
    }
    dropped = post_event_locked(context, event);
    pthread_mutex_unlock(&context->lock);

    if (dropped) {
        s3input_log(context, S3INPUT_LOG_WARN,
                    "event queue overflow; dropped oldest event");
    }
    return 0;
}

static int post_simple(s3input_device_t *device, uint32_t type, uint32_t code,
                       int32_t value)
{
    s3input_event_t event;

    if (!device || !device->context) {
        errno = ENODEV;
        return -1;
    }

    memset(&event, 0, sizeof(event));
    event.type = type;
    event.code = code;
    event.value = value;
    event.timestamp_ms = s3input_now_ms();
    event.device = device;
    return s3input_post_event(device->context, &event);
}

int s3input_post_abs(s3input_device_t *device, uint32_t code, int32_t value)
{
    if (device && device->context && code <= S3INPUT_ABS_MAX) {
        s3input_context_t *context = device->context;

        pthread_mutex_lock(&context->lock);
        device->absinfo[code].value = value;
        device->abs_seen[code / 32] |= 1u << (code % 32);
        pthread_mutex_unlock(&context->lock);
    }
    return post_simple(device, S3INPUT_EV_ABS, code, value);
}

int s3input_post_key(s3input_device_t *device, uint32_t code, uint8_t value)
{
    if (device && code <= S3INPUT_KEY_MAX) {
        if (value)
            device->keystate[code / 32] |= 1u << (code % 32);
        else
            device->keystate[code / 32] &= ~(1u << (code % 32));
    }
    return post_simple(device, S3INPUT_EV_KEY, code, value ? 1 : 0);
}

int s3input_post_rel(s3input_device_t *device, uint32_t code, int32_t value)
{
    return post_simple(device, S3INPUT_EV_REL, code, value);
}

int s3input_post_syn(s3input_device_t *device, uint32_t code)
{
    return post_simple(device, S3INPUT_EV_SYN, code, 0);
}

int s3input_create_context(s3input_context_t **out,
                           const s3input_config_t *config)
{
    s3input_context_t *context;
    uint32_t flags = 0;
    uint32_t queue_size = 0;
    s3input_log_fn log = NULL;
    void *log_userdata = NULL;
    size_t config_size;

    if (!out) {
        errno = EINVAL;
        return -1;
    }
    *out = NULL;

    if (config) {
        config_size = config->size ? config->size : sizeof(*config);
        if (config_size >= offsetof(s3input_config_t, flags) +
                           sizeof(config->flags))
            flags = config->flags;
        if (config_size >= offsetof(s3input_config_t, queue_size) +
                           sizeof(config->queue_size))
            queue_size = config->queue_size;
        if (config_size >= offsetof(s3input_config_t, log) +
                           sizeof(config->log))
            log = config->log;
        if (config_size >= offsetof(s3input_config_t, log_userdata) +
                           sizeof(config->log_userdata))
            log_userdata = config->log_userdata;
    }

    if (flags == 0)
        flags = S3INPUT_CONTEXT_ALL;
    if (queue_size == 0)
        queue_size = S3INPUT_DEFAULT_QUEUE_SIZE;
    if (queue_size < S3INPUT_MIN_QUEUE_SIZE)
        queue_size = S3INPUT_MIN_QUEUE_SIZE;
    else if (queue_size > S3INPUT_MAX_QUEUE_SIZE)
        queue_size = S3INPUT_MAX_QUEUE_SIZE;

    context = (s3input_context_t *)calloc(1, sizeof(*context));
    if (!context) {
        errno = ENOMEM;
        return -1;
    }

    {
        int rc = pthread_mutex_init(&context->lock, NULL);
        if (rc != 0) {
            free(context);
            errno = rc;
            return -1;
        }
        rc = pthread_cond_init(&context->cond, NULL);
        if (rc != 0) {
            pthread_mutex_destroy(&context->lock);
            free(context);
            errno = rc;
            return -1;
        }
    }

    context->queue = (s3input_event_t *)calloc(queue_size,
                                               sizeof(*context->queue));
    if (!context->queue) {
        pthread_cond_destroy(&context->cond);
        pthread_mutex_destroy(&context->lock);
        free(context);
        errno = ENOMEM;
        return -1;
    }

    context->queue_size = queue_size;
    context->flags = flags;
    context->log = log;
    context->log_userdata = log_userdata;
    context->next_id = S3INPUT_DEVICE_ID_BASE;
    context->running = 1;

    if ((flags & (S3INPUT_CONTEXT_GAMEPADS | S3INPUT_CONTEXT_KEYBOARD |
                  S3INPUT_CONTEXT_MOUSE)) != 0) {
        if (s3input_hid_init(context) != 0) {
            s3input_log(context, S3INPUT_LOG_ERROR, "HID backend unavailable");
        } else {
            context->backend_status |= S3INPUT_BACKEND_HID;
        }
    }
    if ((flags & S3INPUT_CONTEXT_GAMEPADS) != 0) {
        if (s3input_gip_init(context) != 0) {
            s3input_log(context, S3INPUT_LOG_ERROR, "GIP backend unavailable");
        } else {
            context->backend_status |= S3INPUT_BACKEND_GIP;
        }
    }
    if ((flags & S3INPUT_CONTEXT_TOUCH) != 0) {
        if (s3input_touch_init(context) != 0) {
            s3input_log(context, S3INPUT_LOG_ERROR, "touch backend unavailable");
        } else {
            context->backend_status |= S3INPUT_BACKEND_TOUCH;
        }
    }

    *out = context;
    return 0;
}

void s3input_destroy_context(s3input_context_t *context)
{
    s3input_device_t *device;
    s3input_device_t *devices;
    s3input_device_t *removed;
    s3input_device_t *next;

    if (!context)
        return;

    pthread_mutex_lock(&context->lock);
    context->running = 0;
    pthread_cond_broadcast(&context->cond);
    pthread_mutex_unlock(&context->lock);

    if ((context->flags & S3INPUT_CONTEXT_TOUCH) != 0)
        s3input_touch_quit(context);
    if ((context->flags & S3INPUT_CONTEXT_GAMEPADS) != 0)
        s3input_gip_quit(context);
    if ((context->flags & (S3INPUT_CONTEXT_GAMEPADS |
                           S3INPUT_CONTEXT_KEYBOARD |
                           S3INPUT_CONTEXT_MOUSE)) != 0)
        s3input_hid_quit(context);

    pthread_mutex_lock(&context->lock);
    devices = context->devices;
    context->devices = NULL;
    removed = context->removed_devices;
    context->removed_devices = NULL;
    pthread_mutex_unlock(&context->lock);

    for (device = devices; device; device = next) {
        next = device->next;
        if (device->ops && device->ops->destroy)
            device->ops->destroy(device);
        free(device);
    }
    for (device = removed; device; device = next) {
        next = device->next;
        free(device);
    }

    free(context->queue);
    context->queue = NULL;
    context->queue_size = 0;

    pthread_cond_destroy(&context->cond);
    pthread_mutex_destroy(&context->lock);
    free(context);
}

int s3input_get_event(s3input_context_t *context, s3input_event_t *event,
                      int timeout_ms)
{
    struct timespec ts;
    int rc = 0;

    if (!context || !event) {
        errno = EINVAL;
        return -1;
    }

    pthread_mutex_lock(&context->lock);

    while (context->count == 0) {
        if (!context->running) {
            pthread_mutex_unlock(&context->lock);
            errno = ECANCELED;
            return -1;
        }

        if (timeout_ms < 0) {
            rc = pthread_cond_wait(&context->cond, &context->lock);
        } else if (timeout_ms == 0) {
            memset(event, 0, sizeof(*event));
            event->type = S3INPUT_EV_SYN;
            event->code = S3INPUT_SYN_REPORT;
            pthread_mutex_unlock(&context->lock);
            return 0;
        } else {
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
            ts.tv_sec += timeout_ms / 1000;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            rc = pthread_cond_timedwait(&context->cond, &context->lock, &ts);
            if (rc == ETIMEDOUT) {
                memset(event, 0, sizeof(*event));
                event->type = S3INPUT_EV_SYN;
                event->code = S3INPUT_SYN_REPORT;
                pthread_mutex_unlock(&context->lock);
                return 0;
            }
        }
        if (rc != 0 && rc != EINTR) {
            pthread_mutex_unlock(&context->lock);
            errno = rc;
            return -1;
        }
    }

    if (context->syn_dropped_pending) {
        s3input_device_t *dev = context->queue[context->head].device;

        context->syn_dropped_pending = 0;
        memset(event, 0, sizeof(*event));
        event->type = S3INPUT_EV_SYN;
        event->code = S3INPUT_SYN_DROPPED;
        event->timestamp_ms = s3input_now_ms();
        event->device = dev;
        pthread_mutex_unlock(&context->lock);
        return 1;
    }

    *event = context->queue[context->head];
    context->head = (context->head + 1) % context->queue_size;
    --context->count;
    pthread_mutex_unlock(&context->lock);
    return 1;
}

int s3input_get_device_count(s3input_context_t *context, int *count)
{
    s3input_device_t *device;
    int n = 0;

    if (!context || !count) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&context->lock);
    for (device = context->devices; device; device = device->next)
        n++;
    pthread_mutex_unlock(&context->lock);
    *count = n;
    return 0;
}

int s3input_get_device(s3input_context_t *context, int index,
                       s3input_device_t **device)
{
    s3input_device_t *item;
    int i = 0;

    if (!context || !device || index < 0) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&context->lock);
    for (item = context->devices; item; item = item->next) {
        if (i++ == index) {
            *device = item;
            pthread_mutex_unlock(&context->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&context->lock);
    errno = ENOENT;
    return -1;
}

int s3input_get_device_info(s3input_context_t *context,
                            s3input_device_t *device,
                            s3input_device_info_t *info)
{
    (void)context;
    if (!device || !info) {
        errno = EINVAL;
        return -1;
    }
    *info = device->info;
    return 0;
}

uint64_t s3input_device_get_id(const s3input_device_t *device)
{
    return device ? device->id : 0;
}

int s3input_get_capabilities(s3input_context_t *context,
                             s3input_device_t *device,
                             s3input_capabilities_t *caps)
{
    (void)context;
    if (!device || !caps) {
        errno = EINVAL;
        return -1;
    }
    *caps = device->caps;
    return 0;
}

int s3input_get_abs_info(s3input_context_t *context,
                         s3input_device_t *device,
                         uint32_t abs_code,
                         s3input_absinfo_t *info)
{
    if (!device || !info || abs_code > S3INPUT_ABS_MAX) {
        errno = EINVAL;
        return -1;
    }
    if (!context)
        context = device->context;
    if (!s3input_cap_has_abs(&device->caps, abs_code)) {
        errno = ENOENT;
        return -1;
    }
    if (context)
        pthread_mutex_lock(&context->lock);
    *info = device->absinfo[abs_code];
    if (context)
        pthread_mutex_unlock(&context->lock);
    return 0;
}

int s3input_get_abs_state(s3input_context_t *context,
                          s3input_device_t *device,
                          uint32_t abs_code,
                          int32_t *value)
{
    int seen;

    if (!device || !value || abs_code > S3INPUT_ABS_MAX) {
        errno = EINVAL;
        return -1;
    }
    if (!context)
        context = device->context;
    if (!s3input_cap_has_abs(&device->caps, abs_code)) {
        errno = ENOENT;
        return -1;
    }
    if (context)
        pthread_mutex_lock(&context->lock);
    seen = (device->abs_seen[abs_code / 32] >> (abs_code % 32)) & 1u;
    if (seen)
        *value = device->absinfo[abs_code].value;
    if (context)
        pthread_mutex_unlock(&context->lock);
    if (!seen) {
        errno = ENODATA;
        return -1;
    }
    return 0;
}

int s3input_get_key_state(s3input_context_t *context,
                          s3input_device_t *device,
                          uint32_t key_code,
                          uint8_t *pressed)
{
    (void)context;
    if (!device || !pressed || key_code > S3INPUT_KEY_MAX) {
        errno = EINVAL;
        return -1;
    }
    if (!s3input_cap_has_key(&device->caps, key_code)) {
        errno = ENOENT;
        return -1;
    }
    *pressed = (uint8_t)((device->keystate[key_code / 32] >>
                          (key_code % 32)) & 1u);
    return 0;
}

const char *s3input_get_version_string(void)
{
    return S3INPUT_VERSION_STRING;
}

uint32_t s3input_get_backend_status(s3input_context_t *context)
{
    return context ? context->backend_status : 0;
}

uint64_t s3input_get_dropped_events(s3input_context_t *context)
{
    uint64_t dropped;

    if (!context)
        return 0;
    pthread_mutex_lock(&context->lock);
    dropped = context->dropped;
    pthread_mutex_unlock(&context->lock);
    return dropped;
}

int s3input_set_rumble(s3input_context_t *context,
                       s3input_device_t *device,
                       uint16_t low, uint16_t high,
                       uint32_t duration_ms)
{
    s3input_device_t *item;

    (void)context;
    if (!device || !device->context) {
        errno = ENODEV;
        return -1;
    }
    if (!(device->caps.ffbits & S3INPUT_FF_RUMBLE) ||
        !device->ops || !device->ops->set_rumble) {
        errno = ENOTSUP;
        return -1;
    }

    pthread_mutex_lock(&device->context->lock);
    item = find_device_locked(device->context, device);
    if (!item || item->removed) {
        pthread_mutex_unlock(&device->context->lock);
        errno = ENODEV;
        return -1;
    }
    pthread_mutex_unlock(&device->context->lock);

    return device->ops->set_rumble(device, low, high, duration_ms);
}

int s3input_stop_rumble(s3input_context_t *context,
                        s3input_device_t *device)
{
    return s3input_set_rumble(context, device, 0, 0, 0);
}
