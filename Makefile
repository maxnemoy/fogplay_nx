# Based on the official switchbrew/switch-examples application template.
# Toolchain and libraries: official devkitPro distribution.
.SUFFIXES:
.DEFAULT_GOAL := all
NEEDS_TOOLCHAIN := $(if $(MAKECMDGOALS),$(filter-out clean distclean,$(MAKECMDGOALS)),all)
ifneq ($(strip $(NEEDS_TOOLCHAIN)),)
ifeq ($(strip $(DEVKITPRO)),)
$(error Set DEVKITPRO or run ./build.sh)
endif
include $(DEVKITPRO)/libnx/switch_rules
endif

APP_INFO := src/core/constants/app_info.hpp
APP_VERSION := $(shell sed -n 's/^\#define FOGPLAY_APP_VERSION "\([^"]*\)"/\1/p' $(APP_INFO))
APP_NAME := $(shell sed -n 's/^\#define FOGPLAY_APP_NAME "\([^"]*\)"/\1/p' $(APP_INFO))
APP_TITLE := $(APP_NAME) $(APP_VERSION)
APP_AUTHOR := $(shell sed -n 's/^\#define FOGPLAY_APP_AUTHOR "\([^"]*\)"/\1/p' $(APP_INFO))
TARGET := fogplay_nx
BUILD := build
OUTPUT := $(CURDIR)/dist/$(TARGET)
PORTLIBS := $(DEVKITPRO)/portlibs/switch
PC_ENV := PKG_CONFIG_LIBDIR=$(PORTLIBS)/lib/pkgconfig
PACKAGES := libcurl libxml-2.0 SDL2_ttf SDL2_image sdl2 libavcodec libavutil libswscale opus
RTC_PREFIX := $(CURDIR)/third_party/rtc/switch
MOONLIGHT_PREFIX := $(CURDIR)/third_party/moonlight/switch
FFMPEG_DIAG := $(CURDIR)/third_party/ffmpeg-diag/switch
ARCH := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
INCLUDE := -I$(CURDIR)/src -I$(CURDIR)/third_party -isystem $(RTC_PREFIX)/include -isystem $(DEVKITPRO)/libnx/include -DRTC_STATIC -DRTC_ENABLE_MEDIA=1 -DRTC_ENABLE_WEBSOCKET=1
INCLUDE += -idirafter $(MOONLIGHT_PREFIX)/include -I$(MOONLIGHT_PREFIX)/include/gamestream -I$(MOONLIGHT_PREFIX)/include/crypto
CFLAGS := -g -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections $(ARCH) -D__SWITCH__ $(INCLUDE) $(shell $(PC_ENV) pkg-config --cflags $(PACKAGES) 2>/dev/null)
# A common safe diagnostic baseline, then exactly one experimental change.
STAGE1_PROFILE ?= full
STAGE1_MASK_full := 255
STAGE1_MASK_control := 0
STAGE1_MASK_c1 := 1
STAGE1_MASK_c2 := 2
STAGE1_MASK_s5 := 4
STAGE1_MASK_p9 := 8
STAGE1_MASK_p10 := 16
STAGE1_MASK_s14 := 32
STAGE1_MASK_s10 := 64
STAGE1_MASK_p4 := 128
STAGE1_MASK_p4_legacy := 128
STAGE1_MASK_s16 := 256
ifeq ($(filter $(STAGE1_PROFILE),full control c1 c2 s5 p9 p10 s14 s10 p4 p4_legacy s16),)
$(error Invalid STAGE1_PROFILE: $(STAGE1_PROFILE))
endif
CFLAGS += -DFOGPLAY_STAGE1_FEATURE_MASK=$(STAGE1_MASK_$(STAGE1_PROFILE))
CFLAGS += -DFOGPLAY_MTS_CATCHUP_AGE_GUARD=$(if $(filter p4_legacy,$(STAGE1_PROFILE)),0,1)
MTS_MEDIA_WORKERS ?= 1
ifeq ($(filter $(MTS_MEDIA_WORKERS),0 1),)
$(error Invalid MTS_MEDIA_WORKERS: $(MTS_MEDIA_WORKERS))
endif
CFLAGS += -DFOGPLAY_MTS_MEDIA_WORKERS=$(MTS_MEDIA_WORKERS)
# Independent media-path switches; CPU reuse is covered by offline host variants.
MEDIA_NV12 ?= 0
MEDIA_CPU_POOL ?= 1
MEDIA_TEXTURES ?= 1
MEDIA_READY_DEPTH ?= 3
ifeq ($(filter $(MEDIA_NV12),0 1),)
$(error Invalid MEDIA_NV12: $(MEDIA_NV12))
endif
ifeq ($(filter $(MEDIA_CPU_POOL),0 1),)
$(error Invalid MEDIA_CPU_POOL: $(MEDIA_CPU_POOL))
endif
ifeq ($(filter $(MEDIA_TEXTURES),1 2),)
$(error Invalid MEDIA_TEXTURES: $(MEDIA_TEXTURES))
endif
ifeq ($(filter $(MEDIA_READY_DEPTH),1 3),)
$(error Invalid MEDIA_READY_DEPTH: $(MEDIA_READY_DEPTH))
endif
CFLAGS += -DFOGPLAY_MEDIA_NV12=$(MEDIA_NV12) -DFOGPLAY_MEDIA_CPU_POOL=$(MEDIA_CPU_POOL)
CFLAGS += -DFOGPLAY_MEDIA_TEXTURES=$(MEDIA_TEXTURES) -DFOGPLAY_MEDIA_READY_DEPTH=$(MEDIA_READY_DEPTH)
DIAGNOSTICS_PROFILE ?= standard
ifneq ($(words $(DIAGNOSTICS_PROFILE)),1)
$(error DIAGNOSTICS_PROFILE must name exactly one profile)
endif
ifeq ($(filter $(DIAGNOSTICS_PROFILE),essential standard deep),)
$(error Invalid DIAGNOSTICS_PROFILE: $(DIAGNOSTICS_PROFILE))
endif
DIAGNOSTICS_ID_essential := 0
DIAGNOSTICS_ID_standard := 1
DIAGNOSTICS_ID_deep := 2
CFLAGS += -DFOGPLAY_DIAGNOSTIC_PROFILE=$(DIAGNOSTICS_ID_$(DIAGNOSTICS_PROFILE))
ifeq ($(DIAGNOSTIC_MUTEX),1)
CFLAGS += -DFOGPLAY_TIMED_MUTEX_DIAGNOSTICS=1
endif
# Stage 1 audio experiment; enable only for an external A/V comparison.
ifeq ($(BOUNDED_SYNC_AUDIO),1)
CFLAGS += -DFOGPLAY_BOUNDED_SYNC_AUDIO
endif
CXXFLAGS := $(CFLAGS) -std=c++17 -fexceptions -frtti -MD -MP
MOONLIGHT_ENCRYPTION ?= 0
ifeq ($(filter $(MOONLIGHT_ENCRYPTION),0 1),)
$(error Invalid MOONLIGHT_ENCRYPTION: $(MOONLIGHT_ENCRYPTION))
endif
CXXFLAGS += -DFOGPLAY_MOONLIGHT_ENCRYPTION=$(MOONLIGHT_ENCRYPTION)
INPUT_CHANGE_ONLY ?= 0
MOUSE_PER_FRAME ?= 0
TYPED_INPUT ?= 0
ifeq ($(filter $(INPUT_CHANGE_ONLY),0 1),)
$(error Invalid INPUT_CHANGE_ONLY: $(INPUT_CHANGE_ONLY))
endif
ifeq ($(filter $(MOUSE_PER_FRAME),0 1),)
$(error Invalid MOUSE_PER_FRAME: $(MOUSE_PER_FRAME))
endif
ifeq ($(filter $(TYPED_INPUT),0 1),)
$(error Invalid TYPED_INPUT: $(TYPED_INPUT))
endif
CXXFLAGS += -DFOGPLAY_INPUT_CHANGE_ONLY=$(INPUT_CHANGE_ONLY) -DFOGPLAY_MOUSE_PER_FRAME=$(MOUSE_PER_FRAME) -DFOGPLAY_TYPED_INPUT=$(TYPED_INPUT)
LDFLAGS := -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,--gc-sections,-Map,$(CURDIR)/build/$(TARGET).map
LIBPATHS := -L$(FFMPEG_DIAG)/lib -L$(RTC_PREFIX)/lib -L$(PORTLIBS)/lib -L$(DEVKITPRO)/libnx/lib
LIBPATHS += -L$(MOONLIGHT_PREFIX)/lib
MOONLIGHT_LIBS := $(addprefix $(MOONLIGHT_PREFIX)/lib/,libgamestream.a libmoonlight-common-c.a libmoonlight-curl.a libenet.a)
LIBS := -Wl,--start-group -ldatachannel -lusrsctp -lsrtp2 -lmbedtls -lmbedx509 -lmbedcrypto -leverest -lp256m -ljuice $(MOONLIGHT_LIBS) -lexpat $(shell $(PC_ENV) pkg-config --static --libs $(PACKAGES) 2>/dev/null) -lnx -lm -Wl,--end-group
LD := $(CXX)
CPPFILES := $(shell find src -name '*.cpp' | sort)
OFILES := $(patsubst src/%.cpp,build/%.o,$(CPPFILES))
APP_ICON := $(CURDIR)/assets/icon.jpg
NROFLAGS := --icon=$(APP_ICON) --nacp=$(OUTPUT).nacp --romfsdir=$(CURDIR)/romfs
ROMFS_FILES := $(shell find romfs -type f 2>/dev/null)

