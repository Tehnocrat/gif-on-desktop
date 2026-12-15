# gifdesktop — minimal Wayland layer-shell image/GIF overlay + Qt tray panel
# build deps: cc, g++, pkg-config, wayland-client, wayland-scanner,
#             Qt6 Widgets/Core/Gui/DBus development files

CC      ?= cc
CXX     ?= g++
CFLAGS  ?= -O2 -Wall -Wextra
CXXFLAGS ?= -O2 -Wall -Wextra -fPIC -std=c++17
WL_CFLAGS := $(shell pkg-config --cflags wayland-client)
WL_LIBS   := $(shell pkg-config --libs wayland-client)
QT_CFLAGS := $(shell pkg-config --cflags Qt6Widgets Qt6Gui Qt6Core Qt6DBus)
QT_LIBS   := $(shell pkg-config --libs Qt6Widgets Qt6Gui Qt6Core Qt6DBus)

PROTO_XML := vendor/wlr-layer-shell-unstable-v1.xml
PROTO_H   := build/wlr-layer-shell-unstable-v1-client-protocol.h
PROTO_C   := build/wlr-layer-shell-unstable-v1-protocol.c

all: gifdesktop gifdesktop.desktop

build:
	@mkdir -p build

$(PROTO_H): $(PROTO_XML) | build
	wayland-scanner client-header $< $@
	# 'namespace' is a C++ keyword; rename the arg in the generated header
	sed -i 's/\bnamespace\b/namespace_/g' $@

$(PROTO_C): $(PROTO_XML) | build
	wayland-scanner private-code $< $@

build/protocol.o: $(PROTO_C) $(PROTO_H) | build
	$(CC) $(CFLAGS) $(WL_CFLAGS) -Ibuild -c $< -o $@

build/overlay.o: src/overlay.cpp $(PROTO_H) vendor/stb_image.h | build
	$(CXX) $(CXXFLAGS) $(WL_CFLAGS) -Ibuild -c $< -o $@

build/main.o: src/main.cpp | build
	$(CXX) $(CXXFLAGS) $(QT_CFLAGS) -c $< -o $@

gifdesktop: build/main.o build/overlay.o build/protocol.o
	$(CXX) $(CXXFLAGS) -o $@ $^ $(QT_LIBS) $(WL_LIBS) -lm

gifdesktop.desktop: packaging/gifdesktop.desktop.in
	sed -e 's|@EXEC@|$(abspath gifdesktop)|' \
	    -e 's|@ICON@|$(abspath icon.svg)|' $< > $@
	chmod +x $@

install: gifdesktop gifdesktop.desktop
	install -Dm755 gifdesktop ~/.local/bin/gifdesktop
	install -Dm644 icon.svg ~/.local/share/icons/hicolor/scalable/apps/gifdesktop.svg
	install -Dm644 gifdesktop.desktop ~/.local/share/applications/gifdesktop.desktop

clean:
	rm -rf build gifdesktop gifdesktop.desktop

.PHONY: all install clean
