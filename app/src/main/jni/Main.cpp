#include <list>
#include <vector>
#include <cstring>
#include <pthread.h>
#include <thread>
#include <string>
#include <jni.h>
#include <unistd.h>
#include <fstream>
#include <iostream>
#include <dlfcn.h>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <android/log.h>

#include "Includes/Logger.h"
#include "Includes/obfuscate.h"
#include "Includes/Utils.hpp"
#include "Menu/Menu.hpp"
#include "Menu/Jni.hpp"
#include "Includes/Macros.h"
#include "dobby.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "ESP", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "ESP", __VA_ARGS__)

namespace {

constexpr bool kDebugDiagonal = true;

std::atomic<bool> g_enabled{false};
std::atomic<bool> g_started{false};
std::atomic<void*> g_botDirector{nullptr};
std::atomic<uint64_t> g_directorTick{0};

void* g_domain = nullptr;

using DomainGetFn = void* (*)();
using DomainGetAssembliesFn = const void** (*)(void* domain, size_t* size);
using AssemblyGetImageFn = void* (*)(const void* assembly);
using ClassFromNameFn = void* (*)(void* image, const char* ns, const char* name);
using ImageGetClassCountFn = size_t (*)(void* image);
using ImageGetClassFn = void* (*)(void* image, size_t index);
using ClassGetNameFn = const char* (*)(void* klass);
using ClassGetNamespaceFn = const char* (*)(void* klass);
using ClassGetMethodFn = const void* (*)(void* klass, const char* name, int argc);
using ResolveIcallFn = void* (*)(const char* name);
using ThreadAttachFn = void* (*)(void* domain);

DomainGetFn p_domain_get = nullptr;
DomainGetAssembliesFn p_domain_get_assemblies = nullptr;
AssemblyGetImageFn p_assembly_get_image = nullptr;
ClassFromNameFn p_class_from_name = nullptr;
ImageGetClassCountFn p_image_get_class_count = nullptr;
ImageGetClassFn p_image_get_class = nullptr;
ClassGetNameFn p_class_get_name = nullptr;
ClassGetNamespaceFn p_class_get_namespace = nullptr;
ClassGetMethodFn p_class_get_method = nullptr;
ResolveIcallFn p_resolve_icall = nullptr;
ThreadAttachFn p_thread_attach = nullptr;

using BotUpdateFn = void (*)(void* self, const void* method);
using FireOnPostRenderFn = void (*)(void* cam, const void* method);
using GetBonesFn = void* (*)(void* self, const void* method);
using GetMainFn = void* (*)(const void* method);
using GetPixelFn = int (*)(void* self, const void* method);

BotUpdateFn orig_BotDirector_Update = nullptr;
FireOnPostRenderFn orig_Camera_FireOnPostRender = nullptr;
GetBonesFn g_getBones = nullptr;
GetMainFn g_getMain = nullptr;
GetPixelFn g_getPixelWidth = nullptr;
GetPixelFn g_getPixelHeight = nullptr;

using GetPositionInjectedFn = void (*)(void* transform, float* outVec3);
using GetMatrixInjectedFn = void (*)(void* camera, float* outMatrix);
using GLBeginFn = void (*)(int mode);
using GLEndFn = void (*)();
using GLVertex3Fn = void (*)(float x, float y, float z);
using GLImmediateColorFn = void (*)(float r, float g, float b, float a);
using GLPushPopFn = void (*)();
using GLLoadPixelMatrixFn = void (*)(float left, float right, float bottom, float top);

GetPositionInjectedFn g_getPositionInjected = nullptr;
GetMatrixInjectedFn g_getWorldToCameraMatrix = nullptr;
GetMatrixInjectedFn g_getProjectionMatrix = nullptr;
GLBeginFn g_glBegin = nullptr;
GLEndFn g_glEnd = nullptr;
GLVertex3Fn g_glVertex3 = nullptr;
GLImmediateColorFn g_glImmediateColor = nullptr;
GLPushPopFn g_glPushMatrix = nullptr;
GLPushPopFn g_glPopMatrix = nullptr;
GLLoadPixelMatrixFn g_glLoadPixelMatrix = nullptr;

void* klass_BotDirector = nullptr;
void* klass_Camera = nullptr;
void* klass_SkinnedMeshRenderer = nullptr;

const void* mi_BotUpdate = nullptr;
const void* mi_FireOnPostRender = nullptr;
const void* mi_getBones = nullptr;
const void* mi_getMain = nullptr;
const void* mi_getPixelWidth = nullptr;
const void* mi_getPixelHeight = nullptr;

void* ptr_BotUpdate = nullptr;
void* ptr_FireOnPostRender = nullptr;
void* ptr_getBones = nullptr;
void* ptr_getMain = nullptr;
void* ptr_getPixelWidth = nullptr;
void* ptr_getPixelHeight = nullptr;

const int kBonePairs[][2] = {
    {0,1},{1,2},{2,3},{3,4},{4,5},{5,6},
    {4,8},{8,9},{9,10},{10,11},
    {4,41},{41,42},{42,43},{43,44},
    {0,80},{80,81},{81,82},{82,83},
    {0,89},{89,90},{90,91},{91,92}
};

struct Segment { float x1, y1, x2, y2; };

bool looksPtr(void* p) {
    uintptr_t value = reinterpret_cast<uintptr_t>(p);
    return value > 0x10000 && (value & 7) == 0;
}
void* readPtr(void* obj, int offset) {
    return *reinterpret_cast<void**>(reinterpret_cast<char*>(obj) + offset);
}
int readInt(void* obj, int offset) {
    return *reinterpret_cast<int*>(reinterpret_cast<char*>(obj) + offset);
}
const char* klassName(void* obj) {
    if (!looksPtr(obj) || !p_class_get_name) return "";
    void* klass = *reinterpret_cast<void**>(obj);
    if (!looksPtr(klass)) return "";
    const char* name = p_class_get_name(klass);
    return name ? name : "";
}

void* findClass(const char* name, const char* preferredNs) {
    if (!g_domain) return nullptr;
    size_t assemblyCount = 0;
    const void** assemblies = p_domain_get_assemblies(g_domain, &assemblyCount);
    if (!assemblies) return nullptr;
    for (size_t i = 0; i < assemblyCount; ++i) {
        void* image = p_assembly_get_image(assemblies[i]);
        if (!image) continue;
        void* klass = p_class_from_name(image, preferredNs, name);
        if (klass) return klass;
    }
    return nullptr;
}

bool getMethod(void* klass, const char* name, int argc,
               const void** outMethod, void** outPointer) {
    if (!klass) return false;
    const void* method = p_class_get_method(klass, name, argc);
    void* pointer = method ? *reinterpret_cast<void* const*>(method) : nullptr;
    LOGI("method %s argc=%d mi=%p ptr=%p", name, argc, (void*)method, pointer);
    if (outMethod) *outMethod = method;
    if (outPointer) *outPointer = pointer;
    return method && pointer;
}

template <typename T>
bool resolveIcall(const char* name, T& out) {
    if (out) return true;
    out = reinterpret_cast<T>(p_resolve_icall(name));
    LOGI("icall %s = %p", name, reinterpret_cast<void*>(out));
    return out != nullptr;
}

bool resolveIcalls() {
    bool ok = true;
    ok = resolveIcall("UnityEngine.Transform::get_position_Injected", g_getPositionInjected) && ok;
    ok = resolveIcall("UnityEngine.Camera::get_worldToCameraMatrix_Injected", g_getWorldToCameraMatrix) && ok;
    ok = resolveIcall("UnityEngine.Camera::get_projectionMatrix_Injected", g_getProjectionMatrix) && ok;
    ok = resolveIcall("UnityEngine.GL::Begin", g_glBegin) && ok;
    ok = resolveIcall("UnityEngine.GL::End", g_glEnd) && ok;
    ok = resolveIcall("UnityEngine.GL::Vertex3", g_glVertex3) && ok;
    ok = resolveIcall("UnityEngine.GL::ImmediateColor", g_glImmediateColor) && ok;
    ok = resolveIcall("UnityEngine.GL::PushMatrix", g_glPushMatrix) && ok;
    ok = resolveIcall("UnityEngine.GL::PopMatrix", g_glPopMatrix) && ok;
    ok = resolveIcall("UnityEngine.GL::GLLoadPixelMatrixScript", g_glLoadPixelMatrix) && ok;
    return ok;
}

bool projectPoint(const float pos[3], const float v[16], const float p[16],
                  int width, int height, float out[2]) {
    float x = pos[0], y = pos[1], z = pos[2];
    float vx = v[0]*x + v[4]*y + v[8]*z  + v[12];
    float vy = v[1]*x + v[5]*y + v[9]*z  + v[13];
    float vz = v[2]*x + v[6]*y + v[10]*z + v[14];
    float vw = v[3]*x + v[7]*y + v[11]*z + v[15];
    float cx = p[0]*vx + p[4]*vy + p[8]*vz  + p[12]*vw;
    float cy = p[1]*vx + p[5]*vy + p[9]*vz  + p[13]*vw;
    float cw = p[3]*vx + p[7]*vy + p[11]*vz + p[15]*vw;
    if (!std::isfinite(cw) || cw < 0.001f) return false;
    float sx = (cx / cw + 1.0f) * 0.5f * (float)width;
    float sy = (1.0f - cy / cw) * 0.5f * (float)height;
    if (!std::isfinite(sx) || !std::isfinite(sy)) return false;
    if (sx < -(float)width || sx > 2.0f * (float)width) return false;
    if (sy < -(float)height || sy > 2.0f * (float)height) return false;
    out[0] = sx; out[1] = sy;
    return true;
}

void DrawESP(void* cam) {
    static int calls = 0;
    ++calls;
    bool shouldLog = (calls % 180 == 0);

    int width = g_getPixelWidth(cam, mi_getPixelWidth);
    int height = g_getPixelHeight(cam, mi_getPixelHeight);
    if (width <= 0 || height <= 0) {
        if (shouldLog) LOGE("bad camera size cam=%p size=%dx%d", cam, width, height);
        return;
    }

    std::vector<Segment> segments;
    segments.reserve(512);

    void* director = g_botDirector.load();
    uint64_t tick = g_directorTick.load();

    static uint64_t lastTick = 0;
    static int staleCalls = 0;
    bool directorFresh = false;
    if (director && tick != 0) {
        if (tick != lastTick) { lastTick = tick; staleCalls = 0; directorFresh = true; }
        else { ++staleCalls; directorFresh = staleCalls <= 600; }
    }

    int botCount = 0;

    if (directorFresh && looksPtr(director)) {
        float view[16] = {};
        float proj[16] = {};
        g_getWorldToCameraMatrix(cam, view);
        g_getProjectionMatrix(cam, proj);

        void* list = readPtr(director, 0x28);
        if (looksPtr(list)) {
            void* items = readPtr(list, 0x10);
            int count = readInt(list, 0x18);
            int itemsLength = looksPtr(items) ? readInt(items, 0x18) : 0;

            if (looksPtr(items) && count >= 0 && count <= 128 && count <= itemsLength) {
                botCount = count;
                void** bots = reinterpret_cast<void**>(reinterpret_cast<char*>(items) + 0x20);

                for (int i = 0; i < count; ++i) {
                    void* bot = bots[i];
                    if (!looksPtr(bot)) continue;

                    void* skeleton = readPtr(bot, 0x50);
                    if (!looksPtr(skeleton)) continue;

                    void* body = nullptr;
                    const int bodyOffsets[] = {0x240, 0x248, 0x368, 0x370};
                    for (int offset : bodyOffsets) {
                        void* candidate = readPtr(skeleton, offset);
                        if (looksPtr(candidate) &&
                            std::strcmp(klassName(candidate), "SkinnedMeshRenderer") == 0) {
                            body = candidate;
                            break;
                        }
                    }
                    if (!body) continue;

                    void* bones = g_getBones(body, mi_getBones);
                    if (!looksPtr(bones)) continue;

                    int boneCount = readInt(bones, 0x18);
                    if (boneCount <= 92 || boneCount > 256) continue;

                    void** boneData = reinterpret_cast<void**>(
                        reinterpret_cast<char*>(bones) + 0x20);

                    bool needed[99] = {};
                    for (const auto& pair : kBonePairs) {
                        needed[pair[0]] = true;
                        needed[pair[1]] = true;
                    }

                    float screen[99][2] = {};
                    bool ok[99] = {};

                    for (int j = 0; j < 99 && j < boneCount; ++j) {
                        if (!needed[j]) continue;
                        void* transform = boneData[j];
                        if (!looksPtr(transform)) continue;
                        float pos[3] = {};
                        g_getPositionInjected(transform, pos);
                        ok[j] = projectPoint(pos, view, proj, width, height, screen[j]);
                    }

                    for (const auto& pair : kBonePairs) {
                        int a = pair[0], b = pair[1];
                        if (ok[a] && ok[b]) {
                            segments.push_back({screen[a][0], screen[a][1],
                                                screen[b][0], screen[b][1]});
                        }
                    }
                }
            } else if (shouldLog) {
                LOGE("bad bot list list=%p items=%p count=%d itemsLength=%d",
                     list, items, count, itemsLength);
            }
        }
    }

    if (shouldLog) {
        void* mainCam = g_getMain ? g_getMain(mi_getMain) : nullptr;
        LOGI("draw cam=%p main=%p director=%p fresh=%d bots=%d segments=%zu size=%dx%d",
             cam, mainCam, director, directorFresh ? 1 : 0,
             botCount, segments.size(), width, height);
    }

    g_glPushMatrix();
    g_glLoadPixelMatrix(0.0f, (float)width, (float)height, 0.0f);
    g_glBegin(1);
    g_glImmediateColor(1.0f, 0.25f, 0.25f, 1.0f);

    if (segments.empty() && kDebugDiagonal) {
        g_glVertex3(0.0f, 0.0f, 0.0f);
        g_glVertex3((float)width, (float)height, 0.0f);
        g_glVertex3(0.0f, (float)height, 0.0f);
        g_glVertex3((float)width, 0.0f, 0.0f);
    } else {
        for (const Segment& s : segments) {
            g_glVertex3(s.x1, s.y1, 0.0f);
            g_glVertex3(s.x2, s.y2, 0.0f);
        }
    }

    g_glEnd();
    g_glPopMatrix();
}

void hook_BotDirector_Update(void* self, const void* method) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) LOGI("BotDirector.Update fired self=%p method=%p", self, (void*)method);
    g_botDirector.store(self);
    g_directorTick.fetch_add(1);
    if (orig_BotDirector_Update) orig_BotDirector_Update(self, method);
}

