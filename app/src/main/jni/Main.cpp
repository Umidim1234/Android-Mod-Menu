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

#define LOG_TAG "CF_ESP_FINAL"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

std::atomic<bool> g_esp_enabled{false};
std::atomic<bool> g_worker_started{false};
void* g_orig_fire_on_post_render = nullptr;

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
using IcallGlLoadPixelMatrix = void (*)(float, float, float, float);
using IcallGetPos = void (*)(void* tr, float out[3]);
using IcallMatrix = void (*)(void* cam, float mat[16]);

static IcallGlBegin icall_gl_begin = nullptr;
static IcallGlEnd icall_gl_end = nullptr;
static IcallGlVertex3 icall_gl_vertex3 = nullptr;
static IcallGlColor icall_gl_color = nullptr;
static IcallGlPush icall_gl_push = nullptr;
static IcallGlPop icall_gl_pop = nullptr;
static IcallGlLoadPixelMatrix icall_gl_loadpm = nullptr;
static IcallGetPos icall_getpos = nullptr;
static IcallMatrix icall_w2c = nullptr;
static IcallMatrix icall_proj = nullptr;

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

bool project(const float v[16], const float p[16], float x, float y, float z, float& sx, float& sy, int W, int H)
{
    const float vx = v[0] * x + v[4] * y + v[8] * z + v[12];
    const float vy = v[1] * x + v[5] * y + v[9] * z + v[13];
    const float vz = v[2] * x + v[6] * y + v[10] * z + v[14];
    const float vw = v[3] * x + v[7] * y + v[11] * z + v[15];

    const float cx = p[0] * vx + p[4] * vy + p[8] * vz + p[12] * vw;
    const float cy = p[1] * vx + p[5] * vy + p[9] * vz + p[13] * vw;
    const float cw = p[3] * vx + p[7] * vy + p[11] * vz + p[15] * vw;

    if (cw < 0.001f) return false;
    float nx = cx / cw;
    float ny = cy / cw;
    sx = (nx + 1.0f) * 0.5f * W;
    sy = (1.0f - ny) * 0.5f * H;
    return true;
}

void HookedFireOnPostRender(void* cam, void* mi) {
    if (g_orig_fire_on_post_render != nullptr) {
        reinterpret_cast<void (*)(void*, void*)>(g_orig_fire_on_post_render)(cam, mi);
    }

    if (!g_esp_enabled.load()) return;
    if (!icall_gl_begin || !icall_gl_end || !icall_gl_vertex3 || !icall_gl_color || !icall_gl_push || !icall_gl_pop || !icall_gl_loadpm || !icall_w2c || !icall_proj)
        return;

    float w2c[16] = {0};
    float proj[16] = {0};
    icall_w2c(cam, w2c);
    icall_proj(cam, proj);

    const int W = 2400;
    const int H = 1080;

    icall_gl_push();
    icall_gl_loadpm(0, (float)W, (float)H, 0);
    icall_gl_begin(1);
    icall_gl_color(1.0f, 0.2f, 0.2f, 1.0f);

    // ========= ТУТ БУДЕТ КВАДРАТ ESP КАК ТОЛЬКО НАЙДЁМ АКТОРА =========
    // Пока тестовый квадрат!
    icall_gl_vertex3(200.0f, 200.0f, -1.0f);
    icall_gl_vertex3(400.0f, 200.0f, -1.0f);
    icall_gl_vertex3(400.0f, 400.0f, -1.0f);
    icall_gl_vertex3(200.0f, 400.0f, -1.0f);
    icall_gl_vertex3(200.0f, 200.0f, -1.0f);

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
    icall_gl_loadpm = reinterpret_cast<IcallGlLoadPixelMatrix>(api.resolve_icall("UnityEngine.GL::GLLoadPixelMatrixScript"));
    icall_getpos = reinterpret_cast<IcallGetPos>(api.resolve_icall("UnityEngine.Transform::get_position_Injected"));
    icall_w2c = reinterpret_cast<IcallMatrix>(api.resolve_icall("UnityEngine.Camera::get_worldToCameraMatrix_Injected"));
    icall_proj = reinterpret_cast<IcallMatrix>(api.resolve_icall("UnityEngine.Camera::get_projectionMatrix_Injected"));

    LOGI("✅ Все icalls загружены");

    void* domain = api.domain_get();
    if (!domain) {
        LOGE("❌ il2cpp_domain = nullptr");
        g_worker_started.store(false);
        return;
    }

    size_t assemblyCount = 0;
    const void** assemblies = api.domain_get_assemblies(domain, &assemblyCount);
    for (size_t i = 0; i < assemblyCount; i++) {
        const void* assembly = assemblies[i];
        if (!assembly) continue;
        const void* image = api.assembly_get_image(assembly);
        if (!image) continue;
        const char* imgName = api.image_get_name(image);
        if (!imgName) continue;
        if (std::strcmp(imgName, "UnityEngine.CoreModule.dll") == 0) {
            void* cameraClass = api.class_from_name(image, "UnityEngine", "Camera");
            if (cameraClass) {
                LOGI("✅ Класс Camera найден!");
                void* fireOnPostRenderMi = api.class_get_method_from_name(cameraClass, "FireOnPostRender", 1);
                if (fireOnPostRenderMi) {
                    void* targetPtr = *(void**)fireOnPostRenderMi;
                    int status = DobbyHook(targetPtr, reinterpret_cast<void*>(HookedFireOnPostRender), &g_orig_fire_on_post_render);
                    LOGI("✅ FireOnPostRender хук установлен! status=%d", status);
                }
            }
            break;
        }
    }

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
