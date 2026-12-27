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

astro_render: astro_render.cpp astro_render.hpp
	$(CXX) $(CXXFLAGS) $< -o $@ $(PKG_FLAGS)

livestack-view: viewer.cpp
	$(CXX) -O2 -std=c++17 -Wall -Wextra -fPIC $< -o $@ $(QT_FLAGS)

OPENCV = $(shell pkg-config --exists opencv5 && echo opencv5 || echo opencv4)
CV_FLAGS = $(shell pkg-config --cflags --libs-only-L $(OPENCV)) -lopencv_core
native-stack: native_stack.cpp native_stack.hpp bayer.hpp alignment.hpp focus.hpp astro_render.cpp astro_render.hpp
	$(CXX) $(CXXFLAGS) -DASTRO_RENDER_LIBRARY native_stack.cpp astro_render.cpp -o $@ \
		$(PKG_FLAGS) $(CV_FLAGS)

test-native: tests/native_rotation.cpp native_stack.hpp bayer.hpp alignment.hpp focus.hpp astro_render.cpp astro_render.hpp
	$(CXX) $(CXXFLAGS) -I. -DASTRO_RENDER_LIBRARY $< astro_render.cpp -o native-rotation-test $(PKG_FLAGS) $(CV_FLAGS)
	./native-rotation-test

clean:
	rm -f astro_render livestack-view native-stack native-rotation-test

.PHONY: all clean test-native
