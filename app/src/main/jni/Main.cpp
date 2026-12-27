#include <android/log.h>
#include <dlfcn.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <chrono>
#include <jni.h>

#define LOG_TAG "CF_SAFE_ESP"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

std::atomic<bool> g_esp_enabled{false};
std::atomic<bool> g_worker_started{false};

}

// ====== САМОЕ ВАЖНОЕ: НЕТ JNI_OnLoad! НЕТ constructor! ======

jobjectArray GetFeatureList(JNIEnv* env, jobject context) {
    jobjectArray ret;
    const char* features[] = { "Toggle_ESP" };
    int total = sizeof(features) / sizeof(features[0]);
    ret = (jobjectArray)env->NewObjectArray(total, env->FindClass("java/lang/String"), env->NewStringUTF(""));
    for (int i = 0; i < total; i++)
        env->SetObjectArrayElement(ret, i, env->NewStringUTF(features[i]));
    return ret;
}

void Changes(JNIEnv* env, jclass clazz, jobject obj, jint featNum, jstring featName, jint value, jlong Lvalue, jboolean boolean, jstring text) {
    if (featNum == 0) {
        bool enabled = (boolean != JNI_FALSE);
        g_esp_enabled.store(enabled);
        LOGI("✅ ESP переключен: %s", enabled ? "ВКЛ" : "ОТКЛ");
    }
}
