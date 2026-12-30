# Workspace Menu - Xfce panel plugin
#
#   make            build the plugin and the preview program
#   make preview    try the drop-down in a normal window, nothing installed
#   sudo make install / sudo make uninstall
#
# Building needs: libxfce4panel-2.0-dev libwnck-3-dev libxfconf-0-dev libgtk-3-dev
# Installing only copies two files, so it works without those packages.

MULTIARCH  := $(shell $(CC) -print-multiarch 2>/dev/null)
LIBDIR     ?= /usr/lib/$(MULTIARCH)
DATADIR    ?= /usr/share
PLUGIN_DIR  = $(DESTDIR)$(LIBDIR)/xfce4/panel/plugins
DESKTOP_DIR = $(DESTDIR)$(DATADIR)/xfce4/panel/plugins

CORE_PKGS   = gtk+-3.0 libwnck-3.0 libxfconf-0
PLUGIN_PKGS = $(CORE_PKGS) libxfce4panel-2.0

CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wno-deprecated-declarations

PLUGIN  = build/libworkspace-menu.so
PREVIEW = build/workspace-menu-preview

all: $(PLUGIN) $(PREVIEW)

$(PLUGIN): src/plugin.c src/workspace-menu.c src/workspace-menu.h
	@mkdir -p build
	$(CC) $(CFLAGS) -fPIC -shared $$(pkg-config --cflags $(PLUGIN_PKGS)) \
		src/plugin.c src/workspace-menu.c -o $@ \
		$(LDFLAGS) $$(pkg-config --libs $(PLUGIN_PKGS))

$(PREVIEW): src/preview.c src/workspace-menu.c src/workspace-menu.h
	@mkdir -p build
	$(CC) $(CFLAGS) $$(pkg-config --cflags $(CORE_PKGS)) \
		src/preview.c src/workspace-menu.c -o $@ \
		$(LDFLAGS) $$(pkg-config --libs $(CORE_PKGS))

preview: $(PREVIEW)
	./$(PREVIEW)

# Deliberately does not rebuild: root only copies what you already built.
install:
	@test -f $(PLUGIN) || { echo "Run 'make' first (as yourself, not root)."; exit 1; }
	install -D -m 644 $(PLUGIN) $(PLUGIN_DIR)/libworkspace-menu.so
	install -D -m 644 workspace-menu.desktop $(DESKTOP_DIR)/workspace-menu.desktop
	@echo "Installed. Add it with: xfce4-panel --add=workspace-menu"

uninstall:
	rm -f $(PLUGIN_DIR)/libworkspace-menu.so $(DESKTOP_DIR)/workspace-menu.desktop

clean:
	rm -rf build

.PHONY: all preview install uninstall clean
