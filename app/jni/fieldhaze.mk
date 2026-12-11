# libfieldhaze.so — 3D 필드 아지랑이 고리 세기 계산 (게임 쪽 MiniFFI 가 이름으로 불러 씀)
LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := fieldhaze
LOCAL_SRC_FILES := fieldhaze/fieldhaze.c
LOCAL_CFLAGS := -O2 -fvisibility=hidden
LOCAL_LDLIBS := -lm
include $(BUILD_SHARED_LIBRARY)
