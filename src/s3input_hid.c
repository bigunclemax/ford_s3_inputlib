/*
 * s3input_hid.c - QNX HID server backend for s3input.
 *
 * Mirrors the Linux hid-input/evdev model: HID usages are translated to
 * semantic input codes (ABS_*, BTN_*, KEY_*, REL_*) and one report becomes
 * one event frame terminated by SYN_REPORT.  Consumers apply their own
 * per-device mapping tables on top.
 */

#include "s3input_internal.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/queue.h>

#include <sys/hidut.h>
#include <sys/hiddi.h>
#include <sys/dispatch.h>

#ifndef EOK
#define EOK 0
#endif

#define HID_AXES            6
#define MAX_KEYS            32
#define MAX_REPORTS_PER_DEV 16
#define MAX_TREE_DEPTH      4

#define CLASS_KBD   (1u << 0)
#define CLASS_MOUSE (1u << 1)
#define CLASS_JOY   (1u << 2)

#define HID_PAGE_SIMULATION 0x02
#define HID_USAGE_SIM_ACCELERATOR 0xC4
#define HID_USAGE_SIM_BRAKE       0xC5

#define MOUSE_BUTTON_MAX 16

/* Linux hid-input.c hid_keyboard[] table: HID keyboard usage -> KEY_*. */
static const uint16_t hid_keyboard[256] = {
      0,   0,   0,   0,  30,  48,  46,  32,  18,  33,  34,  35,  23,  36,  37,  38,
     50,  49,  24,  25,  16,  19,  31,  20,  22,  47,  17,  45,  21,  44,   2,   3,
      4,   5,   6,   7,   8,   9,  10,  11,  28,   1,  14,  15,  57,  12,  13,  26,
     27,  43,  43,  39,  40,  41,  51,  52,  53,  58,  59,  60,  61,  62,  63,  64,
     65,  66,  67,  68,  87,  88,  99,  70, 119, 110, 102, 104, 111, 107, 109, 106,
    105, 108, 103,  69,  98,  55,  74,  78,  96,  79,  80,  81,  75,  76,  77,  71,
     72,  73,  82,  83,  86, 127, 116, 117, 183, 184, 185, 186, 187, 188, 189, 190,
    191, 192, 193, 194, 134, 138, 130, 132, 128, 129, 131, 137, 133, 135, 136, 113,
    115, 114, 240, 240, 240, 121, 240,  89,  93, 124,  92,  94,  95, 240, 240, 240,
    122, 123,  90,  91,  85, 240, 240, 240, 240, 240, 240, 240, 111, 240, 240, 240,
    240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240,
    240, 240, 240, 240, 240, 240, 179, 180, 240, 240, 240, 240, 240, 240, 240, 240,
    240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240,
    240, 240, 240, 240, 240, 240, 240, 240, 111, 240, 240, 240, 240, 240, 240, 240,
     29,  42,  56, 125,  97,  54, 100, 126, 164, 166, 165, 163, 161, 115, 114, 113,
    150, 158, 159, 128, 136, 177, 178, 176, 142, 152, 173, 140, 240, 240, 240, 240
};

typedef struct device device_t;
typedef struct report report_t;

typedef struct axis_desc {
	uint8_t bits;
	int32_t minimum;
	int32_t maximum;
} axis_desc_t;

struct report {
	TAILQ_ENTRY(report) link;

	struct hidd_report *handle;
	struct hidd_report_instance *instance;
	struct hidd_collection *collection;
	device_t *dev;
	uint8_t cls;

	/* Joystick axes, slot = usage - HIDD_USAGE_X (X,Y,Z,Rx,Ry,Rz). */
	axis_desc_t axis[HID_AXES];
	axis_desc_t brake;
	axis_desc_t accel;
	axis_desc_t hat;

	/* Mouse relative fields. */
	axis_desc_t x, y, wheel;

	uint16_t nbuttons;
	uint32_t button_codes[64];
	uint8_t button_state[64];

	uint8_t has_buttons;
	uint8_t relevant;
};

struct device {
	TAILQ_ENTRY(device) link;

	hidd_device_instance_t *instance;
	struct hidd_connection *conn;
	uint32_t devno;
	uint32_t vendor_id, product_id, version;

	struct hidd_collection **roots;
	uint16_t nroots;

	uint32_t attached;
	uint8_t joy_announced;

	TAILQ_HEAD(, report) reports;

	s3input_capabilities_t joy_caps;
	s3input_capabilities_t kbd_caps;
	s3input_capabilities_t mouse_caps;
	s3input_absinfo_t joy_abs[S3INPUT_ABS_MAX + 1];

	/* Joystick axis/hat last values. */
	int32_t sent_abs[S3INPUT_ABS_MAX + 1];
	uint8_t abs_sent[S3INPUT_ABS_MAX + 1];

	/* Keyboard previous HID usages. */
	uint16_t keys[MAX_KEYS];
	uint16_t nkeys;

	/* s3input handles. */
	s3input_device_t *s3input_joy;
	s3input_device_t *s3input_kbd;
	s3input_device_t *s3input_mouse;

	/* Output report used for rumble (Sony PS4/PS5). */
	struct hidd_report *output_report;
	uint16_t output_report_id;
	uint16_t output_report_len;
};

static struct hidd_connection *g_conn;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static TAILQ_HEAD(, device) g_devices = TAILQ_HEAD_INITIALIZER(g_devices);
static s3input_context_t *g_input_context;
static int g_ready;

/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */

static uint8_t field_bits(const hidd_report_props_t *prop)
{
	uint16_t bits = prop->report_size;

	if (bits == 0)
		bits = 8;
	return (uint8_t)((bits > 32) ? 32 : bits);
}

