CXX ?= g++
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
  OMP_FLAGS :=
else
  OMP_FLAGS := -fopenmp
endif

CXXFLAGS ?= -O3 -std=c++17 -Wall -Wextra $(OMP_FLAGS)
PKG_FLAGS := $(shell pkg-config --cflags --libs cfitsio libraw libjpeg)
QT_FLAGS  := $(shell pkg-config --cflags --libs Qt6Widgets)

all: astro_render livestack-view

astro_render: astro_render.cpp
	$(CXX) $(CXXFLAGS) $< -o $@ $(PKG_FLAGS)

livestack-view: viewer.cpp
	$(CXX) -O2 -std=c++17 -Wall -Wextra -fPIC $< -o $@ $(QT_FLAGS)

clean:
	rm -f astro_render livestack-view

.PHONY: all clean
