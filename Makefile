# libs3input - low-level QNX input backend
#
# Cross-compiles for QNX 6.5 (or any QNX target).  Toolchain and optional
# dependency paths are supplied by the caller:
#
#   make CC=/path/to/arm-nto-qnx6.5.0eabi-gcc
#   make CROSS_COMPILE=arm-nto-qnx6.5.0eabi-
#   make QNX_SDP=/opt/qnx650 QNX_LIBS=/path/to/qnx-libs
#   make install DESTDIR=$STAGE PREFIX=/usr

CC ?= cc
ifneq ($(CROSS_COMPILE),)
CC := $(CROSS_COMPILE)gcc
endif
ifneq ($(CROSS_CC),)
CC := $(CROSS_CC)
endif

PREFIX ?= /usr/local
LIBDIR ?= $(PREFIX)/lib
INCLUDEDIR ?= $(PREFIX)/include
DESTDIR ?=

QNX_SDP ?=
QNX_LIBS ?=

CFLAGS ?= -O2 -g -Wall -Wextra -fvisibility=hidden
CPPFLAGS += -Iinclude -Isrc -D_REENTRANT
LDFLAGS +=
ifneq ($(QNX_SDP),)
LDFLAGS += -L$(QNX_SDP)/usr/lib
endif
ifneq ($(QNX_LIBS),)
LDFLAGS += -L$(QNX_LIBS)
endif
LDLIBS ?= -lhiddi -l:libmq.so.1 -lusbdi

VERSION = 1.0.0
SONAME = libs3input.so.1
TARGET = libs3input.so.$(VERSION)
SOURCES = src/s3input_core.c src/s3input_hid.c \
          src/s3input_usb.c src/s3input_touch.c
OBJECTS = $(SOURCES:.c=.o)

.PHONY: all links install clean

all: $(TARGET) links

$(TARGET): $(OBJECTS)
	$(CC) -shared -Wl,-soname,$(SONAME) -o $@ $(OBJECTS) $(LDFLAGS) $(LDLIBS)

links: $(TARGET)
	ln -sf $(TARGET) $(SONAME)
	ln -sf $(SONAME) libs3input.so

%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -fPIC -c -o $@ $<

install: all
	mkdir -p $(DESTDIR)$(LIBDIR) $(DESTDIR)$(INCLUDEDIR)
	install -m 755 $(TARGET) $(DESTDIR)$(LIBDIR)/
	ln -sf $(TARGET) $(DESTDIR)$(LIBDIR)/$(SONAME)
	ln -sf $(SONAME) $(DESTDIR)$(LIBDIR)/libs3input.so
	install -m 644 include/s3input.h include/s3input_codes.h $(DESTDIR)$(INCLUDEDIR)/

clean:
	rm -f $(OBJECTS) $(TARGET) $(SONAME) libs3input.so