static void field_desc(axis_desc_t *desc, const hidd_report_props_t *prop)
{
	desc->bits = field_bits(prop);
	desc->minimum = prop->logical_min;
	desc->maximum = prop->logical_max;

	if (desc->bits > 0 && desc->bits < 32 &&
	    desc->minimum > desc->maximum && desc->minimum >= 0 &&
	    (desc->minimum & (1 << (desc->bits - 1))))
		desc->minimum -= (1 << desc->bits);

	if (desc->maximum <= desc->minimum) {
		if (desc->minimum < 0)
			desc->maximum = (desc->bits == 32) ? INT32_MAX
							  : (1 << (desc->bits - 1)) - 1;
		else
			desc->maximum = (desc->bits >= 31) ? INT32_MAX
							  : (1 << desc->bits) - 1;
	}
}

static int32_t field_value(uint32_t raw, const axis_desc_t *desc)
{
	uint32_t mask, value;
	int32_t result;

	if (desc->bits == 0)
		return 0;

	mask = (desc->bits == 32) ? 0xffffffffu : ((1u << desc->bits) - 1u);
	value = raw & mask;
	result = (int32_t)value;

	if (desc->minimum < 0 && desc->bits < 32 &&
	    (value & (1u << (desc->bits - 1))))
		result = (int32_t)(value | ~mask);

	if (result < desc->minimum)
		result = desc->minimum;
	if (result > desc->maximum)
		result = desc->maximum;
	return result;
}

static uint32_t field_raw(uint32_t raw, const axis_desc_t *desc)
{
	uint32_t mask;

	if (desc->bits == 0)
		return 0;
	mask = (desc->bits == 32) ? 0xffffffffu : ((1u << desc->bits) - 1u);
	return raw & mask;
}

static int class_enabled(uint8_t cls)
{
	uint32_t flags = g_input_context ? g_input_context->flags :
					   (S3INPUT_CONTEXT_GAMEPADS |
					    S3INPUT_CONTEXT_KEYBOARD |
					    S3INPUT_CONTEXT_MOUSE);

	switch (cls) {
	case CLASS_JOY:
		return (flags & S3INPUT_CONTEXT_GAMEPADS) != 0;
	case CLASS_MOUSE:
		return (flags & S3INPUT_CONTEXT_MOUSE) != 0;
	case CLASS_KBD:
		return (flags & S3INPUT_CONTEXT_KEYBOARD) != 0;
	default:
		return 0;
	}
}

static void caps_set_ev(s3input_capabilities_t *caps, uint32_t ev)
{
	caps->evbits |= 1u << ev;
}

static void caps_set_key(s3input_capabilities_t *caps, uint32_t code)
{
	if (code <= S3INPUT_KEY_MAX)
		caps->keybits[code / 32] |= 1u << (code % 32);
	caps_set_ev(caps, S3INPUT_EV_KEY);
}

static void caps_set_abs(s3input_capabilities_t *caps, uint32_t code)
{
	if (code <= S3INPUT_ABS_MAX)
		caps->absbits[code / 32] |= 1u << (code % 32);
	caps_set_ev(caps, S3INPUT_EV_ABS);
}

static void set_abs_info(s3input_device_t *sdev, device_t *dev, uint32_t code)
{
	s3input_absinfo_t ai = dev->joy_abs[code];

	s3input_device_set_abs_info(sdev, code, &ai);
}

static void joy_add_abs(device_t *dev, uint32_t code, const axis_desc_t *desc)
{
	s3input_absinfo_t *ai = &dev->joy_abs[code];

	caps_set_abs(&dev->joy_caps, code);
	ai->minimum = desc->minimum;
	ai->maximum = desc->maximum;
	ai->fuzz = 0;
	ai->flat = 0;
	ai->resolution = 0;
}

static void joy_add_hat(device_t *dev)
{
	dev->joy_abs[S3INPUT_ABS_HAT0X].minimum = -1;
	dev->joy_abs[S3INPUT_ABS_HAT0X].maximum = 1;
	dev->joy_abs[S3INPUT_ABS_HAT0Y].minimum = -1;
	dev->joy_abs[S3INPUT_ABS_HAT0Y].maximum = 1;
	caps_set_abs(&dev->joy_caps, S3INPUT_ABS_HAT0X);
	caps_set_abs(&dev->joy_caps, S3INPUT_ABS_HAT0Y);
}

static uint32_t gamepad_button_code(uint16_t usage)
{
	if (usage >= 1 && usage <= 15)
		return S3INPUT_BTN_GAMEPAD + (usage - 1);
	if (usage >= 16 && usage <= 40)
		return S3INPUT_BTN_TRIGGER_HAPPY + (usage - 16);
	return 0;
}

static uint32_t mouse_button_code(uint16_t usage)
{
	if (usage >= 1 && usage <= 8)
		return S3INPUT_BTN_LEFT + (usage - 1);
	return 0;
}

/* ------------------------------------------------------------------ */
/* report scanning                                                    */
/* ------------------------------------------------------------------ */

