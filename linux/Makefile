CC ?= gcc
CFLAGS ?= -O3 -Wall -Wextra
WAYLAND_SCANNER ?= wayland-scanner
XDG_SHELL_XML ?= /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml

BASE_PKGS := wayland-client cairo pangocairo
EGL_PKGS  := wayland-egl egl glesv2

# Auto-detect EGL + OpenGL ES 3 support (override with: make USE_EGL=0)
ifeq ($(origin USE_EGL), undefined)
  HAVE_EGL := $(shell pkg-config --exists $(EGL_PKGS) && echo 1 || echo 0)
else
  HAVE_EGL := $(USE_EGL)
endif

ifeq ($(HAVE_EGL), 1)
  EGL_CFLAGS := -DHAVE_EGL_GLES=1 $(shell pkg-config --cflags $(EGL_PKGS))
  EGL_LIBS   := $(shell pkg-config --libs $(EGL_PKGS))
else
  EGL_CFLAGS :=
  EGL_LIBS   :=
endif

PKG_CFLAGS := $(shell pkg-config --cflags $(BASE_PKGS)) $(EGL_CFLAGS) -pthread
PKG_LIBS   := $(shell pkg-config --libs $(BASE_PKGS)) $(EGL_LIBS) -pthread -lm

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
