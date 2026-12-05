LOCAL_PATH := $(call my-dir)

CORE_DIR := $(LOCAL_PATH)/../..
platform := android
include $(LOCAL_PATH)/../Makefile.common

include $(CLEAR_VARS)
LOCAL_MODULE    := retro
LOCAL_SRC_FILES := $(SOURCES_CXX) $(SOURCES_C)
LOCAL_CFLAGS    := -D__LIBRETRO__ -DHAVE_CONFIG_H -DRESDIR=\"\" -DPNG_ARM_NEON_OPT=0 $(INCFLAGS) -w
LOCAL_CPPFLAGS  := -std=gnu++14
LOCAL_CPP_FEATURES := exceptions rtti
LOCAL_LDFLAGS   := -Wl,-version-script=$(LOCAL_PATH)/../link.T
LOCAL_LDLIBS    := -llog
LOCAL_ARM_MODE  := arm
include $(BUILD_SHARED_LIBRARY)
