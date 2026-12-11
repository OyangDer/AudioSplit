CXX := clang++
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter
OBJCXXFLAGS := $(CXXFLAGS) -fobjc-arc
FRAMEWORKS := -framework Cocoa -framework WebKit -framework CoreAudio -framework AudioToolbox -framework CoreFoundation -framework AVFoundation

BUILD_DIR := build
APP_BUNDLE := $(BUILD_DIR)/AudioSplit.app
APP_BIN := $(APP_BUNDLE)/Contents/MacOS/AudioSplit
APP_RES_UI := $(APP_BUNDLE)/Contents/Resources/ui

CORE_SRCS := \
	core/dsp_engine.cpp \
	core/preset_store.cpp \
	core/app_controller.cpp

MAC_SRCS := \
	platform/macos/macos_audio_backend.mm \
	platform/macos/room_calibrator.mm \
	platform/macos/main.mm

UI_FILES := ui/index.html ui/styles.css ui/app.js ui/logo.svg

.PHONY: all app test run clean

all: app

app: $(APP_BIN) platform/macos/Info.plist platform/macos/AppIcon.icns $(UI_FILES)
	@mkdir -p $(APP_RES_UI)
	@cp $(UI_FILES) $(APP_RES_UI)/
	@cp platform/macos/AppIcon.icns $(APP_BUNDLE)/Contents/Resources/AppIcon.icns
	@cp platform/macos/Info.plist $(APP_BUNDLE)/Contents/Info.plist
	@codesign --force --deep --sign - $(APP_BUNDLE)
	@touch $(APP_BUNDLE)
	@echo "✅ Built $(APP_BUNDLE)"

$(APP_BIN): $(CORE_SRCS) $(MAC_SRCS) core/types.h core/biquad.h core/dsp_engine.h core/preset_store.h core/app_controller.h platform/audio_backend.h platform/macos/macos_audio_backend.h platform/macos/room_calibrator.h
	@mkdir -p $(BUILD_DIR)/obj $(APP_BUNDLE)/Contents/MacOS
	$(CXX) $(CXXFLAGS) -c core/dsp_engine.cpp -o $(BUILD_DIR)/obj/dsp_engine.o
	$(CXX) $(CXXFLAGS) -c core/preset_store.cpp -o $(BUILD_DIR)/obj/preset_store.o
	$(CXX) $(CXXFLAGS) -c core/app_controller.cpp -o $(BUILD_DIR)/obj/app_controller.o
	$(CXX) $(OBJCXXFLAGS) -c platform/macos/macos_audio_backend.mm -o $(BUILD_DIR)/obj/macos_audio_backend.o
	$(CXX) $(OBJCXXFLAGS) -c platform/macos/room_calibrator.mm -o $(BUILD_DIR)/obj/room_calibrator.o
	$(CXX) $(OBJCXXFLAGS) -c platform/macos/main.mm -o $(BUILD_DIR)/obj/main.o
	$(CXX) $(BUILD_DIR)/obj/*.o $(FRAMEWORKS) -o $(APP_BIN)

test: $(BUILD_DIR)/test_dsp
	@$(BUILD_DIR)/test_dsp

$(BUILD_DIR)/test_dsp: tests/test_dsp.cpp core/dsp_engine.cpp core/preset_store.cpp core/biquad.h core/types.h core/dsp_engine.h core/preset_store.h
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) tests/test_dsp.cpp core/dsp_engine.cpp core/preset_store.cpp -o $(BUILD_DIR)/test_dsp

run: app
	@open $(APP_BUNDLE)

clean:
	rm -rf $(BUILD_DIR)
