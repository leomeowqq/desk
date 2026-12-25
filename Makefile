# desk - widgets on the Wayland desktop
PREFIX ?= /usr/local
CC     ?= cc
PKG_CONFIG ?= pkg-config
WAYLAND_SCANNER ?= wayland-scanner
PKGS    = wayland-client wayland-cursor cairo pangocairo xkbcommon
WLR     = $(shell $(PKG_CONFIG) --variable=pkgdatadir wlr-protocols)
PROTO   = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
LAYER   = $(WLR)/unstable/wlr-layer-shell-unstable-v1.xml
XSHELL  = $(PROTO)/stable/xdg-shell/xdg-shell.xml
GEN     = wlr-layer-shell-unstable-v1-client-protocol.h wlr-layer-shell-unstable-v1-protocol.c \
          xdg-shell-client-protocol.h xdg-shell-protocol.c
CFLAGS ?= -O2
CFLAGS += -std=c99 -Wall -Wextra $(shell $(PKG_CONFIG) --cflags $(PKGS))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PKGS))

all: desk

config.h:
	cp config.def.h $@

wlr-layer-shell-unstable-v1-client-protocol.h:
	$(WAYLAND_SCANNER) client-header $(LAYER) $@

wlr-layer-shell-unstable-v1-protocol.c:
	$(WAYLAND_SCANNER) private-code $(LAYER) $@

xdg-shell-client-protocol.h:
	$(WAYLAND_SCANNER) client-header $(XSHELL) $@

xdg-shell-protocol.c:
	$(WAYLAND_SCANNER) private-code $(XSHELL) $@

desk: desk.c config.h $(GEN)
	$(CC) $(CFLAGS) -o $@ desk.c $(filter %.c,$(GEN)) $(LDFLAGS) $(LDLIBS)

install: desk
	install -Dm755 desk $(DESTDIR)$(PREFIX)/bin/desk

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/desk

clean:
	rm -f desk $(GEN)

.PHONY: all install uninstall clean
