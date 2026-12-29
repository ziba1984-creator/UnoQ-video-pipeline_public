# Native build:              make
# Fully static build:        make static
# NI Linux RT cross build:   make CC=x86_64-nilrt-linux-gcc SYSROOT=/path/to/sysroot
# Windows build (mingw-w64): make win
CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11 -pedantic
SYSROOT ?=
ifneq ($(SYSROOT),)
CFLAGS  += --sysroot=$(SYSROOT)
LDFLAGS += --sysroot=$(SYSROOT)
endif

all: uvc_capture dummy_daq

uvc_capture: uvc_capture.c capture_common.h
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

dummy_daq: dummy_daq.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) -lm

static: uvc_capture.c dummy_daq.c capture_common.h
	$(CC) $(CFLAGS) -static -o uvc_capture uvc_capture.c $(LDFLAGS)
	$(CC) $(CFLAGS) -static -o dummy_daq dummy_daq.c $(LDFLAGS) -lm

WINCC ?= x86_64-w64-mingw32-gcc
WINCFLAGS ?= -O2 -Wall -Wextra -std=c11 -static
win: uvc_capture_win.exe dummy_daq.exe
uvc_capture_win.exe: uvc_capture_win.c capture_common.h
	$(WINCC) $(WINCFLAGS) -o $@ $< \
		-lmfreadwrite -lmfplat -lmf -lmfuuid -lole32 -luuid
dummy_daq.exe: dummy_daq.c
	$(WINCC) $(WINCFLAGS) -o $@ $< -lwinmm

clean:
	rm -f uvc_capture dummy_daq uvc_capture_win.exe dummy_daq.exe

.PHONY: all static win clean