void hook_Camera_FireOnPostRender(void* cam, const void* method) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) LOGI("Camera.FireOnPostRender fired cam=%p method=%p", cam, (void*)method);
    if (g_enabled.load() && looksPtr(cam)) DrawESP(cam);
    if (orig_Camera_FireOnPostRender) orig_Camera_FireOnPostRender(cam, method);
}

template <typename T>
bool loadSym(void* handle, const char* name, T& out, bool required = true) {
    out = reinterpret_cast<T>(dlsym(handle, name));
    LOGI("dlsym %s = %p", name, reinterpret_cast<void*>(out));
    return !required || out != nullptr;
}

bool resolveApi(void* handle) {
    bool ok = true;
    ok = loadSym(handle, "il2cpp_domain_get", p_domain_get) && ok;
    ok = loadSym(handle, "il2cpp_domain_get_assemblies", p_domain_get_assemblies) && ok;
    ok = loadSym(handle, "il2cpp_assembly_get_image", p_assembly_get_image) && ok;
    ok = loadSym(handle, "il2cpp_class_from_name", p_class_from_name) && ok;
    ok = loadSym(handle, "il2cpp_class_get_name", p_class_get_name) && ok;
    ok = loadSym(handle, "il2cpp_class_get_namespace", p_class_get_namespace) && ok;
    ok = loadSym(handle, "il2cpp_class_get_method_from_name", p_class_get_method) && ok;
    ok = loadSym(handle, "il2cpp_resolve_icall", p_resolve_icall) && ok;
    ok = loadSym(handle, "il2cpp_thread_attach", p_thread_attach) && ok;
    loadSym(handle, "il2cpp_image_get_class_count", p_image_get_class_count, false);
    loadSym(handle, "il2cpp_image_get_class", p_image_get_class, false);
    return ok;
}

