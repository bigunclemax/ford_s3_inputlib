/*
 * GIP (Xbox One / Series X|S) and XInput USB driver for s3input.
 *
 * GIP controllers expose a vendor-specific interface (0xff/0x47/0xd0) with
 * interrupt endpoints and speak Microsoft's GIP protocol.  XInput
 * controllers use the 0xff/0x5d/0x01 interface and a separate report
 * layout.  This is a compact libusbdi client: it claims interface 0,
 * acknowledges packets that ask for it, and turns 0x20 input reports into
 * semantic input events.
 *
 * The setup sequence is the one used by the standalone xboxusb driver that
 * was tested on this hardware:
 *
 *   - SET_CONFIGURATION(1), SET_INTERFACE(0,0) and SET_INTERFACE(1,0)
 *     (the second interface is audio; leaving it enabled stops some pads
 *     from streaming input).  These control requests must run from a
 *     separate thread: from the USB insertion callback they return EINTR
 *     on this stack.
 *   - GIP power / optional Bluetooth-state reset / LED / auth packets,
 *     re-sent every two seconds until the first input report arrives.
 *
 * Input report layout used here:
 *   byte 0      0x20
 *   bytes 4..5  button bits
 *   bytes 6..7  left trigger  (0..1023)
 *   bytes 8..9  right trigger (0..1023)
 *   bytes 10..11 left X   (signed 16-bit)
 *   bytes 12..13 left Y   (signed 16-bit, inverted)
 *   bytes 14..15 right X  (signed 16-bit)
 *   bytes 16..17 right Y  (signed 16-bit, inverted)
 * A 0x07 packet carries the guide button in bits 0/1 of byte 4.
 */

#include "s3input_internal.h"

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/usbdi.h>
#include <sys/usb100.h>

/*
 * Device numbers for USB Xbox controllers are synthetic: the QNX HID server
 * uses its own small numbers, so tag ours with a private range.  The low 16
 * bits carry the USB path and device number, unique per attached device.
 */
#define S3INPUT_USB_DEVNO_BASE 0x47490000u /* "GI" */
#define S3INPUT_USB_DEVNO(path, devno) \
    (S3INPUT_USB_DEVNO_BASE | (((uint32_t)(path) & 0xffu) << 8) | \
     ((uint32_t)(devno) & 0xffu))

#define XBOX_VID             0x045e
#define GIP_DATA_INTERFACE   0
#define GIP_PACKET_SIZE      64

/* Interface triples used by the Xbox controller protocols. */
#define USB_CLASS_VENDOR_SPEC 0xff
#define XINPUT_IFACE_SUBCLASS 0x5d
#define XINPUT_IFACE_PROTOCOL 0x01
#define GIP_IFACE_SUBCLASS    0x47
#define GIP_IFACE_PROTOCOL    0xd0

#define GIP_CMD_ACK          0x01
#define GIP_CMD_ANNOUNCE     0x02
#define GIP_CMD_IDENTIFY     0x04
#define GIP_CMD_POWER        0x05
#define GIP_CMD_AUTHENTICATE 0x06
#define GIP_CMD_VIRTUAL_KEY  0x07
#define GIP_CMD_RUMBLE       0x09
#define GIP_CMD_LED          0x0a
#define GIP_CMD_INPUT        0x20

#define GIP_OPT_ACK          0x10
#define GIP_OPT_INTERNAL     0x20

#define GIP_INIT_INTERVAL_MS 2000
#define GIP_INPUT_TIMEOUT_MS 3000

typedef struct gip_device {
    struct gip_device *next;
    struct usbd_device *device;
    struct usbd_pipe *pipe_in;
    struct usbd_pipe *pipe_out;
    struct usbd_urb *urb_in;
    uint8_t *buffer_in;
    uint32_t devno;      /* synthetic device id, see S3INPUT_USB_DEVNO() */
    uint8_t usb_path;
    uint8_t usb_devno;
    uint16_t generation;
    uint16_t product;
    s3input_device_t *s3input;
    uint16_t last_buttons;
    int32_t last_axes[6];
    int have_last;
    int last_guide;
    int8_t last_hat_x;
    int8_t last_hat_y;
    int is_xinput;
    uint16_t last_xinput_buttons;
    uint8_t rumble_left;
    uint8_t rumble_right;
    uint8_t rumble_lt;
    uint8_t rumble_rt;
    int xinput_reports;
    int unknown_reports;
    int attached;
    int closing;
    int have_input;
    int setup_done;
    uint64_t last_init_ms;
    uint64_t last_rx_ms;
    uint8_t seq;
} gip_device_t;

static struct usbd_connection *g_connection;
static s3input_context_t *g_input_context;
static gip_device_t *g_devices;       /* attached, guarded by g_lock */
static gip_device_t *g_dead_devices;  /* detached, waiting for close */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static sem_t g_out_sem;
static int g_sem_ready;
static pthread_t g_thread;
static int g_thread_started;
static int g_running;
static int g_closing;
static int g_reconnect;
static int g_reset_done;

static uint32_t gip_devno_for(const usbd_device_instance_t *instance)
{
    return S3INPUT_USB_DEVNO(instance->path, instance->devno);
}

static gip_device_t *find_device(uint32_t devno)
{
    gip_device_t *device;

    for (device = g_devices; device; device = device->next) {
        if (device->devno == devno) {
            return device;
        }
    }
    return NULL;
}

static void link_device(gip_device_t *device)
{
    device->next = g_devices;
    g_devices = device;
}

