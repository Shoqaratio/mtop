CC      ?= clang
CFLAGS  := -O2 -Wall -Wextra -std=c11 -D_DARWIN_C_SOURCE
LDFLAGS := -lncurses -framework CoreFoundation -framework IOKit -lm

SRCS    := src/main.c src/sensors.c src/sysinfo.c src/ui.c
OBJS    := $(SRCS:.c=.o)
TARGET  := mtop
PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin

.PHONY: all install clean

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

src/%.o: src/%.c src/mtop.h
	$(CC) $(CFLAGS) -c -o $@ $<

install: $(TARGET)
	mkdir -p $(DESTDIR)$(BINDIR)
	install -m 755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)

clean:
	rm -f $(OBJS) $(TARGET)
