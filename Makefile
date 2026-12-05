CXX       := g++
CXXFLAGS  := -std=c++20 -Wall -Wextra -O2 -Iinclude
PKGS      := glib-2.0 libsoup-3.0 json-glib-1.0 gstreamer-1.0 gstreamer-sdp-1.0 gstreamer-webrtc-1.0
CXXFLAGS  += $(shell pkg-config --cflags $(PKGS))
LDLIBS    := $(shell pkg-config --libs $(PKGS))
SRC_DIR   := src
BUILD_DIR := build
TARGET    := simple-audio-streamer

SRCS := $(wildcard $(SRC_DIR)/*.cpp)
OBJS := $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(SRCS))

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf $(BUILD_DIR)

.PHONY: all clean