static void scan_joystick_report(device_t *dev, report_t *rep)
{
	hidd_report_props_t *props;
	uint16_t nprops = 0, len, nbuttons = 0;
	uint16_t max_button_usage = 0;
	uint8_t button_page = 0;
	int i;

	if (hidd_get_num_props(rep->instance, &nprops) != EOK || nprops == 0)
		return;

	props = (hidd_report_props_t *)calloc(nprops, sizeof(*props));
	if (!props)
		return;

	len = nprops * sizeof(*props);
	if (hidd_get_report_props(rep->instance, props, &len) == EOK) {
		for (i = 0; i < nprops; ++i) {
			hidd_report_props_t *prop = &props[i];
			uint16_t u;

			s3input_log(g_input_context, S3INPUT_LOG_DEBUG,
				"HID: dev %u rep %u prop %d page 0x%04x usage 0x%04x..0x%04x size %u count %u logical %d..%d flags 0x%x",
				dev->devno, prop->report_id, i,
				prop->usage_page, prop->usage_min, prop->usage_max,
				prop->report_size, prop->report_count,
				prop->logical_min, prop->logical_max,
				prop->data_properties);

			if (prop->usage_page == HIDD_PAGE_BUTTONS) {
				button_page = 1;
				if (prop->usage_max < 0xffff &&
				    prop->usage_max > max_button_usage)
					max_button_usage = prop->usage_max;
				continue;
			}

			if (prop->usage_page == HIDD_PAGE_DESKTOP) {
				for (u = prop->usage_min; u <= prop->usage_max; ++u) {
					if (u >= HIDD_USAGE_X && u <= HIDD_USAGE_RZ) {
						int slot = u - HIDD_USAGE_X;

						field_desc(&rep->axis[slot], prop);
						rep->relevant = 1;
						joy_add_abs(dev, (uint32_t)slot, &rep->axis[slot]);
					} else if (u == HIDD_USAGE_HAT_SWITCH) {
						field_desc(&rep->hat, prop);
						rep->relevant = 1;
						joy_add_hat(dev);
					}
					if (u == 0xffff)
						break;
				}
				continue;
			}

			if (prop->usage_page == HID_PAGE_SIMULATION) {
				if (prop->usage_min == HID_USAGE_SIM_BRAKE) {
					field_desc(&rep->brake, prop);
					rep->relevant = 1;
					joy_add_abs(dev, S3INPUT_ABS_BRAKE, &rep->brake);
				} else if (prop->usage_min == HID_USAGE_SIM_ACCELERATOR) {
					field_desc(&rep->accel, prop);
					rep->relevant = 1;
					joy_add_abs(dev, S3INPUT_ABS_GAS, &rep->accel);
				}
			}
		}
	}
	free(props);

	if (button_page) {
		rep->relevant = 1;
		rep->has_buttons = 1;
		if (max_button_usage > 0 && max_button_usage < 0xffff) {
			nbuttons = max_button_usage;
		} else if (hidd_num_buttons(rep->instance, &nbuttons) != EOK ||
			   !nbuttons) {
			nbuttons = max_button_usage;
		}
		if (nbuttons > 64)
			nbuttons = 64;
		rep->nbuttons = nbuttons;
		for (i = 0; i < nbuttons; ++i) {
			uint32_t code = gamepad_button_code((uint16_t)(i + 1));
			rep->button_codes[i] = code;
			if (code)
				caps_set_key(&dev->joy_caps, code);
		}
	}
}

static void scan_mouse_report(device_t *dev, report_t *rep)
{
	hidd_report_props_t *props;
	uint16_t nprops = 0, len;
	uint16_t nbuttons = 0;
	int i;

	if (hidd_get_num_props(rep->instance, &nprops) != EOK || nprops == 0)
		return;

	props = (hidd_report_props_t *)calloc(nprops, sizeof(*props));
	if (!props)
		return;

	len = nprops * sizeof(*props);
	if (hidd_get_report_props(rep->instance, props, &len) == EOK) {
		for (i = 0; i < nprops; ++i) {
			hidd_report_props_t *prop = &props[i];

			if (prop->usage_page == HIDD_PAGE_BUTTONS) {
				rep->has_buttons = 1;
				rep->relevant = 1;
				continue;
			}
			if (prop->usage_page != HIDD_PAGE_DESKTOP)
				continue;
			if (!(prop->data_properties & HIDD_DATA_RELATIVE))
				continue;
			switch (prop->usage_min) {
			case HIDD_USAGE_X:
				field_desc(&rep->x, prop);
				rep->relevant = 1;
				break;
			case HIDD_USAGE_Y:
				field_desc(&rep->y, prop);
				rep->relevant = 1;
				break;
			case HIDD_USAGE_WHEEL:
			case HIDD_USAGE_Z:
				field_desc(&rep->wheel, prop);
				rep->relevant = 1;
				break;
			default:
				break;
			}
		}
	}
	free(props);

	if (rep->x.bits) {
		caps_set_ev(&dev->mouse_caps, S3INPUT_EV_REL);
		dev->mouse_caps.relbits[S3INPUT_REL_X / 32] |= 1u << (S3INPUT_REL_X % 32);
	}
	if (rep->y.bits) {
		caps_set_ev(&dev->mouse_caps, S3INPUT_EV_REL);
		dev->mouse_caps.relbits[S3INPUT_REL_Y / 32] |= 1u << (S3INPUT_REL_Y % 32);
	}
	if (rep->wheel.bits) {
		caps_set_ev(&dev->mouse_caps, S3INPUT_EV_REL);
		dev->mouse_caps.relbits[S3INPUT_REL_WHEEL / 32] |= 1u << (S3INPUT_REL_WHEEL % 32);
	}

	if (rep->has_buttons) {
		if (hidd_num_buttons(rep->instance, &nbuttons) != EOK)
			nbuttons = 0;
		if (nbuttons > MOUSE_BUTTON_MAX)
			nbuttons = MOUSE_BUTTON_MAX;
		rep->nbuttons = nbuttons;
		for (i = 0; i < nbuttons; ++i) {
			uint32_t code = mouse_button_code((uint16_t)(i + 1));
			rep->button_codes[i] = code;
			if (code)
				caps_set_key(&dev->mouse_caps, code);
		}
	}
}

