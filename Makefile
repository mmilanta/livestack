CXX ?= g++
CXXFLAGS ?= -O3 -Wall -Wextra -fopenmp
PKG_FLAGS := $(shell pkg-config --cflags --libs cfitsio libraw libjpeg)

all: astro_render

astro_render: astro_render.cpp
	$(CXX) $(CXXFLAGS) $< -o $@ $(PKG_FLAGS)

clean:
	rm -f astro_render

.PHONY: all clean
