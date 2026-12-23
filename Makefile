CXX ?= g++
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
  OMP_FLAGS :=
else
  OMP_FLAGS := -fopenmp
endif

CXXFLAGS ?= -O3 -Wall -Wextra $(OMP_FLAGS)
PKG_FLAGS := $(shell pkg-config --cflags --libs cfitsio libraw libjpeg)

all: astro_render

astro_render: astro_render.cpp
	$(CXX) $(CXXFLAGS) $< -o $@ $(PKG_FLAGS)

clean:
	rm -f astro_render

.PHONY: all clean