static void unlink_device(gip_device_t *device)
{
    gip_device_t **link = &g_devices;

    while (*link) {
        if (*link == device) {
            *link = device->next;
            return;
        }
        link = &(*link)->next;
    }
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static int16_t read_le16s(const uint8_t *p)
{
    return (int16_t)read_le16(p);
}

static int16_t invert_axis(int16_t value)
{
    int32_t inverted = -(int32_t)value;

    if (inverted > 32767) {
        inverted = 32767;
    } else if (inverted < -32768) {
        inverted = -32768;
    }
    return (int16_t)inverted;
}

/* Input button bit indices used by the protocol parsers below. */
static const uint16_t gip_button_codes[10] = {
    S3INPUT_BTN_SOUTH,  /* A */
    S3INPUT_BTN_EAST,   /* B */
    S3INPUT_BTN_NORTH,  /* X */
    S3INPUT_BTN_WEST,   /* Y */
    S3INPUT_BTN_TL,     /* LB */
    S3INPUT_BTN_TR,     /* RB */
    S3INPUT_BTN_THUMBL, /* LS */
    S3INPUT_BTN_THUMBR, /* RS */
    S3INPUT_BTN_START,  /* Menu */
    S3INPUT_BTN_SELECT  /* View */
};

static void gip_emit_state(gip_device_t *device, uint16_t buttons,
                           uint16_t left_trigger, uint16_t right_trigger,
                           int16_t left_x, int16_t left_y,
                           int16_t right_x, int16_t right_y, int guide)
{
    int32_t axes[6] = {
        left_x, left_y, left_trigger, right_x, right_y, right_trigger
    };
    int8_t hat_x, hat_y;
    uint16_t btnmask, changed;
    int changed_any = 0;
    int i;

    if (!device->s3input)
        return;

    guide = guide ? 1 : 0;
    if (device->last_guide != guide) {
        s3input_post_key(device->s3input, S3INPUT_BTN_MODE,
                         (uint8_t)guide);
        device->last_guide = guide;
        changed_any = 1;
    }

    /* Bits 0..9 are face/shoulder/stick/menu buttons; bits 11..14 are
     * the D-pad and become ABS_HAT0X/ABS_HAT0Y. */
    btnmask = (uint16_t)(buttons & 0x03ffu);
    changed = (uint16_t)(btnmask ^ device->last_buttons);
    for (i = 0; i < 10; ++i) {
        if (changed & (1u << i)) {
            int state = (btnmask >> i) & 1u;
            s3input_post_key(device->s3input, gip_button_codes[i],
                             (uint8_t)state);
            changed_any = 1;
        }
    }
    device->last_buttons = btnmask;

    hat_x = (int8_t)(((buttons & (1u << 14)) ? 1 : 0) -
                     ((buttons & (1u << 13)) ? 1 : 0));
    hat_y = (int8_t)(((buttons & (1u << 12)) ? 1 : 0) -
                     ((buttons & (1u << 11)) ? 1 : 0));
    if (!device->have_last || device->last_hat_x != hat_x) {
        s3input_post_abs(device->s3input, S3INPUT_ABS_HAT0X, hat_x);
        device->last_hat_x = hat_x;
        changed_any = 1;
    }
    if (!device->have_last || device->last_hat_y != hat_y) {
        s3input_post_abs(device->s3input, S3INPUT_ABS_HAT0Y, hat_y);
        device->last_hat_y = hat_y;
        changed_any = 1;
    }

    for (i = 0; i < 6; ++i) {
        if (!device->have_last || device->last_axes[i] != axes[i]) {
            s3input_post_abs(device->s3input, (uint32_t)i, axes[i]);
            device->last_axes[i] = axes[i];
            changed_any = 1;
        }
    }
    device->have_last = 1;
    if (changed_any)
        s3input_post_syn(device->s3input, S3INPUT_SYN_REPORT);
}

static uint64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint8_t next_seq(gip_device_t *device)
{
    return device->seq++;
}

/* Payload length is a 7-bit varint starting at byte 3. */
static int gip_payload_len(const uint8_t *data, unsigned length)
{
    int i, shift = 0, value = 0;

    if (length < 4) {
        return 0;
    }
    for (i = 3; i < (int)length && i < 7; ++i) {
        value |= (int)(data[i] & 0x7f) << shift;
        if (!(data[i] & 0x80)) {
            break;
        }
        shift += 7;
    }
    return value;
}

/* One synchronous control transfer.  Used for the configuration/interface
 * requests, which usbd_select_config()/usbd_select_interface() do not
 * handle on this stack. */
static int control_request(struct usbd_device *device, uint8_t request_type,
                           uint8_t request, uint16_t value, uint16_t index,
                           int timeout_ms)
{
    struct usbd_desc_node *node = NULL;
    usbd_endpoint_descriptor_t *endpoint;
    usbd_descriptors_t descriptor;
    struct usbd_pipe *pipe = NULL;
    struct usbd_urb *urb;
    uint32_t status = 0, length = 0;
    int rc;

    endpoint = usbd_endpoint_descriptor(device, 1, 0, 0, 0x00, &node);
    if (!endpoint) {
        return -1;
    }
    memset(&descriptor, 0, sizeof(descriptor));
    descriptor.endpoint = *endpoint;

    rc = usbd_open_pipe(device, &descriptor, &pipe);
    if (rc != EOK) {
        return rc;
    }

    urb = usbd_alloc_urb(NULL);
    if (!urb) {
        usbd_close_pipe(pipe);
        return -1;
    }

    usbd_setup_vendor(urb, URB_DIR_OUT, request, request_type, value, index,
                      NULL, 0);
    rc = usbd_io(urb, pipe, NULL, NULL, (uint32_t)timeout_ms);
    usbd_urb_status(urb, &status, &length);
    usbd_free_urb(urb);
    usbd_close_pipe(pipe);

    if (rc != EOK) {
        return rc;
    }
    if ((status & USBD_URB_STATUS_MASK) != USBD_STATUS_CMP) {
        return -1;
    }
    return 0;
}

struct out_request {
    struct usbd_urb *urb;
    uint8_t data[GIP_PACKET_SIZE];
};

static void async_out_complete(struct usbd_urb *urb, struct usbd_pipe *pipe,
                               void *handle)
{
    struct out_request *request = (struct out_request *)handle;

    (void)urb;
    (void)pipe;
    usbd_free_urb(request->urb);
    free(request);
}

/* Fire-and-forget OUT, safe to call from the input callback. */
static int send_packet_async(gip_device_t *device, const uint8_t *packet,
                             unsigned length)
{
    struct out_request *request;

    if (!device->pipe_out || length == 0 || length > GIP_PACKET_SIZE) {
        return EINVAL;
    }

    request = (struct out_request *)malloc(sizeof(*request));
    if (!request) {
        return ENOMEM;
    }
    memset(request, 0, sizeof(*request));
    memcpy(request->data, packet, length);

    request->urb = usbd_alloc_urb(NULL);
    if (!request->urb) {
        free(request);
        return ENOMEM;
    }

    usbd_setup_interrupt(request->urb, URB_DIR_OUT, request->data, length);
    if (usbd_io(request->urb, device->pipe_out, async_out_complete, request,
                1000) != EOK) {
        usbd_free_urb(request->urb);
        free(request);
        return EIO;
    }
    return EOK;
}

static void sync_out_complete(struct usbd_urb *urb, struct usbd_pipe *pipe,
                              void *handle)
{
    (void)urb;
    (void)pipe;
    (void)handle;
    sem_post(&g_out_sem);
}

/*
 * Synchronous OUT for the init sequence.  This runs on the GIP thread, not
 * in the USB callback.  Freeing the URB right after usbd_io() (without a
 * completion callback) loses the transfer on this stack, so the power/LED/
 * auth packets never reached the controller.
 */
static int send_packet(gip_device_t *device, const uint8_t *packet,
                       unsigned length)
{
    struct usbd_urb *urb;
    struct timespec ts;
    int rc;

    if (!device->pipe_out || length == 0 || length > GIP_PACKET_SIZE) {
        return EINVAL;
    }

    urb = usbd_alloc_urb(NULL);
    if (!urb) {
        return ENOMEM;
    }

    while (sem_trywait(&g_out_sem) == 0) {
        /* drain stale completions */
    }

    usbd_setup_interrupt(urb, URB_DIR_OUT, (void *)packet, length);
    rc = usbd_io(urb, device->pipe_out, sync_out_complete, NULL, 1000);
    if (rc == EOK) {
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 2;
        if (sem_timedwait(&g_out_sem, &ts) != 0) {
            s3input_log(g_input_context, S3INPUT_LOG_ERROR, "GIP: OUT transfer timeout");
            rc = ETIMEDOUT;
        }
    }
    usbd_free_urb(urb);
    return rc;
}

static void send_ack(gip_device_t *device, const uint8_t *data,
                      unsigned length)
{
    uint8_t ack[13];
    int payload_length = gip_payload_len(data, length);

    memset(ack, 0, sizeof(ack));
    ack[0] = GIP_CMD_ACK;
    ack[1] = GIP_OPT_INTERNAL;
    ack[2] = data[2];                 /* sequence of the packet being acked */
    ack[3] = 9;
    ack[5] = data[0];                 /* command being acked */
    ack[6] = GIP_OPT_INTERNAL;
    ack[7] = (uint8_t)(payload_length & 0xff);
    ack[8] = (uint8_t)((payload_length >> 8) & 0xff);

    send_packet_async(device, ack, sizeof(ack));
}

static int gip_send_rumble(gip_device_t *device);

static void send_identify(gip_device_t *device)
{
    uint8_t identify[4];

    identify[0] = GIP_CMD_IDENTIFY;
    identify[1] = GIP_OPT_INTERNAL;
    identify[2] = next_seq(device);
    identify[3] = 0x00;
    send_packet_async(device, identify, sizeof(identify));
}

static void send_init(gip_device_t *device)
{
    uint8_t packet[GIP_PACKET_SIZE];
    static const uint8_t power_on[] = {
        GIP_CMD_POWER, GIP_OPT_INTERNAL, 0, 1, 0x00
    };
    static const uint8_t led_on[] = {
        GIP_CMD_LED, GIP_OPT_INTERNAL, 0, 3, 0x00, 0x01, 0x14
    };
    static const uint8_t auth_done[] = {
        GIP_CMD_AUTHENTICATE, GIP_OPT_INTERNAL, 0, 2, 0x01, 0x00
    };
    static const uint8_t bt_reset[] = {
        GIP_CMD_POWER, GIP_OPT_INTERNAL, 0, 0x0f, 0x06
    };

    memset(packet, 0, sizeof(packet));
    memcpy(packet, power_on, sizeof(power_on));
    packet[2] = next_seq(device);
    send_packet(device, packet, sizeof(power_on));

    /* Pads that kept a Bluetooth pairing state need this extra power
     * packet over USB before they start streaming. */
    if (device->product == 0x02ea || device->product == 0x0b00) {
        usleep(20000);
        memset(packet, 0, sizeof(packet));
        memcpy(packet, bt_reset, sizeof(bt_reset));
        packet[2] = next_seq(device);
        send_packet(device, packet, sizeof(bt_reset));
    }

    memset(packet, 0, sizeof(packet));
    memcpy(packet, led_on, sizeof(led_on));
    packet[2] = next_seq(device);
    send_packet(device, packet, sizeof(led_on));

    memset(packet, 0, sizeof(packet));
    memcpy(packet, auth_done, sizeof(auth_done));
    packet[2] = next_seq(device);
    send_packet(device, packet, sizeof(auth_done));

    /* Make sure a pad that was left rumbling by a previous process starts
     * from a known state. */
    gip_send_rumble(device);
}

#define GIP_MOTOR_R  0x01
#define GIP_MOTOR_L  0x02
#define GIP_MOTOR_RT 0x04
#define GIP_MOTOR_LT 0x08

static int gip_send_rumble(gip_device_t *device)
{
    uint8_t packet[13];
    uint8_t motors = 0;

    if (!device->pipe_out) {
        return -1;
    }

    /* Always select every motor, including when the magnitudes are zero:
     * a stop command with the motor bits cleared can leave the pad running
     * the previous effect. */
    motors = GIP_MOTOR_R | GIP_MOTOR_L | GIP_MOTOR_RT | GIP_MOTOR_LT;

    memset(packet, 0, sizeof(packet));
    packet[0] = GIP_CMD_RUMBLE;
    packet[1] = 0x00;
    packet[2] = next_seq(device);
    packet[3] = 9;
    packet[4] = 0x00;
    packet[5] = motors;
    packet[6] = device->rumble_lt;
    packet[7] = device->rumble_rt;
    packet[8] = device->rumble_left;
    packet[9] = device->rumble_right;
    packet[10] = 0xff;  /* on period */
    packet[11] = 0x00;  /* off period */
    packet[12] = 0xff;  /* repeat count */

    s3input_log(g_input_context, S3INPUT_LOG_DEBUG,
                "GIP: rumble main=%u/%u trig=%u/%u motors=0x%02x",
                device->rumble_left, device->rumble_right,
                device->rumble_lt, device->rumble_rt, motors);

    return send_packet_async(device, packet, sizeof(packet));
}

static int gip_set_rumble(s3input_device_t *s3input, uint16_t low,
                          uint16_t high, uint32_t duration_ms)
{
    gip_device_t *device = (gip_device_t *)s3input->backend_data;

    (void)duration_ms;

    if (!device) {
        return -1;
    }

    if (device->is_xinput) {
        uint8_t packet[8];

        memset(packet, 0, sizeof(packet));
        packet[0] = 0x00;
        packet[1] = 0x08;
        packet[2] = 0x00;
        packet[3] = (uint8_t)(low / 256);
        packet[4] = (uint8_t)(high / 256);
        return send_packet_async(device, packet, sizeof(packet));
    }

    device->rumble_left = (uint8_t)(low / 512);
    device->rumble_right = (uint8_t)(high / 512);
    return gip_send_rumble(device);
}

static const s3input_device_ops_t gip_device_ops = {
    gip_set_rumble,
    NULL
};

static void process_packet(gip_device_t *device, const uint8_t *data,
                            unsigned length)
{
    if (length < 4) {
        return;
    }

    /*
     * XInput report:
     *   byte 0      0x00
     *   byte 1      0x14 (20)
     *   bytes 2..3  buttons
     *   byte 4      left trigger  (0..255)
     *   byte 5      right trigger (0..255)
     *   bytes 6..7  left X   (signed 16-bit)
     *   bytes 8..9  left Y   (signed 16-bit)
     *   bytes 10..11 right X (signed 16-bit)
     *   bytes 12..13 right Y (signed 16-bit)
     */
    if (device->is_xinput) {
        if (length < 14) {
            if (device->unknown_reports < 5) {
                device->unknown_reports++;
                s3input_log(g_input_context, S3INPUT_LOG_INFO,
                            "GIP: XInput short report len=%u data=%02x %02x %02x %02x",
                            length, data[0], data[1], data[2], data[3]);
            }
            return;
        }

        {
            uint16_t xbuttons = read_le16(data + 2);
            uint16_t buttons = 0;
            uint16_t left_trigger;
            uint16_t right_trigger;

            device->have_input = 1;
            device->last_rx_ms = now_ms();

            if (xbuttons & 0x0001) buttons |= 1u << 11; /* D-pad up */
            if (xbuttons & 0x0002) buttons |= 1u << 12; /* D-pad down */
            if (xbuttons & 0x0004) buttons |= 1u << 13; /* D-pad left */
            if (xbuttons & 0x0008) buttons |= 1u << 14; /* D-pad right */
            if (xbuttons & 0x0010) buttons |= 1u << 8;  /* Start */
            if (xbuttons & 0x0020) buttons |= 1u << 9;  /* Back */
            if (xbuttons & 0x0040) buttons |= 1u << 6;  /* Left stick */
            if (xbuttons & 0x0080) buttons |= 1u << 7;  /* Right stick */
            if (xbuttons & 0x0100) buttons |= 1u << 4;  /* LB */
            if (xbuttons & 0x0200) buttons |= 1u << 5;  /* RB */
            if (xbuttons & 0x1000) buttons |= 1u << 0;  /* A */
            if (xbuttons & 0x2000) buttons |= 1u << 1;  /* B */
            if (xbuttons & 0x4000) buttons |= 1u << 2;  /* X */
            if (xbuttons & 0x8000) buttons |= 1u << 3;  /* Y */

            left_trigger = (uint16_t)(((uint32_t)data[4] * 1023u) / 255u);
            right_trigger = (uint16_t)(((uint32_t)data[5] * 1023u) / 255u);

            gip_emit_state(device, buttons, left_trigger, right_trigger,
                           read_le16s(data + 6),
                           invert_axis(read_le16s(data + 8)),
                           read_le16s(data + 10),
                           invert_axis(read_le16s(data + 12)),
                           (xbuttons & 0x0400) != 0);

            if (device->xinput_reports < 5 ||
                xbuttons != device->last_xinput_buttons) {
                s3input_log(g_input_context, S3INPUT_LOG_INFO,
                            "GIP: XInput buttons=0x%04x sd=0x%04x "
                            "LT=%u RT=%u LX=%d LY=%d RX=%d RY=%d",
                            xbuttons, buttons, data[4], data[5],
                            read_le16s(data + 6), read_le16s(data + 8),
                            read_le16s(data + 10), read_le16s(data + 12));
                device->last_xinput_buttons = xbuttons;
            }
            if (device->xinput_reports < 5) {
                s3input_log(g_input_context, S3INPUT_LOG_INFO,
                            "GIP: XInput raw len=%u %02x %02x %02x %02x "
                            "%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                            length, data[0], data[1], data[2], data[3],
                            data[4], data[5], data[6], data[7], data[8],
                            data[9], data[10], data[11], data[12], data[13]);
                device->xinput_reports++;
            }
        }
        return;
    }

    if (data[1] & GIP_OPT_ACK) {
        send_ack(device, data, length);
    }

    if (data[0] == GIP_CMD_INPUT && length >= 18) {
        uint16_t gip_buttons = read_le16(data + 4);
        uint16_t buttons = 0;

        device->have_input = 1;
        device->last_rx_ms = now_ms();

        if (gip_buttons & (1u << 4))  buttons |= 1u << 0;   /* A */
        if (gip_buttons & (1u << 5))  buttons |= 1u << 1;   /* B */
        if (gip_buttons & (1u << 6))  buttons |= 1u << 2;   /* X */
        if (gip_buttons & (1u << 7))  buttons |= 1u << 3;   /* Y */
        if (gip_buttons & (1u << 12)) buttons |= 1u << 4;   /* LB */
        if (gip_buttons & (1u << 13)) buttons |= 1u << 5;   /* RB */
        if (gip_buttons & (1u << 14)) buttons |= 1u << 6;   /* LS */
        if (gip_buttons & (1u << 15)) buttons |= 1u << 7;   /* RS */
        if (gip_buttons & (1u << 2))  buttons |= 1u << 8;   /* Menu */
        if (gip_buttons & (1u << 3))  buttons |= 1u << 9;   /* View */
        if (gip_buttons & (1u << 8))  buttons |= 1u << 11;  /* D-pad up */
        if (gip_buttons & (1u << 9))  buttons |= 1u << 12;  /* D-pad down */
        if (gip_buttons & (1u << 10)) buttons |= 1u << 13;  /* D-pad left */
        if (gip_buttons & (1u << 11)) buttons |= 1u << 14;  /* D-pad right */

        gip_emit_state(device, buttons, read_le16(data + 6), read_le16(data + 8),
                       read_le16s(data + 10), invert_axis(read_le16s(data + 12)),
                       read_le16s(data + 14), invert_axis(read_le16s(data + 16)),
                       device->last_guide);
    } else if (data[0] == GIP_CMD_VIRTUAL_KEY &&
               !(data[1] & 0x80) && length >= 6) {
        int guide = device->last_guide;
        unsigned off;

        /* Payload is a list of two-byte records: key state, key id.
         * 0x5b is the Xbox/guide virtual key.  Packets with option bit
         * 0x80 are controller ACK echoes for a previous virtual-key
         * packet (same sequence, payload starting with 0x80); treating
         * them as a release made every guide press a ~16 ms pulse. */
        for (off = 4; off + 1 < length; off += 2) {
            uint8_t state = data[off];
            uint8_t key = data[off + 1];

            if (key == 0x5b)
                guide = (state & 0x03) != 0;
        }
        guide = guide ? 1 : 0;
        if (device->s3input && device->last_guide != guide) {
            s3input_post_key(device->s3input, S3INPUT_BTN_MODE,
                             guide ? 1 : 0);
            device->last_guide = guide;
            s3input_post_syn(device->s3input, S3INPUT_SYN_REPORT);
        }
    } else if (data[0] == GIP_CMD_ANNOUNCE) {
        /* xone answers every announce with an identify request; the pad
         * repeats the announce until it gets one. */
        send_identify(device);
    }
}

static void input_complete(struct usbd_urb *urb, struct usbd_pipe *pipe,
                           void *handle)
{
    gip_device_t *device = (gip_device_t *)handle;
    uint32_t status = 0;
    uint32_t length = 0;
    int rc;

    (void)pipe;

    rc = usbd_urb_status(urb, &status, &length);
    if (rc == ENODEV) {
        return;
    }

    /* close paths clear attached before aborting the pipe; the callback
     * must not resubmit after that. */
    if (!device->attached) {
        return;
    }
    if (length > 0 && (status & USBD_URB_STATUS_MASK) == USBD_STATUS_CMP) {
        process_packet(device, device->buffer_in, length);
    }

    if (!device->attached) {
        return;
    }

    memset(device->buffer_in, 0, GIP_PACKET_SIZE);
    usbd_setup_interrupt(device->urb_in, URB_DIR_IN | URB_SHORT_XFER_OK,
                         device->buffer_in, GIP_PACKET_SIZE);
    if (usbd_io(device->urb_in, device->pipe_in, input_complete, device,
                USBD_TIME_INFINITY) != EOK) {
        s3input_log(g_input_context, S3INPUT_LOG_ERROR, "GIP: cannot queue input transfer");
    }
}

static int is_xinput_interface(const usbd_interface_descriptor_t *iface)
{
    return iface->bInterfaceClass == USB_CLASS_VENDOR_SPEC &&
           iface->bInterfaceSubClass == XINPUT_IFACE_SUBCLASS &&
           iface->bInterfaceProtocol == XINPUT_IFACE_PROTOCOL;
}

static int is_gip_interface(const usbd_interface_descriptor_t *iface)
{
    return iface->bInterfaceClass == USB_CLASS_VENDOR_SPEC &&
           iface->bInterfaceSubClass == GIP_IFACE_SUBCLASS &&
           iface->bInterfaceProtocol == GIP_IFACE_PROTOCOL;
}

static int open_pipes(gip_device_t *device, usbd_device_instance_t *instance)
{
    struct usbd_desc_node *iface_node = NULL;
    struct usbd_desc_node *node = NULL;
    usbd_interface_descriptor_t *iface;
    usbd_descriptors_t *descriptor;
    int index;

    iface = usbd_interface_descriptor(device->device, instance->config,
                                      instance->iface, instance->alternate,
                                      &iface_node);
    if (!iface) {
        return ENOENT;
    }

    device->is_xinput = is_xinput_interface(iface);
    if (!device->is_xinput && !is_gip_interface(iface)) {
        s3input_log(g_input_context, S3INPUT_LOG_INFO,
                    "GIP: unknown interface %02x/%02x/%02x, assuming GIP",
                    iface->bInterfaceClass, iface->bInterfaceSubClass,
                    iface->bInterfaceProtocol);
    }

    for (index = 0; ; ++index) {
        descriptor = usbd_parse_descriptors(device->device, iface_node,
                                            USB_DESC_ENDPOINT, index, &node);
        if (!descriptor) {
            break;
        }
        if ((descriptor->endpoint.bmAttributes & 0x03) != USB_ATTRIB_INTERRUPT) {
            continue;
        }
        if (descriptor->endpoint.bEndpointAddress & 0x80) {
            if (!device->pipe_in) {
                usbd_open_pipe(device->device, descriptor, &device->pipe_in);
            }
        } else {
            if (!device->pipe_out) {
                usbd_open_pipe(device->device, descriptor, &device->pipe_out);
            }
        }
    }

    return (device->pipe_in && device->pipe_out) ? EOK : ENOENT;
}

/*
 * Tear the device down without holding g_lock.  usbd_abort_pipe() and
 * usbd_detach() can sleep while the USB event thread waits for them; if the
 * lock were still held, the GIP thread would block on it and a shutdown
 * pthread_join() would deadlock (seen as main JOIN -> GIP thread MUTEX ->
 * usbdi_event_handler NANOSLEEP).
 */
static void close_device(gip_device_t *device)
{
    if (!device) {
        return;
    }

    pthread_mutex_lock(&g_lock);
    if (device->closing) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    device->closing = 1;
    device->attached = 0;
    pthread_mutex_unlock(&g_lock);

    if (device->pipe_in) {
        usbd_abort_pipe(device->pipe_in);
    }
    if (device->pipe_out) {
        usbd_abort_pipe(device->pipe_out);
    }
    if (device->urb_in) {
        usbd_free_urb(device->urb_in);
    }
    if (device->buffer_in) {
        usbd_free(device->buffer_in);
    }
    if (device->pipe_in) {
        usbd_close_pipe(device->pipe_in);
    }
    if (device->pipe_out) {
        usbd_close_pipe(device->pipe_out);
    }
    if (device->device) {
        usbd_detach(device->device);
    }

    pthread_mutex_lock(&g_lock);
    unlink_device(device);
    pthread_mutex_unlock(&g_lock);

    free(device);
}

static int connect_usb(void);

static void *gip_thread(void *arg)
{
    gip_device_t *device;
    (void)arg;

    while (g_running) {
        uint64_t now = now_ms();
        int reconnect;

        pthread_mutex_lock(&g_lock);
        reconnect = g_reconnect;
        g_reconnect = 0;
        pthread_mutex_unlock(&g_lock);

        if (reconnect && g_running) {
            usleep(500000);
            if (!g_running) {
                break;
            }
            if (g_connection) {
                usbd_disconnect(g_connection);
                g_connection = NULL;
            }
            usleep(200000);
            if (!g_running) {
                break;
            }
            if (connect_usb() != 0) {
                pthread_mutex_lock(&g_lock);
                g_reconnect = 1;
                pthread_mutex_unlock(&g_lock);
            }
            continue;
        }

        pthread_mutex_lock(&g_lock);

        for (device = g_devices; device; device = device->next) {
            if (!device->attached) {
                continue;
            }

            if (device->have_input &&
                now - device->last_rx_ms > GIP_INPUT_TIMEOUT_MS) {
                /* The pad stopped streaming (sleep, replug, ...).  Go back
                 * to the init loop instead of waiting forever. */
                device->have_input = 0;
                device->last_init_ms = 0;
            }

            if (device->have_input ||
                (device->last_init_ms != 0 &&
                 now - device->last_init_ms < GIP_INIT_INTERVAL_MS)) {
                continue;
            }

            if (device->is_xinput) {
                /* This pad speaks XInput, not GIP.  Only configure the
                 * interface; the pad starts streaming 0x00 reports
                 * without the GIP power/LED/auth sequence. */
                if (!device->setup_done) {
                    control_request(device->device, 0x00, 0x09, 1, 0, 500);
                    if (control_request(device->device, 0x01, 0x0b, 0, 0,
                                        500) == 0) {
                        device->setup_done = 1;
                    }
                }
                device->last_init_ms = now_ms();
                continue;
            }

            if (!device->setup_done) {
                control_request(device->device, 0x00, 0x09, 1, 0, 500);
                if (control_request(device->device, 0x01, 0x0b, 0, 0, 500) == 0) {
                    /* Interface 1 is the audio stream; leaving it enabled
                     * keeps some pads from sending input reports. */
                    control_request(device->device, 0x01, 0x0b, 0, 1, 500);
                    device->setup_done = 1;
                }
            }

            send_init(device);
            device->last_init_ms = now_ms();
        }

        pthread_mutex_unlock(&g_lock);

        usleep(100000);
    }

    return NULL;
}

static void insertion(struct usbd_connection *connection,
                      usbd_device_instance_t *instance)
{
    uint32_t iface, devno;
    uint16_t vendor, product;
    gip_device_t *device;
    int rc;

    iface = (instance->iface == USBD_CONNECT_WILDCARD) ? 0 : instance->iface;
    if (iface != GIP_DATA_INTERFACE) {
        return;
    }

    /*
     * xone does usb_reset_device() in probe: these pads stay in a bad state
     * after a crashed host process or a system sleep and then ignore GIP
     * init.  Do the same once per session, using the attach/reset/detach
     * dance the standalone xboxusb driver uses on this USB stack, and let
     * the init thread reconnect and enumerate the device again.
     */
    if (!g_reset_done) {
        struct usbd_device *reset_device = NULL;

        g_reset_done = 1;
        instance->config = 1;
        instance->iface = GIP_DATA_INTERFACE;
        instance->alternate = 0;
        if (usbd_attach(connection, instance, 0, &reset_device) == EOK) {
            int reset_rc = usbd_reset_device(reset_device);

            s3input_log(g_input_context, S3INPUT_LOG_INFO, "GIP: USB reset -> %s", strerror(reset_rc));
            usbd_detach(reset_device);
        }

        pthread_mutex_lock(&g_lock);
        g_reconnect = 1;
        pthread_mutex_unlock(&g_lock);
        return;
    }

    vendor = (uint16_t)instance->ident.vendor;
    product = (uint16_t)instance->ident.device;
    devno = gip_devno_for(instance);

    pthread_mutex_lock(&g_lock);

    if (g_closing || find_device(devno)) {
        pthread_mutex_unlock(&g_lock);
        return;
    }

    device = (gip_device_t *)calloc(1, sizeof(*device));
    if (!device) {
        pthread_mutex_unlock(&g_lock);
        s3input_log(g_input_context, S3INPUT_LOG_ERROR, "GIP: out of memory");
        return;
    }

    device->devno = devno;
    device->usb_path = instance->path;
    device->usb_devno = instance->devno;
    device->generation = instance->generation;
    link_device(device);

    instance->config = 1;
    instance->iface = GIP_DATA_INTERFACE;
    instance->alternate = 0;

    rc = usbd_attach(connection, instance, 0, &device->device);
    if (rc != EOK) {
        pthread_mutex_unlock(&g_lock);
        s3input_log(g_input_context, S3INPUT_LOG_ERROR, "GIP: usbd_attach failed: %s", strerror(rc));
        close_device(device);
        return;
    }

    rc = open_pipes(device, instance);
    if (rc != EOK) {
        pthread_mutex_unlock(&g_lock);
        s3input_log(g_input_context, S3INPUT_LOG_ERROR, "GIP: cannot open interrupt pipes");
        close_device(device);
        return;
    }

    device->urb_in = usbd_alloc_urb(NULL);
    device->buffer_in = (uint8_t *)usbd_alloc(GIP_PACKET_SIZE);
    if (!device->urb_in || !device->buffer_in) {
        pthread_mutex_unlock(&g_lock);
        s3input_log(g_input_context, S3INPUT_LOG_ERROR, "GIP: out of memory");
        close_device(device);
        return;
    }

    device->product = product;
    device->attached = 1;
    device->seq = 0;
    device->have_input = 0;
    device->setup_done = 0;
    device->last_init_ms = 0;
    device->last_rx_ms = now_ms();

    memset(device->buffer_in, 0, GIP_PACKET_SIZE);
    usbd_setup_interrupt(device->urb_in, URB_DIR_IN | URB_SHORT_XFER_OK,
                         device->buffer_in, GIP_PACKET_SIZE);
    if (usbd_io(device->urb_in, device->pipe_in, input_complete, device,
                USBD_TIME_INFINITY) != EOK) {
        pthread_mutex_unlock(&g_lock);
        s3input_log(g_input_context, S3INPUT_LOG_ERROR, "GIP: cannot submit input transfer");
        close_device(device);
        return;
    }

    pthread_mutex_unlock(&g_lock);

    if (!g_running) {
        close_device(device);
        return;
    }

    {
        s3input_device_info_t info;
        s3input_capabilities_t caps;
        s3input_absinfo_t ai;
        int i;

        memset(&info, 0, sizeof(info));
        memset(&caps, 0, sizeof(caps));
        info.vendor_id = vendor;
        info.product_id = product;
        info.version = 0; /* keep the device identity stable */
        info.device_type = S3INPUT_DEVICE_GAMEPAD;
        info.transport = S3INPUT_TRANSPORT_GIP;
        snprintf(info.name, sizeof(info.name), "%s",
                 device->is_xinput ? "Xbox 360 Controller" :
                                     "Xbox GIP Controller");
        snprintf(info.phys, sizeof(info.phys), "usb:%u:%u",
                 (unsigned)device->usb_path, (unsigned)device->usb_devno);

        caps.evbits = (1u << S3INPUT_EV_KEY) | (1u << S3INPUT_EV_ABS);
        caps.ffbits = S3INPUT_FF_RUMBLE;
        for (i = 0; i < 6; ++i)
            caps.absbits[i / 32] |= 1u << (i % 32);
        caps.absbits[S3INPUT_ABS_HAT0X / 32] |= 1u << (S3INPUT_ABS_HAT0X % 32);
        caps.absbits[S3INPUT_ABS_HAT0Y / 32] |= 1u << (S3INPUT_ABS_HAT0Y % 32);
        {
            static const uint16_t keys[] = {
                S3INPUT_BTN_SOUTH, S3INPUT_BTN_EAST, S3INPUT_BTN_NORTH,
                S3INPUT_BTN_WEST, S3INPUT_BTN_TL, S3INPUT_BTN_TR,
                S3INPUT_BTN_THUMBL, S3INPUT_BTN_THUMBR,
                S3INPUT_BTN_START, S3INPUT_BTN_SELECT, S3INPUT_BTN_MODE
            };
            unsigned k;
            for (k = 0; k < sizeof(keys) / sizeof(keys[0]); ++k)
                caps.keybits[keys[k] / 32] |= 1u << (keys[k] % 32);
        }

        device->s3input = s3input_device_create(g_input_context, devno,
                                                &info, &caps,
                                                &gip_device_ops, device);
        if (device->s3input) {
            for (i = 0; i < 6; ++i) {
                memset(&ai, 0, sizeof(ai));
                if (i == 2 || i == 5) {
                    ai.minimum = 0;
                    ai.maximum = 1023;
                } else {
                    ai.minimum = -32768;
                    ai.maximum = 32767;
                }
                s3input_device_set_abs_info(device->s3input, (uint32_t)i, &ai);
            }
            memset(&ai, 0, sizeof(ai));
            ai.minimum = -1;
            ai.maximum = 1;
            s3input_device_set_abs_info(device->s3input, S3INPUT_ABS_HAT0X, &ai);
            s3input_device_set_abs_info(device->s3input, S3INPUT_ABS_HAT0Y, &ai);
        }
        device->rumble_left = 0;
        device->rumble_right = 0;
        device->rumble_lt = 0;
        device->rumble_rt = 0;
        device->last_buttons = 0;
        device->have_last = 0;
        device->last_guide = 0;
        device->last_hat_x = 0;
        device->last_hat_y = 0;
        if (device->s3input)
            s3input_device_announce(device->s3input);
    }

    s3input_log(g_input_context, S3INPUT_LOG_INFO,
                "GIP: %s %04x:%04x connected (devno %u)",
                device->is_xinput ? "XInput" : "GIP",
                (unsigned)vendor, (unsigned)product, (unsigned)devno);
}

static void removal(struct usbd_connection *connection,
                    usbd_device_instance_t *instance)
{
    uint32_t iface, devno;
    gip_device_t *device;
    uint16_t vendor, product;
    int is_xinput = 0;

    (void)connection;

    iface = (instance->iface == USBD_CONNECT_WILDCARD) ? 0 : instance->iface;
    if (iface != GIP_DATA_INTERFACE) {
        return;
    }

    vendor = (uint16_t)instance->ident.vendor;
    product = (uint16_t)instance->ident.device;
    devno = gip_devno_for(instance);

    /* Do not abort pipes or free buffers here: this runs on the libusbdi
     * event thread and aborting from inside its own callback can block.
     * Detach the device (as before) and park the bookkeeping on the dead
     * list; s3input_gip_quit() releases it. */
    pthread_mutex_lock(&g_lock);
    device = find_device(devno);
    if (device) {
        struct usbd_device *usb_device = device->device;

        is_xinput = device->is_xinput;
        unlink_device(device);
        device->attached = 0;
        device->device = NULL;
        device->next = g_dead_devices;
        g_dead_devices = device;
        pthread_mutex_unlock(&g_lock);

        if (usb_device) {
            usbd_detach(usb_device);
        }
    } else {
        pthread_mutex_unlock(&g_lock);
    }

    if (device && device->s3input) {
        s3input_device_destroy(device->s3input);
        device->s3input = NULL;
    }

    s3input_log(g_input_context, S3INPUT_LOG_INFO,
                "GIP: %s %04x:%04x disconnected (devno %u)",
                is_xinput ? "XInput" : "GIP",
                (unsigned)vendor, (unsigned)product, (unsigned)devno);
}

static void event_callback(struct usbd_connection *connection,
                           usbd_device_instance_t *instance, uint16_t type)
{
    (void)connection;
    (void)instance;
    (void)type;
}

static int connect_usb(void)
{
    static usbd_connect_parm_t params;
    static usbd_device_ident_t filter;
    static usbd_funcs_t funcs;
    static const char *paths[] = {
        "/dev/otg/io-usb-otg",
        "/dev/io-usb/io-usb-otg",
        "/dev/io-usb/io-usb",
        NULL
    };
    int i, rc;

    memset(&filter, 0, sizeof(filter));
    filter.vendor = XBOX_VID;
    filter.device = USBD_CONNECT_WILDCARD;
    filter.dclass = USBD_CONNECT_WILDCARD;
    filter.subclass = USBD_CONNECT_WILDCARD;
    filter.protocol = USBD_CONNECT_WILDCARD;

    memset(&funcs, 0, sizeof(funcs));
    funcs.nentries = _USBDI_NFUNCS;
    funcs.insertion = insertion;
    funcs.removal = removal;
    funcs.event = event_callback;

    memset(&params, 0, sizeof(params));
    params.vusb = USB_VERSION;
    params.vusbd = USBD_VERSION;
    params.ident = &filter;
    params.funcs = &funcs;
    params.connect_wait = USBD_CONNECT_WAIT;

    for (i = 0; i < (int)(sizeof(paths) / sizeof(paths[0])); ++i) {
        params.path = paths[i];
        g_connection = NULL;
        rc = usbd_connect(&params, &g_connection);
        if (rc == EOK && g_connection) {
            return 0;
        }
    }

    s3input_log(g_input_context, S3INPUT_LOG_ERROR, "GIP: cannot connect to the USB stack");
    g_connection = NULL;
    return -1;
}

int s3input_gip_init(s3input_context_t *context)
{
    g_input_context = context;

    if (g_connection) {
        return 0;
    }

    /* The QNX reset dance detaches/reconnects, which can miss the
     * controller's announce window; keep it off unless a manual power
     * cycle has failed to recover the pad. */
    g_reset_done = 1;
    g_reconnect = 0;
    if (sem_init(&g_out_sem, 0, 0) != 0) {
        s3input_log(g_input_context, S3INPUT_LOG_ERROR, "GIP: cannot initialize OUT semaphore");
        return -1;
    }
    g_sem_ready = 1;
    g_running = 1;
    if (pthread_create(&g_thread, NULL, gip_thread, NULL) != 0) {
        g_running = 0;
        sem_destroy(&g_out_sem);
        g_sem_ready = 0;
        s3input_log(g_input_context, S3INPUT_LOG_ERROR, "GIP: cannot create init thread");
        return -1;
    }
    g_thread_started = 1;

    if (connect_usb() != 0) {
        g_running = 0;
        if (g_thread_started) {
            pthread_join(g_thread, NULL);
            g_thread_started = 0;
        }
        sem_destroy(&g_out_sem);
        g_sem_ready = 0;
        return -1;
    }

    return 0;
}

void s3input_gip_quit(s3input_context_t *context)
{
    gip_device_t *device, *dead, *next;

    (void)context;
    g_running = 0;

    pthread_mutex_lock(&g_lock);
    g_closing = 1;
    pthread_mutex_unlock(&g_lock);

    /* Drop the whole USB connection first.  This aborts outstanding URBs
     * and stops the libusbdi event thread, so the init thread can leave its
     * loop without waiting for a teardown that runs in that callback. */
    if (g_connection) {
        usbd_disconnect(g_connection);
        g_connection = NULL;
    }

    if (g_thread_started) {
        pthread_join(g_thread, NULL);
        g_thread_started = 0;
    }
    if (g_sem_ready) {
        sem_destroy(&g_out_sem);
        g_sem_ready = 0;
    }

    /* Pipes and buffers are owned by the connection now; do not touch them
     * through stale pointers.  Just drop the per-device bookkeeping. */
    pthread_mutex_lock(&g_lock);
    device = g_devices;
    g_devices = NULL;
    dead = g_dead_devices;
    g_dead_devices = NULL;
    g_closing = 0;
    pthread_mutex_unlock(&g_lock);

    while (device) {
        next = device->next;
        if (device->s3input) {
            s3input_device_destroy(device->s3input);
        }
        free(device);
        device = next;
    }
    while (dead) {
        next = dead->next;
        if (dead->s3input) {
            s3input_device_destroy(dead->s3input);
        }
        free(dead);
        dead = next;
    }

    g_input_context = NULL;
}
