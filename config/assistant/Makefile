# Builds the desktop assistant (C++). setup.sh runs this; rerun `make` here after editing it.
CXX ?= g++
CXXFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter
CXXFLAGS += -std=c++20
PKGS = gtkmm-3.0 gtk-layer-shell-0 json-glib-1.0

assistant: assistant.cpp
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags $(PKGS)) -o $@ $< $(shell pkg-config --libs $(PKGS))

clean:
	rm -f assistant

.PHONY: clean
