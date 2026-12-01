CC        ?= clang
CFLAGS    := -O2 -Wall -Wextra -std=c11 -D_DARWIN_C_SOURCE
LDFLAGS   := -lncurses -framework CoreFoundation -framework IOKit -framework Cocoa -framework QuartzCore -lm

SRCS      := src/main.c src/sensors.c src/sysinfo.c src/ui.c
OBJC_SRCS := src/gui.m
OBJS      := $(SRCS:.c=.o) $(OBJC_SRCS:.m=.o)
TARGET    := mtop
PREFIX    ?= /usr/local
BINDIR    ?= $(PREFIX)/bin

.PHONY: all install clean

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

src/%.o: src/%.c src/mtop.h
	$(CC) $(CFLAGS) -c -o $@ $<

src/%.o: src/%.m src/mtop.h
	$(CC) $(CFLAGS) -fobjc-arc -c -o $@ $<

install: $(TARGET)
	mkdir -p $(DESTDIR)$(BINDIR)
	install -m 755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)

clean:
	rm -f $(OBJS) $(TARGET)
