CXXFLAGS ?= -O2
CXXFLAGS += -shared -fPIC -std=c++2b -Wno-c++11-narrowing
INCLUDES = `pkg-config --cflags glesv2 pixman-1 libdrm hyprland libinput libudev wayland-server xkbcommon`
EXTRA_FLAGS = $(if $(filter g++,$(CXX)),--no-gnu-unique,)
all: hypr-liquidglass.so
hypr-liquidglass.so: main.cpp
	$(CXX) $(CXXFLAGS) $(EXTRA_FLAGS) $(INCLUDES) $^ -o $@
clean:
	rm -f hypr-liquidglass.so
