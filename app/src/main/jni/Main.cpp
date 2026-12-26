#include <jni.h>
#include <android/log.h>
#include <dlfcn.h>
#include <thread>
#include <unistd.h>
#include <atomic>
#include "dobby.h"

#define LOG_TAG "CF_ESP"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace Il2cppApi
{
    typedef void* (*t_domain_get)();
    typedef void** (*t_domain_get_assemblies)(void*, size_t*);
    typedef void* (*t_assembly_get_image)(void*);
    typedef void* (*t_class_from_name)(void*, const char*, const char*);
    typedef void* (*t_class_get_method_from_name)(void*, const char*, int);
    typedef void* (*t_resolve_icall)(const char*);
    typedef void* (*t_thread_attach)(void*);

    static t_domain_get domain_get = nullptr;
    static t_domain_get_assemblies domain_get_assemblies = nullptr;
    static t_assembly_get_image assembly_get_image = nullptr;
    static t_class_from_name class_from_name = nullptr;
    static t_class_get_method_from_name class_get_method_from_name = nullptr;
    static t_resolve_icall resolve_icall = nullptr;
    static t_thread_attach thread_attach = nullptr;
    static void* domain = nullptr;
}

namespace Icalls
{
    typedef void (*t_getPos)(void* tr, float out[3]);
    typedef void (*t_matrix)(void* cam, float mat[16]);
    typedef void (*t_glBegin)(int);
    typedef void (*t_glEnd)();
    typedef void (*t_glVertex3)(float, float, float);
    typedef void (*t_glColor)(float, float, float, float);
    typedef void (*t_glPush)();
    typedef void (*t_glPop)();
    typedef void (*t_glLoadPixelMatrix)(float, float, float, float);

    static t_glBegin glBegin = nullptr;
    static t_glEnd glEnd = nullptr;
    static t_glVertex3 glVertex3 = nullptr;
    static t_glColor glColor = nullptr;
    static t_glPush glPush = nullptr;
    static t_glPop glPop = nullptr;
    static t_glLoadPixelMatrix glLoadPixelMatrix = nullptr;
}

namespace State
{
    std::atomic<bool> espOn = false;
}

static void* findClass(const char* ns, const char* name)
{
    if (!Il2cppApi::domain || !Il2cppApi::domain_get_assemblies || !Il2cppApi::assembly_get_image || !Il2cppApi::class_from_name)
        return nullptr;

    size_t assemblyCount = 0;
    void** assemblies = Il2cppApi::domain_get_assemblies(Il2cppApi::domain, &assemblyCount);
    if (!assemblies) return nullptr;

    for (size_t i = 0; i < assemblyCount; i++)
    {
        void* assembly = assemblies[i];
        if (!assembly) continue;
        void* image = Il2cppApi::assembly_get_image(assembly);
        if (!image) continue;
        void* cls = Il2cppApi::class_from_name(image, ns, name);
        if (cls) return cls;
    }
    return nullptr;
}

typedef void (*t_hookInstance)(void* self, void* mi);
static t_hookInstance orig_FireOnPostRender = nullptr;

static void hook_FireOnPostRender(void* cam, void* mi)
{
    if (orig_FireOnPostRender) orig_FireOnPostRender(cam, mi);

    if (!State::espOn.load()) return;
    if (!Icalls::glBegin || !Icalls::glEnd || !Icalls::glVertex3 || !Icalls::glColor || !Icalls::glPush || !Icalls::glPop || !Icalls::glLoadPixelMatrix)
        return;

    const int W = 2400;
    const int H = 1080;

    Icalls::glPush();
    Icalls::glLoadPixelMatrix(0, (float)W, (float)H, 0);
    Icalls::glBegin(1);
    Icalls::glColor(0.0f, 1.0f, 0.0f, 1.0f);
    Icalls::glVertex3(50.0f, 50.0f, -1.0f);
    Icalls::glVertex3(100.0f, 100.0f, -1.0f);
    Icalls::glEnd();
    Icalls::glPop();
}

