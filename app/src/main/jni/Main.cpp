#include <android/log.h>
#include <dlfcn.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <chrono>
#include <jni.h>
#include "dobby.h"
#include <cmath>

#define LOG_TAG "CURSED_ESP"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

std::atomic<bool> g_esp_enabled{false};
std::atomic<bool> g_worker_started{false};
void* g_orig_render = nullptr;

using Il2CppDomainGetFn = void* (*)();
using Il2CppDomainGetAssembliesFn = const void** (*)(void* domain, size_t* size);
using Il2CppAssemblyGetImageFn = void* (*)(const void* assembly);
using Il2CppImageGetNameFn = const char* (*)(const void* image);
using Il2CppClassFromNameFn = void* (*)(const void* image, const char* namespaze, const char* name);
using Il2CppClassGetMethodFromNameFn = void* (*)(void* klass, const char* name, int argc);
using Il2CppResolveIcallFn = void* (*)(const char*);

struct Il2CppApi {
    Il2CppDomainGetFn domain_get = nullptr;
    Il2CppDomainGetAssembliesFn domain_get_assemblies = nullptr;
    Il2CppAssemblyGetImageFn assembly_get_image = nullptr;
    Il2CppImageGetNameFn image_get_name = nullptr;
    Il2CppClassFromNameFn class_from_name = nullptr;
    Il2CppClassGetMethodFromNameFn class_get_method_from_name = nullptr;
    Il2CppResolveIcallFn resolve_icall = nullptr;
};

using IcallGlBegin = void (*)(int);
using IcallGlEnd = void (*)();
using IcallGlVertex3 = void (*)(float, float, float);
using IcallGlColor = void (*)(float, float, float, float);
using IcallGlPush = void (*)();
using IcallGlPop = void (*)();
using IcallGlLoadOrtho = void (*)();

static IcallGlBegin icall_gl_begin = nullptr;
static IcallGlEnd icall_gl_end = nullptr;
static IcallGlVertex3 icall_gl_vertex3 = nullptr;
static IcallGlColor icall_gl_color = nullptr;
static IcallGlPush icall_gl_push = nullptr;
static IcallGlPop icall_gl_pop = nullptr;
static IcallGlLoadOrtho icall_gl_loadortho = nullptr;

uintptr_t FindModuleBase(const char* module_name) {
    FILE* fp = std::fopen("/proc/self/maps", "r");
    if (!fp) return 0;
    char line[512];
    uintptr_t base = 0;
    while (std::fgets(line, sizeof(line), fp)) {
        if (std::strstr(line, module_name)) {
            uintptr_t start, end;
            if (std::sscanf(line, "%lx-%lx", &start, &end) == 2) {
                base = start;
                break;
            }
        }
    }
    std::fclose(fp);
    return base;
}

bool WaitForIl2Cpp(int max_attempts, int delay_ms) {
    for (int i = 0; i < max_attempts; ++i) {
        uintptr_t base = FindModuleBase("libil2cpp.so");
        if (base != 0 && dlsym(RTLD_DEFAULT, "il2cpp_domain_get") != nullptr) {
            LOGI("✅ libil2cpp.so найден!");
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
    LOGE("❌ Таймаут ожидания libil2cpp.so");
    return false;
}

void HookedRender(void* cam, void* mi) {
    if (g_orig_render != nullptr) {
        reinterpret_cast<void (*)(void*, void*)>(g_orig_render)(cam, mi);
    }

    if (!g_esp_enabled.load()) return;
    if (!icall_gl_begin || !icall_gl_end || !icall_gl_vertex3 || !icall_gl_color || !icall_gl_push || !icall_gl_pop || !icall_gl_loadortho)
        return;

    icall_gl_push();
    icall_gl_loadortho();
    icall_gl_begin(7); // GL_QUADS
    icall_gl_color(1.0f, 0.0f, 0.0f, 1.0f);

    // ========= ТУТ БУДЕТ ОТРИСОВКА ESP =========
    // Пока тестовый красный квадрат для проверки!
    icall_gl_vertex3(0.3f, 0.3f, 0.0f);
    icall_gl_vertex3(0.7f, 0.3f, 0.0f);
    icall_gl_vertex3(0.7f, 0.7f, 0.0f);
    icall_gl_vertex3(0.3f, 0.7f, 0.0f);

    icall_gl_end();
    icall_gl_pop();
}

void InitWorker() {
    LOGI("🔧 Инициализация запущена");
    std::this_thread::sleep_for(std::chrono::seconds(5));

    if (!WaitForIl2Cpp(120, 500)) {
        g_worker_started.store(false);
        return;
    }

    Il2CppApi api{};
    api.domain_get = reinterpret_cast<Il2CppDomainGetFn>(dlsym(RTLD_DEFAULT, "il2cpp_domain_get"));
    api.domain_get_assemblies = reinterpret_cast<Il2CppDomainGetAssembliesFn>(dlsym(RTLD_DEFAULT, "il2cpp_domain_get_assemblies"));
    api.assembly_get_image = reinterpret_cast<Il2CppAssemblyGetImageFn>(dlsym(RTLD_DEFAULT, "il2cpp_assembly_get_image"));
    api.image_get_name = reinterpret_cast<Il2CppImageGetNameFn>(dlsym(RTLD_DEFAULT, "il2cpp_image_get_name"));
    api.class_from_name = reinterpret_cast<Il2CppClassFromNameFn>(dlsym(RTLD_DEFAULT, "il2cpp_class_from_name"));
    api.class_get_method_from_name = reinterpret_cast<Il2CppClassGetMethodFromNameFn>(dlsym(RTLD_DEFAULT, "il2cpp_class_get_method_from_name"));
    api.resolve_icall = reinterpret_cast<Il2CppResolveIcallFn>(dlsym(RTLD_DEFAULT, "il2cpp_resolve_icall"));

    if (!api.domain_get || !api.resolve_icall) {
        LOGE("❌ IL2CPP API не отрезолвлен");
        g_worker_started.store(false);
        return;
    }

    icall_gl_begin = reinterpret_cast<IcallGlBegin>(api.resolve_icall("UnityEngine.GL::Begin"));
    icall_gl_end = reinterpret_cast<IcallGlEnd>(api.resolve_icall("UnityEngine.GL::End"));
    icall_gl_vertex3 = reinterpret_cast<IcallGlVertex3>(api.resolve_icall("UnityEngine.GL::Vertex3"));
    icall_gl_color = reinterpret_cast<IcallGlColor>(api.resolve_icall("UnityEngine.GL::ImmediateColor"));
    icall_gl_push = reinterpret_cast<IcallGlPush>(api.resolve_icall("UnityEngine.GL::PushMatrix"));
    icall_gl_pop = reinterpret_cast<IcallGlPop>(api.resolve_icall("UnityEngine.GL::PopMatrix"));
    icall_gl_loadortho = reinterpret_cast<IcallGlLoadOrtho>(api.resolve_icall("UnityEngine.GL::LoadOrtho"));

    LOGI("✅ GL icalls загружены");

    g_worker_started.store(false);
}

}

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
        LOGI("🔘 ESP = %d", enabled);
        if (enabled) {
            bool expected = false;
            if (g_worker_started.compare_exchange_strong(expected, true)) {
                std::thread(InitWorker).detach();
            }
        }
    }
}