static void scan_keyboard_report(device_t *dev, report_t *rep)
{
	uint16_t nbuttons = 0;

	if (hidd_num_buttons(rep->instance, &nbuttons) == EOK && nbuttons) {
		rep->has_buttons = 1;
		rep->relevant = 1;
		caps_set_ev(&dev->kbd_caps, S3INPUT_EV_KEY);
	}
}

static void scan_report(device_t *dev, report_t *rep)
{
	switch (rep->cls) {
	case CLASS_JOY:
		scan_joystick_report(dev, rep);
		break;
	case CLASS_MOUSE:
		scan_mouse_report(dev, rep);
		break;
	case CLASS_KBD:
		scan_keyboard_report(dev, rep);
		break;
	default:
		break;
	}
}

/* ------------------------------------------------------------------ */
/* attaching reports                                                  */
/* ------------------------------------------------------------------ */

static int report_seen(struct hidd_report_instance **seen, int nseen,
		       struct hidd_report_instance *instance)
{
	int i;

	for (i = 0; i < nseen; ++i)
		if (seen[i] == instance)
			return 1;
	return 0;
}

static int attach_tree(device_t *dev, struct hidd_collection *collection,
		       uint8_t cls, struct hidd_report_instance **seen,
		       int *nseen, int depth)
{
	struct hidd_collection **children;
	struct hidd_report_instance *instance;
	struct hidd_report *handle;
	report_t *rep;
	uint16_t nchildren;
	int i, attached = 0;

	if (depth > MAX_TREE_DEPTH)
		return 0;

	for (i = 0; hidd_get_report_instance(collection, i, HID_INPUT_REPORT,
					     &instance) == EOK; ++i) {
		if (report_seen(seen, *nseen, instance))
			continue;

		if (hidd_report_attach(dev->conn, dev->instance, instance, 0,
				       sizeof(*rep), &handle) != EOK)
			continue;

		rep = (report_t *)hidd_report_extra(handle);
		memset(rep, 0, sizeof(*rep));
		rep->handle = handle;
		rep->instance = instance;
		rep->collection = collection;
		rep->dev = dev;
		rep->cls = cls;

		scan_report(dev, rep);

		if (*nseen < MAX_REPORTS_PER_DEV)
			seen[(*nseen)++] = instance;
		if (rep->relevant) {
			attached++;
			if (cls == CLASS_JOY)
				TAILQ_INSERT_TAIL(&dev->reports, rep, link);
		}
	}

	if (hidd_get_collections(NULL, collection, &children, &nchildren) == EOK) {
		struct hidd_collection **kids =
			calloc(nchildren ? nchildren : 1, sizeof(*kids));
		if (kids) {
			memcpy(kids, children, nchildren * sizeof(*kids));
			for (i = 0; i < nchildren; ++i)
				if (kids[i])
					attached += attach_tree(dev, kids[i], cls,
								seen, nseen, depth + 1);
			free(kids);
		}
	}
	return attached;
}

static void attach_output_reports(device_t *dev,
				  struct hidd_collection *collection,
				  int depth)
{
	struct hidd_collection **children;
	struct hidd_report_instance *instance;
	struct hidd_report *handle;
	uint16_t nchildren;
	uint8_t wanted = 0;
	int i;

	if (depth > MAX_TREE_DEPTH || dev->output_report)
		return;

	if (dev->vendor_id == 0x054c) {
		if (dev->product_id == 0x0ce6)
			wanted = 0x02;
		else
			wanted = 0x05;
	}

	for (i = 0; wanted &&
	     hidd_get_report_instance(collection, i, HID_OUTPUT_REPORT,
				      &instance) == EOK; ++i) {
		hidd_report_props_t props[8];
		uint16_t nprops = 0, plen = sizeof(props);
		uint16_t report_id = 0, report_len = 0;

		if (hidd_get_num_props(instance, &nprops) == EOK && nprops > 0) {
			if (nprops > 8)
				nprops = 8;
			plen = nprops * sizeof(props[0]);
			if (hidd_get_report_props(instance, props, &plen) == EOK)
				report_id = props[0].report_id;
		}
		hidd_report_len(instance, &report_len);
		if (report_id != wanted)
			continue;
		if (hidd_report_attach(dev->conn, dev->instance, instance, 0, 0,
				       &handle) == EOK) {
			dev->output_report = handle;
			dev->output_report_id = report_id;
			dev->output_report_len = report_len;
			break;
		}
	}

	if (!dev->output_report &&
	    hidd_get_collections(NULL, collection, &children, &nchildren) == EOK) {
		struct hidd_collection **kids =
			calloc(nchildren ? nchildren : 1, sizeof(*kids));
		if (kids) {
			memcpy(kids, children, nchildren * sizeof(*kids));
			for (i = 0; i < nchildren && !dev->output_report; ++i)
				if (kids[i])
					attach_output_reports(dev, kids[i], depth + 1);
			free(kids);
		}
	}
}

static int hid_set_rumble(s3input_device_t *s3input_device, uint16_t low,
			  uint16_t high, uint32_t duration_ms)
{
	device_t *dev = (device_t *)s3input_device->backend_data;
	uint8_t buf[64];
	uint16_t len;
	int off = 0;

	(void)duration_ms;
	if (!dev || !dev->output_report)
		return -1;
	len = dev->output_report_len;
	if (len == 0 || len > sizeof(buf))
		return -1;
	memset(buf, 0, len);

	if (dev->output_report_id == 0x02) {
		if (len >= 63) {
			buf[0] = 0x02;
			off = 1;
		}
		buf[off + 0] = 0x03;
		buf[off + 2] = (uint8_t)(high / 256);
		buf[off + 3] = (uint8_t)(low / 256);
	} else if (dev->output_report_id == 0x05) {
		if (len >= 32) {
			buf[0] = 0x05;
			off = 1;
		}
		buf[off + 0] = 0x01;
		buf[off + 3] = (uint8_t)(high / 256);
		buf[off + 4] = (uint8_t)(low / 256);
	} else {
		return -1;
	}

	{
		int rc = hidd_send_report(dev->output_report, buf);
		s3input_log(g_input_context, S3INPUT_LOG_DEBUG,
			    "HID: rumble low=%u high=%u id=%u len=%u rc=%d",
			    low, high, dev->output_report_id, len, rc);
		return rc;
	}
}

