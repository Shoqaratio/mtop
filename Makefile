CC        ?= clang
MINGW_CC  ?= x86_64-w64-mingw32-gcc

CFLAGS    := -O2 -Wall -Wextra -std=c11 -D_DARWIN_C_SOURCE
LDFLAGS   := -lncurses -framework CoreFoundation -framework IOKit -framework Cocoa -framework QuartzCore -lm

WIN_CFLAGS  := -O2 -Wall -Wextra -std=c11 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00
WIN_LDFLAGS := -static-libgcc -lpdh -liphlpapi -lpsapi -lole32 -loleaut32 -lwbemuuid -luuid -lgdi32 -lcomctl32 -lshell32 -luser32 -ladvapi32 -lm

MAC_SRCS    := src/main.c src/sensors.c src/sysinfo.c src/ui.c
MAC_OBJC    := src/gui.m
MAC_OBJS    := $(MAC_SRCS:.c=.o) $(MAC_OBJC:.m=.o)

WIN_SRCS    := src/main.c src/sensors_win.c src/sysinfo_win.c src/ui_win.c src/gui_win.c
WIN_OBJS    := $(WIN_SRCS:.c=.win.o)

PREFIX    ?= /usr/local
BINDIR    ?= $(PREFIX)/bin

ifeq ($(OS),Windows_NT)
  TARGET := mtop.exe
  CC := gcc
else
  TARGET := mtop
endif

.PHONY: all windows install clean

all: $(TARGET)

mtop: $(MAC_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

mtop.exe: $(WIN_OBJS)
ifeq ($(OS),Windows_NT)
	$(CC) $(WIN_CFLAGS) -o $@ $^ $(WIN_LDFLAGS)
else
	$(MINGW_CC) $(WIN_CFLAGS) -o $@ $^ $(WIN_LDFLAGS)
endif

windows: mtop.exe

src/%.o: src/%.c src/mtop.h
	$(CC) $(CFLAGS) -c -o $@ $<

src/%.o: src/%.m src/mtop.h
	$(CC) $(CFLAGS) -fobjc-arc -c -o $@ $<

src/%.win.o: src/%.c src/mtop.h
ifeq ($(OS),Windows_NT)
	$(CC) $(WIN_CFLAGS) -c -o $@ $<
else
	$(MINGW_CC) $(WIN_CFLAGS) -c -o $@ $<
endif

install: $(TARGET)
	mkdir -p $(DESTDIR)$(BINDIR)
	install -m 755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)

clean:
	rm -f $(MAC_OBJS) $(WIN_OBJS) mtop mtop.exe
