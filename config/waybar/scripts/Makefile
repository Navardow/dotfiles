# Builds the waybar helpers (C++). setup.sh runs this; rerun `make` here after editing them.
CXX ?= g++
CXXFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter
CXXFLAGS += -std=c++20

POPUP = gtkmm-3.0 gtk-layer-shell-0
BINS = volume-popup spotify-popup bluetooth-menu notifications

all: $(BINS)

volume-popup: volume-popup.cpp popup.cpp popup.hpp
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags $(POPUP) libpulse-mainloop-glib) -o $@ volume-popup.cpp popup.cpp \
		$(shell pkg-config --libs $(POPUP) libpulse-mainloop-glib)

spotify-popup: spotify-popup.cpp popup.cpp popup.hpp
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags $(POPUP) playerctl libcurl) -o $@ spotify-popup.cpp popup.cpp \
		$(shell pkg-config --libs $(POPUP) playerctl libcurl)

bluetooth-menu: bluetooth-menu.cpp fuzzel.hpp
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags gio-2.0) -o $@ $< $(shell pkg-config --libs gio-2.0)

notifications: notifications.cpp fuzzel.hpp
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags gio-unix-2.0) -o $@ $< $(shell pkg-config --libs gio-unix-2.0)

clean:
	rm -f $(BINS)

.PHONY: all clean