static const s3input_device_ops_t hid_device_ops = {
	hid_set_rumble,
	NULL
};

static void fill_common_info(device_t *dev, s3input_device_info_t *info,
			     s3input_device_type_t type, const char *name)
{
	memset(info, 0, sizeof(*info));
	info->vendor_id = (uint16_t)dev->vendor_id;
	info->product_id = (uint16_t)dev->product_id;
	info->version = (uint16_t)dev->version;
	info->device_type = type;
	info->transport = S3INPUT_TRANSPORT_HID;
	snprintf(info->name, sizeof(info->name), "%s", name);
	snprintf(info->phys, sizeof(info->phys), "hid:%u", (unsigned)dev->devno);
}

static void announce_joystick(device_t *dev)
{
	s3input_device_info_t info;
	uint32_t code;
	char name[64];

	if (dev->s3input_joy || !g_input_context)
		return;

	if (!dev->joy_caps.evbits)
		return;

	if (dev->output_report)
		dev->joy_caps.ffbits |= S3INPUT_FF_RUMBLE;

	snprintf(name, sizeof(name), "QNX HID %04x:%04x",
		 (unsigned)dev->vendor_id, (unsigned)dev->product_id);
	fill_common_info(dev, &info, S3INPUT_DEVICE_GAMEPAD, name);

	memset(dev->sent_abs, 0, sizeof(dev->sent_abs));
	memset(dev->abs_sent, 0, sizeof(dev->abs_sent));

	dev->s3input_joy = s3input_device_create(g_input_context, dev->devno,
						&info, &dev->joy_caps,
						&hid_device_ops, dev);
	if (!dev->s3input_joy)
		return;
	for (code = 0; code <= S3INPUT_ABS_MAX; ++code)
		if (s3input_cap_has_abs(&dev->joy_caps, code))
			set_abs_info(dev->s3input_joy, dev, code);
	s3input_device_announce(dev->s3input_joy);
}

static void announce_keyboard(device_t *dev)
{
	s3input_device_info_t info;
	unsigned i;

	if (dev->s3input_kbd || !g_input_context || !dev->kbd_caps.evbits)
		return;
	for (i = 0; i < 256; ++i) {
		if (hid_keyboard[i] != 0 && hid_keyboard[i] != S3INPUT_KEY_UNKNOWN)
			caps_set_key(&dev->kbd_caps, hid_keyboard[i]);
	}
	fill_common_info(dev, &info, S3INPUT_DEVICE_KEYBOARD,
			 "QNX HID keyboard");
	dev->s3input_kbd = s3input_device_create(g_input_context, 0, &info,
						&dev->kbd_caps, NULL, dev);
	if (dev->s3input_kbd)
		s3input_device_announce(dev->s3input_kbd);
}

static void announce_mouse(device_t *dev)
{
	s3input_device_info_t info;

	if (dev->s3input_mouse || !g_input_context || !dev->mouse_caps.evbits)
		return;
	fill_common_info(dev, &info, S3INPUT_DEVICE_MOUSE, "QNX HID mouse");
	dev->s3input_mouse = s3input_device_create(g_input_context, 0, &info,
						   &dev->mouse_caps, NULL, dev);
	if (dev->s3input_mouse)
		s3input_device_announce(dev->s3input_mouse);
}

static void attach_class(device_t *dev, struct hidd_collection *root,
			 uint8_t cls)
{
	struct hidd_report_instance *seen[MAX_REPORTS_PER_DEV];
	int nseen = 0;
	int attached;

	if (dev->attached & cls || !class_enabled(cls))
		return;

	attached = attach_tree(dev, root, cls, seen, &nseen, 0);

	if (cls == CLASS_JOY) {
		attach_output_reports(dev, root, 0);
		announce_joystick(dev);
	} else if (cls == CLASS_KBD) {
		if (attached > 0)
			announce_keyboard(dev);
	} else if (cls == CLASS_MOUSE) {
		if (attached > 0)
			announce_mouse(dev);
	}

	dev->attached |= cls;
}

static int collection_has_relative(device_t *dev, struct hidd_collection *collection,
				   int depth)
{
	struct hidd_collection **children;
	struct hidd_report_instance *report;
	hidd_report_props_t *props;
	uint16_t nchildren, nprops = 0, len;
	int i, j, found = 0;

	(void)dev;
	if (depth > MAX_TREE_DEPTH)
		return 0;
	for (i = 0; hidd_get_report_instance(collection, i, HID_INPUT_REPORT,
					     &report) == EOK && !found; ++i) {
		if (hidd_get_num_props(report, &nprops) != EOK || !nprops)
			continue;
		props = (hidd_report_props_t *)calloc(nprops, sizeof(*props));
		if (!props)
			continue;
		len = nprops * sizeof(*props);
		if (hidd_get_report_props(report, props, &len) == EOK) {
			for (j = 0; j < nprops; ++j) {
				if (props[j].data_properties & HIDD_DATA_RELATIVE) {
					found = 1;
					break;
				}
			}
		}
		free(props);
	}
	if (!found && hidd_get_collections(NULL, collection, &children,
					   &nchildren) == EOK) {
		struct hidd_collection **kids =
			calloc(nchildren ? nchildren : 1, sizeof(*kids));
		if (kids) {
			memcpy(kids, children, nchildren * sizeof(*kids));
			for (i = 0; i < nchildren && !found; ++i)
				if (kids[i])
					found = collection_has_relative(dev, kids[i],
									depth + 1);
			free(kids);
		}
	}
	return found;
}

