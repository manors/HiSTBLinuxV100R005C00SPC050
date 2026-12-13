CC ?= gcc
PKG_CONFIG ?= pkg-config

CFLAGS = -O2 -Wall -Wextra -Wno-unused-parameter -fPIC \
         $(shell $(PKG_CONFIG) --cflags xorg-server xproto pixman-1) \
         -I/usr/local/include/hisi
LDFLAGS = -shared -L/usr/lib -lhi_common -lhi_msp

TARGET = hifb_drv.so
OBJS = hifb_drv.o

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

install: $(TARGET)
	install -D -m 0755 $(TARGET) /usr/lib/xorg/modules/drivers/$(TARGET)

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all install clean
