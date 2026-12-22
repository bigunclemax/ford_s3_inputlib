# libs3input

Low-level input transport abstraction for QNX 6.5 (ARMv7).

`s3input` owns the QNX input transports and exposes one C API and one event
queue:

- HID gamepads, keyboards and mice through the `my-hid` HID server
  (`libhiddi`);
- Xbox 360 (XInput) and Xbox One/Series (GIP) through `libusbdi`;
- touch through the `/HMI_SERVICE` POSIX message queue.

The library follows the Linux `hid-input`/evdev model: backends translate
transport reports into semantic input events (`EV_ABS`, `EV_KEY`, `EV_REL`,
`EV_SYN`) using Linux `input-event-codes.h` values.  Consumers apply their
own device mapping tables on top.

## Architecture

```text
        backends (transport threads / callbacks)
    HID (libhiddi)   USB XInput/GIP (libusbdi)   HMI touch (mq)
          │                    │                       │
          └──────────── translate reports ─────────────┘
                         semantic EV_* events
                                │
                                ▼
                core context: device registry + ring queue
                       (s3input_get_event)
                                │
                                ▼
                    consumer process
                    maps events to its own input abstraction
```

- `s3input_core.c` owns the context, device table (immutable device info and
  capabilities, `absinfo`, key/axis state), output operations and the single
  event queue.  Backends run their own reader threads/callbacks and post
  events into that queue.
- `s3input_hid.c` is the generic HID translator (HID usages → semantic
  codes).  Device-specific descriptor/report quirks belong to the io-hid
  provider; this backend sees canonical HID.
- `s3input_usb.c` speaks XInput/GIP over `libusbdi` directly and emits the
  same semantic codes.
- `s3input_touch.c` reads `/HMI_SERVICE` packets and emits multi-touch type B
  events.
- Consumers receive `DEVICE_ADDED/REMOVED` and `EV_*` events from one queue;
  output (currently only `FF_RUMBLE`) is dispatched through per-device ops.

## Layout

```text
include/s3input.h          public API (context, devices, events, rumble)
include/s3input_codes.h    Linux-compatible EV/ABS/REL/BTN/KEY code values
src/s3input_core.c         context, queue, device registry, capabilities
src/s3input_hid.c          my-hid / hiddi backend (HID -> semantic events)
src/s3input_usb.c          XInput/GIP USB backend (Xbox 360/One/Series)
src/s3input_touch.c        /HMI_SERVICE touch backend (multi-touch type B)
src/s3input_internal.h     private backend/device definitions
```

Device handles are opaque; `s3input_device_get_id()` is for logs/UI only.
Device info includes VID/PID/version, type, transport, name, `phys` and
`uniq`.

## Event model

One transport report becomes a group of events closed by `EV_SYN` /
`SYN_REPORT`:

```text
EV_ABS  ABS_X          <value>
EV_ABS  ABS_Y          <value>
EV_ABS  ABS_RX         <value>
EV_ABS  ABS_RY         <value>
EV_ABS  ABS_Z          <value>   (left trigger)
EV_ABS  ABS_RZ         <value>   (right trigger)
EV_ABS  ABS_HAT0X      0         (-1/0/1)
EV_ABS  ABS_HAT0Y      0         (-1/0/1)
EV_KEY  BTN_SOUTH      1
EV_SYN  SYN_REPORT     0
```

- gamepads use `ABS_*`, `BTN_*` and `ABS_HAT0X/Y` for D-pad;
- keyboards use `KEY_*`;
- mice use `REL_*` (`REL_X/Y/WHEEL`) and `BTN_LEFT/RIGHT/MIDDLE/...`;
- touch uses multi-touch type B: `ABS_MT_SLOT`, `ABS_MT_TRACKING_ID`,
  `ABS_MT_POSITION_X/Y`, `ABS_MT_PRESSURE`, `BTN_TOUCH`.

Capabilities are exposed as evdev-style bitmaps (`evbits`, `keybits`,
`absbits`, `relbits`, `ffbits`) and axes have `s3input_absinfo_t`
(`minimum/maximum/fuzz/flat/resolution`).  `s3input_get_event()` returns
1 for an event, 0 on timeout and -1 on error.

## Rumble

The public API is limited to Linux evdev-like `FF_RUMBLE`:

```c
s3input_set_rumble(ctx, dev, strong, weak, duration_ms);
s3input_stop_rumble(ctx, dev);
```

Trigger rumble and LED control are not part of v1.

## Build

Requirements:

- QNX Neutrino 6.5 (or later) ARMv7 cross compiler;
- QNX libraries `libhiddi`, `libusbdi` and `libmq.so.1` reachable through the
  compiler sysroot or supplied via `QNX_LIBS` / `QNX_SDP`.

No toolchain or workspace paths are hard-coded; pass them on the command
line or environment:

```sh
# any QNX cross compiler
make CC=/opt/qnx650/host/linux/x86/usr/bin/arm-nto-qnx6.5.0eabi-gcc

# or a cross-compiler prefix
make CROSS_COMPILE=arm-nto-qnx6.5.0eabi-

# add QNX SDP / extra library paths when they are not in the sysroot
make CC=/path/to/arm-to-qnx-gcc \
     QNX_SDP=/opt/qnx650 \
     QNX_LIBS=/path/to/qnx-libs

# install to a staging root (default PREFIX=/usr/local)
make install DESTDIR=$STAGE PREFIX=/usr
```

Useful variables:

- `CC` or `CROSS_COMPILE` / `CROSS_CC` — compiler selection;
- `QNX_SDP` — optional QNX SDP root, adds `-L$(QNX_SDP)/usr/lib`;
- `QNX_LIBS` — optional extra library directory, adds `-L$(QNX_LIBS)`;
- `PREFIX`, `LIBDIR`, `INCLUDEDIR`, `DESTDIR` — install locations;
- `LDLIBS` — override the QNX link libraries if needed.

The build creates `libs3input.so.1.0.0`, `libs3input.so.1` and
`libs3input.so`. The SONAME is `libs3input.so.1`.

Dependencies:

```text
libhiddi.so.1   HID server client
libusbdi.so.2   USB class driver client
libmq.so.1      POSIX message queues (/HMI_SERVICE)
libc.so.3
```

Consumers link with `-ls3input` and must also make the three QNX libraries
available on the link line if their linker requires resolving
`libs3input`'s imports.

## Notes

- `s3input` is a per-process library. Each process opens its own HID client,
  GIP client and `/HMI_SERVICE` reader; it does not make those transports
  shared between processes.
- Rumble (`FF_RUMBLE` only) is implemented for XInput (8-byte packet), GIP
  (`0x09` packet) and Sony HID output reports (PS4 `0x05`, PS5 `0x02`).
  Trigger rumble and LED are intentionally not exposed in v1.
- Debug logs use the `S3INPUT:` prefix through the log callback; the
  consumer decides how to route them.
