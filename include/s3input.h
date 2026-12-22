/*
 * s3input - low-level input abstraction for QNX / SYNC 3.
 *
 * The library follows the Linux hid-input/evdev model: backends translate
 * their transport-specific reports into semantic input events (EV_ABS,
 * EV_KEY, EV_REL, EV_SYN) with Linux input-event-codes values.  Consumers
 * apply their own device mapping tables on top.
 */
#ifndef S3INPUT_H_
#define S3INPUT_H_

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "s3input_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define S3INPUT_API __attribute__((visibility("default")))
#else
#define S3INPUT_API
#endif

#define S3INPUT_VERSION_MAJOR 1
#define S3INPUT_VERSION_MINOR 0
#define S3INPUT_VERSION_PATCH 0
#define S3INPUT_VERSION_STRING "1.0.0"

#define S3INPUT_KEY_MAX 0x2ff
#define S3INPUT_ABS_MAX 0x3f
#define S3INPUT_REL_MAX 0x0f

#define S3INPUT_EVENT_DEVICE_ADDED   0x1000
#define S3INPUT_EVENT_DEVICE_REMOVED 0x1001

/* ffbits capability bits. */
#define S3INPUT_FF_RUMBLE (1u << 0)

typedef struct s3input_context s3input_context_t;
typedef struct s3input_device s3input_device_t;

typedef uint32_t s3input_event_type_t;

typedef enum {
    S3INPUT_DEVICE_UNKNOWN = 0,
    S3INPUT_DEVICE_GAMEPAD,
    S3INPUT_DEVICE_TOUCH,
    S3INPUT_DEVICE_KEYBOARD,
    S3INPUT_DEVICE_MOUSE
} s3input_device_type_t;

typedef enum {
    S3INPUT_TRANSPORT_UNKNOWN = 0,
    S3INPUT_TRANSPORT_HID,       /* my-hid / libhiddi */
    S3INPUT_TRANSPORT_GIP,       /* libusbdi, Xbox 360/GIP */
    S3INPUT_TRANSPORT_HMI_TOUCH  /* /HMI_SERVICE */
} s3input_transport_t;

/* Context flags: which backends the caller wants. */
#define S3INPUT_CONTEXT_GAMEPADS (1u << 0)
#define S3INPUT_CONTEXT_TOUCH    (1u << 1)
#define S3INPUT_CONTEXT_KEYBOARD (1u << 2)
#define S3INPUT_CONTEXT_MOUSE    (1u << 3)

#define S3INPUT_CONTEXT_ALL \
    (S3INPUT_CONTEXT_GAMEPADS | S3INPUT_CONTEXT_TOUCH | \
     S3INPUT_CONTEXT_KEYBOARD | S3INPUT_CONTEXT_MOUSE)

#define S3INPUT_BACKEND_HID   (1u << 0)
#define S3INPUT_BACKEND_GIP   (1u << 1)
#define S3INPUT_BACKEND_TOUCH (1u << 2)

#define S3INPUT_KEY_BITS ((S3INPUT_KEY_MAX + 32) / 32)
#define S3INPUT_ABS_BITS ((S3INPUT_ABS_MAX + 32) / 32)
#define S3INPUT_REL_BITS ((S3INPUT_REL_MAX + 32) / 32)

typedef struct {
    uint32_t evbits;      /* bit (1u << EV_*) */
    uint32_t keybits[S3INPUT_KEY_BITS];
    uint32_t absbits[S3INPUT_ABS_BITS];
    uint32_t relbits[S3INPUT_REL_BITS];
    uint32_t ffbits;      /* S3INPUT_FF_* */
} s3input_capabilities_t;

#define S3INPUT_HAS_BIT(bits, code) \
    (((bits)[(code) / 32] >> ((code) % 32)) & 1u)

static inline int s3input_cap_has_ev(const s3input_capabilities_t *caps,
                                     uint32_t ev)
{
    return caps && ((caps->evbits >> ev) & 1u);
}

static inline int s3input_cap_has_key(const s3input_capabilities_t *caps,
                                      uint32_t code)
{
    return caps && code <= S3INPUT_KEY_MAX &&
           S3INPUT_HAS_BIT(caps->keybits, code);
}

