/* The ALOG macros of the platform's utils/Log.h, on the NDK's liblog. */
#pragma once
#include <android/log.h>
#include <string.h> /* the platform header brings it in */
#ifndef LOG_TAG
#define LOG_TAG NULL
#endif
#define ALOGV(...) ((void)0)
#define ALOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