void InitThread() {
    LOGI("init thread started");
    void* handle = nullptr;
    for (int i = 0; i < 600 && !handle; ++i) {
        handle = dlopen("libil2cpp.so", RTLD_NOW);
        if (!handle) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!handle) { LOGE("dlopen fail"); return; }
    LOGI("libil2cpp handle=%p", handle);
    if (!resolveApi(handle)) { LOGE("missing il2cpp API"); return; }

    bool attached = false, ready = false;
    for (int attempt = 0; attempt < 240 && !ready; ++attempt) {
        if (!g_domain) g_domain = p_domain_get();
        if (g_domain && !attached) attached = p_thread_attach(g_domain) != nullptr;
        if (g_domain && attached) {
            if (!klass_BotDirector) klass_BotDirector = findClass("BotDirector", "ScarletWork.Training");
            if (!klass_Camera) klass_Camera = findClass("Camera", "UnityEngine");
            if (!klass_SkinnedMeshRenderer) klass_SkinnedMeshRenderer = findClass("SkinnedMeshRenderer", "UnityEngine");

            if (klass_BotDirector && !mi_BotUpdate)
                getMethod(klass_BotDirector, "Update", 0, &mi_BotUpdate, &ptr_BotUpdate);
            if (klass_Camera && !mi_FireOnPostRender) {
                if (!getMethod(klass_Camera, "FireOnPostRender", 1, &mi_FireOnPostRender, &ptr_FireOnPostRender))
                    getMethod(klass_Camera, "FireOnPostRender", 0, &mi_FireOnPostRender, &ptr_FireOnPostRender);
            }
            if (klass_Camera && !mi_getMain)
                getMethod(klass_Camera, "get_main", 0, &mi_getMain, &ptr_getMain);
            if (klass_Camera && !mi_getPixelWidth)
                getMethod(klass_Camera, "get_pixelWidth", 0, &mi_getPixelWidth, &ptr_getPixelWidth);
            if (klass_Camera && !mi_getPixelHeight)
                getMethod(klass_Camera, "get_pixelHeight", 0, &mi_getPixelHeight, &ptr_getPixelHeight);
            if (klass_SkinnedMeshRenderer && !mi_getBones)
                getMethod(klass_SkinnedMeshRenderer, "get_bones", 0, &mi_getBones, &ptr_getBones);

            bool icalls = resolveIcalls();
            ready = klass_BotDirector && klass_Camera && klass_SkinnedMeshRenderer &&
                    ptr_BotUpdate && ptr_FireOnPostRender && ptr_getBones &&
                    ptr_getMain && ptr_getPixelWidth && ptr_getPixelHeight && icalls;
        }
        if (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    if (!ready) {
        LOGE("init timeout domain=%p attached=%d BD=%p Cam=%p SMR=%p botU=%p fire=%p",
             g_domain, attached ? 1 : 0, klass_BotDirector, klass_Camera,
             klass_SkinnedMeshRenderer, ptr_BotUpdate, ptr_FireOnPostRender);
        return;
    }

    g_getBones = reinterpret_cast<GetBonesFn>(ptr_getBones);
    g_getMain = reinterpret_cast<GetMainFn>(ptr_getMain);
    g_getPixelWidth = reinterpret_cast<GetPixelFn>(ptr_getPixelWidth);
    g_getPixelHeight = reinterpret_cast<GetPixelFn>(ptr_getPixelHeight);

    int r1 = DobbyHook(ptr_BotUpdate, (void*)hook_BotDirector_Update, (void**)&orig_BotDirector_Update);
    LOGI("Hook BotDirector.Update result=%d orig=%p", r1, (void*)orig_BotDirector_Update);
    int r2 = DobbyHook(ptr_FireOnPostRender, (void*)hook_Camera_FireOnPostRender, (void**)&orig_Camera_FireOnPostRender);
    LOGI("Hook Camera.FireOnPostRender result=%d orig=%p", r2, (void*)orig_Camera_FireOnPostRender);
}

} // namespace

void SetESPEnabled(bool enabled) {
    g_enabled.store(enabled);
    LOGI("SetESPEnabled(%d)", enabled ? 1 : 0);
}

void StartESP() {
    if (g_started.exchange(true)) return;
    std::thread(InitThread).detach();
}

// ===== LGL Mod Menu hooks =====
jobjectArray GetFeatureList(JNIEnv *env, jobject context) {
    jobjectArray ret;
    const char *features[] = {
        OBFUSCATE("Toggle_ESP")
    };
    int Total_Feature = (sizeof features / sizeof features[0]);
    ret = (jobjectArray)env->NewObjectArray(Total_Feature, env->FindClass("java/lang/String"), env->NewStringUTF(""));
    for (int i = 0; i < Total_Feature; i++)
        env->SetObjectArrayElement(ret, i, env->NewStringUTF(features[i]));
    return ret;
}

void Changes(JNIEnv *env, jclass clazz, jobject obj, jint featNum, jstring featName, jint value, jlong Lvalue, jboolean boolean, jstring text) {
    LOGI("Changes featNum=%d bool=%d", (int)featNum, (int)boolean);
    switch (featNum) {
        case 0:
            SetESPEnabled(boolean != 0);
            break;
        default:
            break;
    }
}

__attribute__((constructor))
void lib_main() {
    LOGI("lib_main constructor");
    StartESP();
}