static void attach_device(device_t *dev)
{
	uint16_t page, usage, i;

	for (i = 0; i < dev->nroots; ++i) {
		if (!dev->roots[i])
			continue;
		if (hidd_collection_usage(dev->roots[i], &page, &usage) != EOK)
			continue;
		if (page != HIDD_PAGE_DESKTOP)
			continue;
		if (usage == HIDD_USAGE_JOYSTICK || usage == HIDD_USAGE_GAMEPAD) {
			attach_class(dev, dev->roots[i], CLASS_JOY);
		} else if (usage == HIDD_USAGE_KEYBOARD) {
			attach_class(dev, dev->roots[i], CLASS_KBD);
		} else if (usage == HIDD_USAGE_POINTER || usage == HIDD_USAGE_MOUSE) {
			if (collection_has_relative(dev, dev->roots[i], 0))
				attach_class(dev, dev->roots[i], CLASS_MOUSE);
		}
	}
}

/* ------------------------------------------------------------------ */
/* report handling                                                    */
/* ------------------------------------------------------------------ */

static int emit_abs_if_changed(device_t *dev, uint32_t code, int32_t value)
{
	if (code > S3INPUT_ABS_MAX || !dev->s3input_joy)
		return 0;
	if (dev->abs_sent[code] && dev->sent_abs[code] == value)
		return 0;
	dev->sent_abs[code] = value;
	dev->abs_sent[code] = 1;
	s3input_post_abs(dev->s3input_joy, code, value);
	return 1;
}

static void hat_to_xy(const axis_desc_t *hat, uint32_t raw,
		      int32_t *x, int32_t *y)
{
	int32_t h;

	*x = 0;
	*y = 0;
	h = (int32_t)field_raw(raw, hat);

	if (hat->minimum >= 1 && hat->maximum <= 8) {
		if (h < 1 || h > 8)
			return;
	} else if (hat->minimum <= 0 && hat->maximum <= 7) {
		if (h < 0 || h > 7)
			return;
		h += 1;
	} else if (hat->minimum <= 0 && hat->maximum == 8) {
		if (h < 1 || h > 8)
			return;
	} else {
		return;
	}

	/* Standard HID hat: 1=up, 2=up-right, ... 8=up-left. */
	switch (h) {
	case 1: *y = -1; break;
	case 2: *x = 1; *y = -1; break;
	case 3: *x = 1; break;
	case 4: *x = 1; *y = 1; break;
	case 5: *y = 1; break;
	case 6: *x = -1; *y = 1; break;
	case 7: *x = -1; break;
	case 8: *x = -1; *y = -1; break;
	default: break;
	}
}

static void handle_joystick(device_t *dev, report_t *rep, void *report_data)
{
	uint8_t seen_buttons[65];
	uint32_t raw;
	int changed = 0;
	int slot, i;

	if (!dev->s3input_joy || !rep->relevant)
		return;

	for (slot = 0; slot < HID_AXES; ++slot) {
		if (!rep->axis[slot].bits)
			continue;
		if (hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
					 HIDD_USAGE_X + slot, report_data,
					 &raw) == EOK) {
			int32_t value = field_value(raw, &rep->axis[slot]);
			if (emit_abs_if_changed(dev, (uint32_t)slot, value))
				changed = 1;
		}
	}

	if (rep->brake.bits &&
	    hidd_get_usage_value(rep->instance, NULL, HID_PAGE_SIMULATION,
				 HID_USAGE_SIM_BRAKE, report_data, &raw) == EOK) {
		int32_t value = field_value(raw, &rep->brake);
		if (emit_abs_if_changed(dev, S3INPUT_ABS_BRAKE, value))
			changed = 1;
	}
	if (rep->accel.bits &&
	    hidd_get_usage_value(rep->instance, NULL, HID_PAGE_SIMULATION,
				 HID_USAGE_SIM_ACCELERATOR, report_data, &raw) == EOK) {
		int32_t value = field_value(raw, &rep->accel);
		if (emit_abs_if_changed(dev, S3INPUT_ABS_GAS, value))
			changed = 1;
	}

	if (rep->hat.bits &&
	    hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
				 HIDD_USAGE_HAT_SWITCH, report_data, &raw) == EOK) {
		int32_t hx, hy;
		hat_to_xy(&rep->hat, raw, &hx, &hy);
		if (emit_abs_if_changed(dev, S3INPUT_ABS_HAT0X, hx))
			changed = 1;
		if (emit_abs_if_changed(dev, S3INPUT_ABS_HAT0Y, hy))
			changed = 1;
	}

	if (rep->has_buttons && rep->nbuttons) {
		uint16_t usages[64];
		uint16_t n = 64;

		memset(seen_buttons, 0, sizeof(seen_buttons));
		if (hidd_get_buttons(rep->instance, rep->collection,
				     HIDD_PAGE_BUTTONS, report_data,
				     usages, &n) == EOK) {
			for (i = 0; i < (int)n && i < 64; ++i) {
				if (usages[i] >= 1 && usages[i] <= rep->nbuttons)
					seen_buttons[usages[i]] = 1;
			}
		}
		for (i = 1; i <= rep->nbuttons; ++i) {
			uint8_t state = seen_buttons[i] ? 1 : 0;
			uint32_t code = rep->button_codes[i - 1];

			if (!code || rep->button_state[i - 1] == state)
				continue;
			rep->button_state[i - 1] = state;
			s3input_post_key(dev->s3input_joy, code, state);
			changed = 1;
		}
	}

	if (changed)
		s3input_post_syn(dev->s3input_joy, S3INPUT_SYN_REPORT);
}