static void initThread()
{
    LOGI("=== ESP INIT START ===");
    void* il2cpp = nullptr;
    int wait = 0;
    while (!il2cpp && wait < 60)
    {
        il2cpp = dlopen("libil2cpp.so", RTLD_LAZY);
        if (!il2cpp) { sleep(1); wait++; }
    }
    if (!il2cpp) { LOGE("libil2cpp.so NOT FOUND"); return; }
    LOGI("libil2cpp.so LOADED");

    Il2cppApi::domain_get = (Il2cppApi::t_domain_get)dlsym(il2cpp, "il2cpp_domain_get");
    Il2cppApi::domain_get_assemblies = (Il2cppApi::t_domain_get_assemblies)dlsym(il2cpp, "il2cpp_domain_get_assemblies");
    Il2cppApi::assembly_get_image = (Il2cppApi::t_assembly_get_image)dlsym(il2cpp, "il2cpp_assembly_get_image");
    Il2cppApi::class_from_name = (Il2cppApi::t_class_from_name)dlsym(il2cpp, "il2cpp_class_from_name");
    Il2cppApi::class_get_method_from_name = (Il2cppApi::t_class_get_method_from_name)dlsym(il2cpp, "il2cpp_class_get_method_from_name");
    Il2cppApi::resolve_icall = (Il2cppApi::t_resolve_icall)dlsym(il2cpp, "il2cpp_resolve_icall");
    Il2cppApi::thread_attach = (Il2cppApi::t_thread_attach)dlsym(il2cpp, "il2cpp_thread_attach");

    if (!Il2cppApi::domain_get || !Il2cppApi::resolve_icall)
    { LOGE("Core IL2CPP API missing"); return; }

    Il2cppApi::domain = Il2cppApi::domain_get();
    Il2cppApi::thread_attach(Il2cppApi::domain);
    LOGI("IL2CPP DOMAIN ATTACHED");

    Icalls::glBegin = (Icalls::t_glBegin)Il2cppApi::resolve_icall("UnityEngine.GL::Begin");
    Icalls::glEnd = (Icalls::t_glEnd)Il2cppApi::resolve_icall("UnityEngine.GL::End");
    Icalls::glVertex3 = (Icalls::t_glVertex3)Il2cppApi::resolve_icall("UnityEngine.GL::Vertex3");
    Icalls::glColor = (Icalls::t_glColor)Il2cppApi::resolve_icall("UnityEngine.GL::ImmediateColor");
    Icalls::glPush = (Icalls::t_glPush)Il2cppApi::resolve_icall("UnityEngine.GL::PushMatrix");
    Icalls::glPop = (Icalls::t_glPop)Il2cppApi::resolve_icall("UnityEngine.GL::PopMatrix");
    Icalls::glLoadPixelMatrix = (Icalls::t_glLoadPixelMatrix)Il2cppApi::resolve_icall("UnityEngine.GL::GLLoadPixelMatrixScript");

    LOGI("ICALLS loaded: glBegin=%p glLoad=%p", Icalls::glBegin, Icalls::glLoadPixelMatrix);

    void* camClass = findClass("UnityEngine", "Camera");
    if (camClass)
    {
        void* firePostMi = Il2cppApi::class_get_method_from_name(camClass, "FireOnPostRender", 1);
        if (firePostMi)
        {
            void* firePostPtr = *(void**)firePostMi;
            DobbyHook(firePostPtr, (void*)hook_FireOnPostRender, (void**)&orig_FireOnPostRender);
            LOGI("✅ Camera.FireOnPostRender HOOKED");
        }
        else LOGE("❌ FireOnPostRender method not found");
    }
    else LOGE("❌ Camera class not found");

    LOGI("=== INIT FINISHED ===");
}

jobjectArray GetFeatureList(JNIEnv* env, jobject context)
{
    jobjectArray ret;
    const char* features[] = { "Toggle_ESP" };
    int total = sizeof(features) / sizeof(features[0]);
    ret = (jobjectArray)env->NewObjectArray(total, env->FindClass("java/lang/String"), env->NewStringUTF(""));
    for (int i = 0; i < total; i++)
        env->SetObjectArrayElement(ret, i, env->NewStringUTF(features[i]));
    return ret;
}

void Changes(JNIEnv* env, jclass clazz, jobject obj, jint featNum, jstring featName, jint value, jlong Lvalue, jboolean boolean, jstring text)
{
    switch (featNum)
    {
        case 0:
            State::espOn = (boolean != JNI_FALSE);
            LOGI("🔹 ESP TOGGLE = %d", State::espOn.load());
            break;
        default: break;
    }
}

__attribute__((constructor))
void libEntry()
{
    std::thread(initThread).detach();
}