static inline int s3input_cap_has_abs(const s3input_capabilities_t *caps,
                                      uint32_t code)
{
    return caps && code <= S3INPUT_ABS_MAX &&
           S3INPUT_HAS_BIT(caps->absbits, code);
}

static inline int s3input_cap_has_rel(const s3input_capabilities_t *caps,
                                      uint32_t code)
{
    return caps && code <= S3INPUT_REL_MAX &&
           S3INPUT_HAS_BIT(caps->relbits, code);
}

typedef struct {
    int32_t value;
    int32_t minimum;
    int32_t maximum;
    int32_t fuzz;
    int32_t flat;
    int32_t resolution;
} s3input_absinfo_t;

typedef struct {
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t version;
    s3input_device_type_t device_type;
    s3input_transport_t transport;
    char name[64];
    char phys[32];
    char uniq[32];
} s3input_device_info_t;

typedef struct {
    uint32_t type;       /* S3INPUT_EV_* or S3INPUT_EVENT_DEVICE_* */
    uint32_t code;       /* ABS_*, BTN_*, KEY_*, REL_*, SYN_* */
    int32_t value;
    uint32_t timestamp_ms;
    s3input_device_t *device;
} s3input_event_t;

/* Rumble (FF_RUMBLE), Linux evdev-like:
 * low/high are 0..65535 (strong/weak motor). duration_ms == 0 means until
 * stopped or changed; otherwise the effect should stop after duration_ms. */
typedef enum {
    S3INPUT_LOG_ERROR = 0,
    S3INPUT_LOG_WARN,
    S3INPUT_LOG_INFO,
    S3INPUT_LOG_DEBUG
} s3input_log_level_t;

typedef void (*s3input_log_fn)(void *userdata, s3input_log_level_t level,
                               const char *message);

typedef struct {
    uint32_t size;        /* sizeof(s3input_config_t) */
    uint32_t flags;       /* S3INPUT_CONTEXT_* */
    uint32_t queue_size;  /* 0 = library default */
    s3input_log_fn log;
    void *log_userdata;
} s3input_config_t;

#define S3INPUT_CONFIG_INIT { sizeof(s3input_config_t), 0, 0, NULL, NULL }

S3INPUT_API int s3input_create_context(s3input_context_t **out,
                                       const s3input_config_t *config);
S3INPUT_API void s3input_destroy_context(s3input_context_t *context);

/* Returns 1 when an event is available, 0 on timeout, -1 on error. */
S3INPUT_API int s3input_get_event(s3input_context_t *context,
                                  s3input_event_t *event,
                                  int timeout_ms);

S3INPUT_API int s3input_get_device_count(s3input_context_t *context,
                                         int *count);
S3INPUT_API int s3input_get_device(s3input_context_t *context, int index,
                                   s3input_device_t **device);
S3INPUT_API int s3input_get_device_info(s3input_context_t *context,
                                        s3input_device_t *device,
                                        s3input_device_info_t *info);
S3INPUT_API uint64_t s3input_device_get_id(const s3input_device_t *device);

S3INPUT_API int s3input_get_capabilities(s3input_context_t *context,
                                         s3input_device_t *device,
                                         s3input_capabilities_t *caps);
S3INPUT_API int s3input_get_abs_info(s3input_context_t *context,
                                     s3input_device_t *device,
                                     uint32_t abs_code,
                                     s3input_absinfo_t *info);
S3INPUT_API int s3input_get_abs_state(s3input_context_t *context,
                                      s3input_device_t *device,
                                      uint32_t abs_code,
                                      int32_t *value);
S3INPUT_API int s3input_get_key_state(s3input_context_t *context,
                                      s3input_device_t *device,
                                      uint32_t key_code,
                                      uint8_t *pressed);

S3INPUT_API const char *s3input_get_version_string(void);
S3INPUT_API uint32_t s3input_get_backend_status(s3input_context_t *context);
S3INPUT_API uint64_t s3input_get_dropped_events(s3input_context_t *context);

S3INPUT_API int s3input_set_rumble(s3input_context_t *context,
                                   s3input_device_t *device,
                                   uint16_t low, uint16_t high,
                                   uint32_t duration_ms);
S3INPUT_API int s3input_stop_rumble(s3input_context_t *context,
                                    s3input_device_t *device);

#ifdef __cplusplus
}
#endif
#endif
