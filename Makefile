ZIG ?= zig
CC ?= cc
PKG_CONFIG ?= pkg-config

PREFIX ?= /usr
FREERDP_ADDIN_DIR ?= $(PREFIX)/lib/freerdp3

BUILD_DIR := bin
LINUX_SRC := linux/flash_client.c
WIN_SRC := windows/flash_agent.c
LINUX_OUT := $(BUILD_DIR)/libflash-client.so
WIN_OUT := $(BUILD_DIR)/flash-agent.exe

FREERDP_CFLAGS := $(shell $(PKG_CONFIG) --cflags freerdp3 freerdp-client3 winpr3 sdl3)
FREERDP_LIBS := $(shell $(PKG_CONFIG) --libs freerdp3 freerdp-client3 winpr3 sdl3)

.PHONY: all linux windows install uninstall test clean

all: linux windows

linux: $(LINUX_OUT)

windows: $(WIN_OUT)

$(BUILD_DIR):
	mkdir -p $@

$(LINUX_OUT): $(LINUX_SRC) | $(BUILD_DIR)
	$(CC) -O2 -g -fPIC -shared -Wall -Wextra $(FREERDP_CFLAGS) -o $@ $< $(FREERDP_LIBS) -lpthread

$(WIN_OUT): $(WIN_SRC) | $(BUILD_DIR)
	$(ZIG) cc -target x86_64-windows-gnu -Wl,--subsystem,windows -O2 -Wall -Wextra -o $@ $< -luser32 -lwtsapi32 -ldwmapi
	rm -f $(WIN_OUT:.exe=.pdb)

install: $(LINUX_OUT)
	install -Dm755 $(LINUX_OUT) $(DESTDIR)$(FREERDP_ADDIN_DIR)/libflash-client.so

uninstall:
	rm -f $(DESTDIR)$(FREERDP_ADDIN_DIR)/libflash-client.so

$(BUILD_DIR)/mock_dvc_test: tests/mock_dvc_test.c $(LINUX_OUT) | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra $(FREERDP_CFLAGS) -o $@ $< $(FREERDP_LIBS) -ldl -lpthread

test: $(BUILD_DIR)/mock_dvc_test
	SDL_VIDEODRIVER=offscreen FLASH_BELL_SOUND=0 $(BUILD_DIR)/mock_dvc_test $(abspath $(LINUX_OUT))

clean:
	rm -rf $(BUILD_DIR)