static int usage_in_list(const uint16_t *list, uint16_t n, uint16_t usage)
{
	uint16_t i;

	for (i = 0; i < n; ++i)
		if (list[i] == usage)
			return 1;
	return 0;
}

static int key_usage_contains(const uint16_t *list, uint16_t n,
			      uint16_t usage)
{
	return usage_in_list(list, n, usage);
}

static void handle_keyboard(device_t *dev, report_t *rep, void *report_data)
{
	uint16_t current[MAX_KEYS];
	uint16_t pressed[MAX_KEYS];
	uint16_t released[MAX_KEYS];
	uint16_t ncurrent = MAX_KEYS;
	uint16_t npressed = 0, nreleased = 0;
	uint16_t i;
	int changed = 0;

	if (!dev->s3input_kbd || !rep->has_buttons)
		return;
	if (hidd_get_buttons(rep->instance, rep->collection,
			     HIDD_PAGE_KEYBOARD, report_data, current,
			     &ncurrent) != EOK)
		return;

	for (i = 0; i < ncurrent; ++i) {
		if (current[i] == 0x32)
			current[i] = 0x31;
		if (current[i] == 0)
			continue;
		if (!key_usage_contains(dev->keys, dev->nkeys, current[i]))
			pressed[npressed++] = current[i];
	}
	for (i = 0; i < dev->nkeys; ++i) {
		if (dev->keys[i] == 0)
			continue;
		if (!usage_in_list(current, ncurrent, dev->keys[i]))
			released[nreleased++] = dev->keys[i];
	}

	for (i = 0; i < npressed; ++i) {
		uint16_t code = hid_keyboard[pressed[i] & 0xff];
		if (code && code != S3INPUT_KEY_UNKNOWN) {
			s3input_post_key(dev->s3input_kbd, code, 1);
			changed = 1;
		}
	}
	for (i = 0; i < nreleased; ++i) {
		uint16_t code = hid_keyboard[released[i] & 0xff];
		if (code && code != S3INPUT_KEY_UNKNOWN) {
			s3input_post_key(dev->s3input_kbd, code, 0);
			changed = 1;
		}
	}
	if (changed)
		s3input_post_syn(dev->s3input_kbd, S3INPUT_SYN_REPORT);

	if (ncurrent > MAX_KEYS)
		ncurrent = MAX_KEYS;
	memcpy(dev->keys, current, ncurrent * sizeof(current[0]));
	dev->nkeys = ncurrent;
}

static void handle_mouse(device_t *dev, report_t *rep, void *report_data)
{
	uint8_t seen_buttons[65];
	uint32_t raw;
	int changed = 0;
	int i;

	if (!dev->s3input_mouse || !rep->relevant)
		return;

	if (rep->x.bits &&
	    hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
				 HIDD_USAGE_X, report_data, &raw) == EOK) {
		int32_t v = field_value(raw, &rep->x);
		if (v) {
			s3input_post_rel(dev->s3input_mouse, S3INPUT_REL_X, v);
			changed = 1;
		}
	}
	if (rep->y.bits &&
	    hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
				 HIDD_USAGE_Y, report_data, &raw) == EOK) {
		int32_t v = field_value(raw, &rep->y);
		if (v) {
			s3input_post_rel(dev->s3input_mouse, S3INPUT_REL_Y, v);
			changed = 1;
		}
	}
	if (rep->wheel.bits &&
	    (hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
				  HIDD_USAGE_WHEEL, report_data, &raw) == EOK ||
	     hidd_get_usage_value(rep->instance, NULL, HIDD_PAGE_DESKTOP,
				  HIDD_USAGE_Z, report_data, &raw) == EOK)) {
		int32_t v = field_value(raw, &rep->wheel);
		if (v) {
			s3input_post_rel(dev->s3input_mouse, S3INPUT_REL_WHEEL, v);
			changed = 1;
		}
	}

	if (rep->has_buttons && rep->nbuttons) {
		uint16_t usages[MOUSE_BUTTON_MAX];
		uint16_t n = MOUSE_BUTTON_MAX;

		memset(seen_buttons, 0, sizeof(seen_buttons));
		if (hidd_get_buttons(rep->instance, rep->collection,
				     HIDD_PAGE_BUTTONS, report_data,
				     usages, &n) == EOK) {
			for (i = 0; i < (int)n && i < MOUSE_BUTTON_MAX; ++i) {
				if (usages[i] >= 1 && usages[i] <= rep->nbuttons)
					seen_buttons[usages[i]] = 1;
			}
		}
		for (i = 1; i <= rep->nbuttons; ++i) {
			uint8_t state = seen_buttons[i] ? 1 : 0;
			uint32_t code = rep->button_codes[i - 1];

			if (!code || rep->button_state[i - 1] == state)
				continue;
			rep->button_state[i - 1] = state;
			s3input_post_key(dev->s3input_mouse, code, state);
			changed = 1;
		}
	}
	if (changed)
		s3input_post_syn(dev->s3input_mouse, S3INPUT_SYN_REPORT);
}

/* ------------------------------------------------------------------ */
/* HID server callbacks                                               */
/* ------------------------------------------------------------------ */