.PHONY: all clean distclean FORCE
all: $(OUTPUT).nro

$(OUTPUT).nro: $(OUTPUT).elf $(OUTPUT).nacp $(ROMFS_FILES) $(APP_ICON)
$(OUTPUT).elf: $(OFILES) build/.flags $(FFMPEG_DIAG)/lib/libavcodec.a $(wildcard $(RTC_PREFIX)/lib/*.a) $(wildcard $(MOONLIGHT_PREFIX)/lib/*.a) | dist
$(OUTPUT).nacp: Makefile $(APP_INFO) | dist

build/%.o: src/%.cpp build/.flags | build
	@mkdir -p $(dir $@)
	@echo compiling $(notdir $<)
	$(CXX) $(CXXFLAGS) -c $< -o $@

build dist:
	mkdir -p $@

# Preserve the stamp mtime when effective flags are unchanged.
quote = '$(subst ','"'"',$(1))'
build/.flags: FORCE | build
	@printf '%s\n' $(call quote,$(CXX)) $(call quote,$(CXXFLAGS)) $(call quote,$(LDFLAGS)) $(call quote,$(LIBPATHS)) $(call quote,$(LIBS)) > $@.tmp
	@cmp -s $@.tmp $@ || mv $@.tmp $@
	@rm -f $@.tmp

clean:
	rm -rf -- "$(CURDIR)/build"
	rm -f -- "$(CURDIR)/dist/fogplay_nx.elf" "$(CURDIR)/dist/fogplay_nx.nacp" "$(CURDIR)/dist/fogplay_nx.nro" "$(CURDIR)/dist/fogplay_nx.nro.sha256"

distclean: clean
	rm -f -- "$(CURDIR)/dist/fogplay_nx-sd.zip" "$(CURDIR)/dist/verification.json"

-include $(OFILES:.o=.d)

