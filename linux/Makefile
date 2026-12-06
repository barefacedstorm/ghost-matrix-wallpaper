CC ?= gcc
CFLAGS ?= -O3 -Wall -Wextra
WAYLAND_SCANNER ?= wayland-scanner
XDG_SHELL_XML ?= /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
PKG_CFLAGS := $(shell pkg-config --cflags wayland-client cairo pangocairo)
PKG_LIBS   := $(shell pkg-config --libs wayland-client cairo pangocairo) -lm

TARGET := matrix-wallpaper
GEN_FILES := xdg-shell-client-protocol.h xdg-shell-protocol.c \
             wlr-layer-shell-unstable-v1-client-protocol.h wlr-layer-shell-unstable-v1-protocol.c

.PHONY: all clean

all: $(TARGET)

xdg-shell-client-protocol.h: $(XDG_SHELL_XML)
	$(WAYLAND_SCANNER) client-header $< $@

xdg-shell-protocol.c: $(XDG_SHELL_XML)
	$(WAYLAND_SCANNER) private-code $< $@

wlr-layer-shell-unstable-v1-client-protocol.h: wlr-layer-shell-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

wlr-layer-shell-unstable-v1-protocol.c: wlr-layer-shell-unstable-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

$(TARGET): matrix-wallpaper.c matrix-faces.h $(GEN_FILES)
	$(CC) $(CFLAGS) matrix-wallpaper.c xdg-shell-protocol.c wlr-layer-shell-unstable-v1-protocol.c \
		-o $@ $(PKG_CFLAGS) $(PKG_LIBS)

clean:
	rm -f $(TARGET) $(GEN_FILES)