static void hid_insertion(struct hidd_connection *connection,
			  hidd_device_instance_t *instance)
{
	device_t *dev;
	uint16_t nroots = 0;

	hidd_set_protocol(connection, instance, HID_PROTOCOL_REPORT);

	pthread_mutex_lock(&g_lock);
	TAILQ_FOREACH(dev, &g_devices, link) {
		if (dev->devno == instance->devno) {
			pthread_mutex_unlock(&g_lock);
			return;
		}
	}

	dev = (device_t *)calloc(1, sizeof(*dev));
	if (!dev) {
		pthread_mutex_unlock(&g_lock);
		return;
	}

	dev->instance = instance;
	dev->conn = connection;
	dev->devno = instance->devno;
	dev->vendor_id = instance->device_ident.vendor_id;
	dev->product_id = instance->device_ident.product_id;
	dev->version = 0;
	TAILQ_INIT(&dev->reports);

	{
		struct hidd_collection **tmp = NULL;
		if (hidd_get_collections(instance, NULL, &tmp, &nroots) != EOK ||
		    !tmp || !nroots) {
			free(dev);
			pthread_mutex_unlock(&g_lock);
			return;
		}
		dev->roots = calloc(nroots, sizeof(*dev->roots));
		if (!dev->roots) {
			free(dev);
			pthread_mutex_unlock(&g_lock);
			return;
		}
		memcpy(dev->roots, tmp, nroots * sizeof(*dev->roots));
		dev->nroots = nroots;
	}

	s3input_log(g_input_context, S3INPUT_LOG_DEBUG,
		    "HID: device %u inserted (%04x:%04x)",
		    dev->devno, dev->vendor_id, dev->product_id);
	TAILQ_INSERT_TAIL(&g_devices, dev, link);
	attach_device(dev);
	pthread_mutex_unlock(&g_lock);
}

static void hid_removal(struct hidd_connection *connection,
			hidd_device_instance_t *instance)
{
	device_t *dev;

	pthread_mutex_lock(&g_lock);
	TAILQ_FOREACH(dev, &g_devices, link) {
		if (dev->devno == instance->devno)
			break;
	}
	if (!dev) {
		pthread_mutex_unlock(&g_lock);
		return;
	}
	if (dev->s3input_joy)
		s3input_device_destroy(dev->s3input_joy);
	if (dev->s3input_kbd)
		s3input_device_destroy(dev->s3input_kbd);
	if (dev->s3input_mouse)
		s3input_device_destroy(dev->s3input_mouse);
	TAILQ_REMOVE(&g_devices, dev, link);
	pthread_mutex_unlock(&g_lock);
	hidd_reports_detach(connection, instance);
	free(dev->roots);
	free(dev);
}

static void hid_report(struct hidd_connection *connection,
		       struct hidd_report *handle, void *report_data,
		       uint32_t report_len, uint32_t flags, void *user)
{
	report_t *rep = (report_t *)user;
	device_t *dev;

	(void)connection;
	(void)handle;
	(void)report_len;
	(void)flags;

	if (!rep || !rep->dev || !rep->relevant)
		return;
	pthread_mutex_lock(&g_lock);
	dev = rep->dev;
	switch (rep->cls) {
	case CLASS_JOY:
		handle_joystick(dev, rep, report_data);
		break;
	case CLASS_KBD:
		handle_keyboard(dev, rep, report_data);
		break;
	case CLASS_MOUSE:
		handle_mouse(dev, rep, report_data);
		break;
	default:
		break;
	}
	pthread_mutex_unlock(&g_lock);
}

static void hid_event(struct hidd_connection *connection,
		      hidd_device_instance_t *instance, uint16_t type)
{
	(void)connection;
	(void)instance;
	(void)type;
}

/* ------------------------------------------------------------------ */
/* public API                                                        */
/* ------------------------------------------------------------------ */

static int hid_connect(const char *path)
{
	hidd_connect_parm_t parm = { NULL, HID_VERSION, HIDD_VERSION, 0, 0, 0, 0,
				     HIDD_CONNECT_WAIT, { 0 } };
	hidd_funcs_t funcs = { _HIDDI_NFUNCS, hid_insertion, hid_removal,
			       hid_report, hid_event };
	hidd_device_ident_t interest = { HIDD_CONNECT_WILDCARD,
					 HIDD_CONNECT_WILDCARD,
					 HIDD_CONNECT_WILDCARD };
	int rc;

	if (g_conn)
		return EOK;
	parm.path = path;
	parm.funcs = &funcs;
	parm.device_ident = &interest;

	rc = hidd_connect(&parm, &g_conn);
	if (rc != EOK) {
		g_conn = NULL;
		s3input_log(g_input_context, S3INPUT_LOG_ERROR,
			    "HID: cannot connect to HID server: %s",
			    strerror(rc));
		return rc;
	}
	s3input_log(g_input_context, S3INPUT_LOG_INFO, "HID: connected to %s",
		    path ? path : "/dev/io-hid/");
	return EOK;
}

int s3input_hid_init(s3input_context_t *context)
{
	g_input_context = context;
	if (!g_ready) {
		TAILQ_INIT(&g_devices);
		g_conn = NULL;
		g_ready = 1;
	}
	if (hid_connect("/dev/io-hid/my-hid") != EOK)
		return -1;
	return 0;
}

void s3input_hid_quit(s3input_context_t *context)
{
	device_t *dev;

	(void)context;
	if (g_conn) {
		hidd_disconnect(g_conn);
		g_conn = NULL;
	}
	pthread_mutex_lock(&g_lock);
	while ((dev = TAILQ_FIRST(&g_devices)) != NULL) {
		TAILQ_REMOVE(&g_devices, dev, link);
		if (dev->s3input_joy)
			s3input_device_destroy(dev->s3input_joy);
		if (dev->s3input_kbd)
			s3input_device_destroy(dev->s3input_kbd);
		if (dev->s3input_mouse)
			s3input_device_destroy(dev->s3input_mouse);
		free(dev->roots);
		free(dev);
	}
	pthread_mutex_unlock(&g_lock);
	g_ready = 0;
	g_input_context = NULL;
}
