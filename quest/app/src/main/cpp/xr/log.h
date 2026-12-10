#pragma once

#include <android/log.h>

// logcat タグは `adb logcat -s vellum` で絞り込めるよう固定する
#define VELLUM_LOG_TAG "vellum"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, VELLUM_LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, VELLUM_LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, VELLUM_LOG_TAG, __VA_ARGS__)
