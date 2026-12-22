LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)

LOCAL_MODULE := native_imgui

LOCAL_C_INCLUDES := \
    $(LOCAL_PATH) \
    $(LOCAL_PATH)/imgui

LOCAL_CFLAGS := -DIMGUI_IMPL_OPENGL_ES3
LOCAL_CPPFLAGS := -std=c++17 -Wall -fvisibility=hidden -fvisibility-inlines-hidden

LOCAL_SRC_FILES := \
    native_imgui.cpp \
    LicenseNative.cpp \
    CustomHook/CustomHook.cpp \
    KittyMemory/KittyMemory.cpp \
    KittyMemory/KittyUtils.cpp \
    KittyMemory/MemoryPatch.cpp \
    imgui/imgui.cpp \
    imgui/imgui_demo.cpp \
    imgui/imgui_draw.cpp \
    imgui/imgui_tables.cpp \
    imgui/imgui_widgets.cpp \
    imgui/imgui_impl_opengl3.cpp

LOCAL_LDLIBS := -llog -lGLESv3

LOCAL_LDFLAGS += -Wl,--strip-all

include $(BUILD_SHARED_LIBRARY)
