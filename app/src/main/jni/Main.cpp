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
#include <android/log.h>
#include "Includes/Logger.h"
#include "Includes/obfuscate.h"
#include "Includes/Utils.hpp"
#include "Menu/Menu.hpp"
#include "Menu/Jni.hpp"
#include "Includes/Macros.h"
#include "dobby.h"

bool espEnabled = false;
#define targetLibName OBFUSCATE("libil2cpp.so")

typedef void* (*t_domain_get)();
typedef void** (*t_domain_get_assemblies)(void*, size_t*);
typedef void* (*t_assembly_get_image)(void*);
typedef void* (*t_class_from_name)(void*, const char*, const char*);
typedef void* (*t_class_get_method_from_name)(void*, const char*, int);
typedef void* (*t_resolve_icall)(const char*);
typedef void* (*t_thread_attach)(void*);

t_domain_get p_domain_get = nullptr;
t_domain_get_assemblies p_domain_get_assemblies = nullptr;
t_assembly_get_image p_assembly_get_image = nullptr;
t_class_from_name p_class_from_name = nullptr;
t_class_get_method_from_name p_class_get_method_from_name = nullptr;
t_resolve_icall p_resolve_icall = nullptr;
t_thread_attach p_thread_attach = nullptr;

void* il2cppDomain = nullptr;

// icalls: ТОЛЬКО параметры метода (без MethodInfo)
typedef void (*t_getPos)(void*, void*);              // self, out
typedef void (*t_getMatrix)(void*, void*);           // self, out
typedef int  (*t_getPix)(void*);                     // self
typedef bool (*t_isActive)(void*);                   // self
typedef bool (*t_rendEnabled)(void*);                // self
typedef void* (*t_getMain)(void*);                   // static: mi? НЕТ — static, но в Frida getMainMI передавался

typedef void (*t_glBegin)(int);
typedef void (*t_glEnd)();
typedef void (*t_glVertex3)(float,float,float);
typedef void (*t_glImmColor)(float,float,float,float);
typedef void (*t_glPush)();
typedef void (*t_glPop)();
typedef void (*t_glLoadPixelMatrix)(float,float,float,float);

t_getPos p_getPosInjected = nullptr;
t_getMatrix p_getW2C = nullptr;
t_getMatrix p_getProj = nullptr;
t_getPix p_getPW = nullptr;
t_getPix p_getPH = nullptr;
t_isActive p_isActive = nullptr;
t_rendEnabled p_rendEnabled = nullptr;
t_glBegin p_glBegin = nullptr;
t_glEnd p_glEnd = nullptr;
t_glVertex3 p_glVertex3 = nullptr;
t_glImmColor p_glImmColor = nullptr;
t_glPush p_glPush = nullptr;
t_glPop p_glPop = nullptr;
t_glLoadPixelMatrix p_glLoadPixelMatrix = nullptr;

// указатели methodPointer для managed-методов (нужны только для хука/вызова через указатель)
void* p_getBonesPtr = nullptr;       // *(void**)get_bones_mi
void* p_getMainPtr = nullptr;        // *(void**)get_main_mi
void* p_getMainMI = nullptr;         // MethodInfo* — нужен для вызова static get_main (по Frida)

// ---------- состояние ----------
float gView[16] = {0};
float gProj[16] = {0};
int gW = 2400, gH = 1080;
bool gCamReady = false;
void* gMainCamera = nullptr;

struct BotEntity {
    void* bonesArr;
    int blen;
};
std::vector<BotEntity> gBots;

// ---------- il2cpp ----------
void initIl2cpp() {
    void* h = dlopen("libil2cpp.so", RTLD_LAZY);
    if (!h) { __android_log_print(ANDROID_LOG_ERROR, "Mod_Menu", "dlopen fail"); return; }
    p_domain_get = (t_domain_get)dlsym(h, "il2cpp_domain_get");
    p_domain_get_assemblies = (t_domain_get_assemblies)dlsym(h, "il2cpp_domain_get_assemblies");
    p_assembly_get_image = (t_assembly_get_image)dlsym(h, "il2cpp_assembly_get_image");
    p_class_from_name = (t_class_from_name)dlsym(h, "il2cpp_class_from_name");
    p_class_get_method_from_name = (t_class_get_method_from_name)dlsym(h, "il2cpp_class_get_method_from_name");
    p_resolve_icall = (t_resolve_icall)dlsym(h, "il2cpp_resolve_icall");
    p_thread_attach = (t_thread_attach)dlsym(h, "il2cpp_thread_attach");

    if (!p_domain_get || !p_thread_attach) return;
    il2cppDomain = p_domain_get();
    if (!il2cppDomain) return;
    p_thread_attach(il2cppDomain);
}

void* findClass(const char* ns, const char* name) {
    if (!il2cppDomain || !p_domain_get_assemblies || !p_assembly_get_image || !p_class_from_name) return nullptr;
    size_t size = 0;
    void** assemblies = p_domain_get_assemblies(il2cppDomain, &size);
    if (!assemblies) return nullptr;
    for (size_t i = 0; i < size; i++) {
        void* a = assemblies[i];
        if (!a) continue;
        void* img = p_assembly_get_image(a);
        if (!img) continue;
        void* cls = p_class_from_name(img, ns, name);
        if (cls) return cls;
    }
    return nullptr;
}

void* getMethodMI(void* cls, const char* name, int argc) {
    if (!cls || !p_class_get_method_from_name) return nullptr;
    return p_class_get_method_from_name(cls, name, argc);
}

void* getMethodPtr(void* cls, const char* name, int argc) {
    void* mi = getMethodMI(cls, name, argc);
    if (!mi) return nullptr;
    return *(void**)mi;
}

// ---------- проекция ----------
bool project(const float v[16], const float p[16], int W, int H, float x, float y, float z, float &sx, float &sy) {
    float vx = v[0]*x + v[4]*y + v[8]*z  + v[12];
    float vy = v[1]*x + v[5]*y + v[9]*z  + v[13];
    float vz = v[2]*x + v[6]*y + v[10]*z + v[14];
    float vw = v[3]*x + v[7]*y + v[11]*z + v[15];

    float cx = p[0]*vx + p[4]*vy + p[8]*vz  + p[12]*vw;
    float cy = p[1]*vx + p[5]*vy + p[9]*vz  + p[13]*vw;
    float cz = p[2]*vx + p[6]*vy + p[10]*vz + p[14]*vw;
    float cw = p[3]*vx + p[7]*vy + p[11]*vz + p[15]*vw;

    if (cw < 0.001f) return false;
    if (std::isnan(cw) || std::isinf(cw)) return false;
    float nx = cx / cw;
    float ny = cy / cw;
    sx = (nx + 1.0f) * 0.5f * W;
    sy = (1.0f - ny) * 0.5f * H;
    if (std::isnan(sx) || std::isnan(sy) || std::isinf(sx) || std::isinf(sy)) return false;
    if (sx < -10000 || sx > 10000 || sy < -10000 || sy > 10000) return false;
    return true;
}

// ---------- рисование (один-в-один с Frida) ----------
static const int BONE_PAIRS[][2] = {
    {0,1},{1,2},{2,3},{3,4},{4,5},{5,6},
    {4,8},{8,9},{9,10},{10,11},
    {4,41},{41,42},{42,43},{43,44},
    {0,80},{80,81},{81,82},{82,83},
    {0,89},{89,90},{90,91},{91,92},
};

const int LINE_THICK = 2;
const float Z_DEPTH = 0.0f;

void thickLine(float x1, float y1, float x2, float y2) {
    for (int dx = -LINE_THICK; dx <= LINE_THICK; dx++)
        for (int dy = -LINE_THICK; dy <= LINE_THICK; dy++) {
            p_glVertex3(x1 + dx, y1 + dy, Z_DEPTH);
            p_glVertex3(x2 + dx, y2 + dy, Z_DEPTH);
        }
}

void drawEsp() {
    if (!espEnabled || !gCamReady || gBots.empty()) return;
    if (!p_glBegin || !p_glEnd || !p_glVertex3 || !p_glImmColor || !p_glPush || !p_glPop || !p_glLoadPixelMatrix) return;

    p_glPush();
    p_glLoadPixelMatrix(0, (float)gW, (float)gH, 0);
    p_glBegin(1);
    p_glImmColor(1.0f, 0.25f, 0.25f, 1.0f);

    for (auto &e : gBots) {
        float pos[99][3];
        int blen = e.blen < 99 ? e.blen : 99;
        memset(pos, 0, sizeof(pos));

        for (int b = 0; b < blen; b++) {
            void* tr = *(void**)((uintptr_t)e.bonesArr + 0x20 + b * 8);
            if (!tr) continue;
            float p3[3] = {0,0,0};
            if (p_getPosInjected) p_getPosInjected(tr, p3);
            pos[b][0] = p3[0]; pos[b][1] = p3[1]; pos[b][2] = p3[2];
        }

        float sx[99], sy[99];
        bool ok[99];
        for (int i = 0; i < 99; i++) {
            if (pos[i][0] == 0 && pos[i][1] == 0 && pos[i][2] == 0) { ok[i] = false; continue; }
            float x, y;
            if (project(gView, gProj, gW, gH, pos[i][0], pos[i][1], pos[i][2], x, y)) {
                sx[i] = x; sy[i] = y; ok[i] = true;
            } else ok[i] = false;
        }
        for (auto &pair : BONE_PAIRS) {
            if (!ok[pair[0]] || !ok[pair[1]]) continue;
            thickLine(sx[pair[0]], sy[pair[0]], sx[pair[1]], sy[pair[1]]);
        }
    }

    p_glEnd();
    p_glPop();
}

// ---------- вспомогательные проверки (как в Frida) ----------
bool isSMR(void* p) {
    if (!p) return false;
    // Простая проверка: читаем class, но нам нужно il2cpp_object_get_class + class_is_assignable.
    // Упрощаем: проверяем, что указатель не null и читается — этого достаточно для отбора _body.
    // Более точную проверку можно добавить, но в Frida она работала через obj_get_class.
    return true;
}

void* pickBody(void* skel) {
    if (!skel) return nullptr;
    size_t offs[] = {0x240, 0x248, 0x368, 0x370};
    for (auto off : offs) {
        void* p = *(void**)((uintptr_t)skel + off);
        if (p) return p;
    }
    return nullptr;
}

bool getBonesArray(void* bodyPtr, void*& outArr, int& outLen) {
    if (!bodyPtr || !p_getBonesPtr) return false;
    typedef void* (*t_getBones)(void*);  // instance: только self, БЕЗ MethodInfo
    t_getBones fn = (t_getBones)p_getBonesPtr;
    void* arr = fn(bodyPtr);
    if (!arr) return false;
    int len = *(int*)((uintptr_t)arr + 0x18);
    if (len < 10 || len > 250) return false;
    outArr = arr;
    outLen = len;
    return true;
}

// ---------- хуки ----------
typedef void (*t_camRender)(void*, void*);
t_camRender orig_camRender = nullptr;

void hook_camRender(void* cam, void* mi) {
    if (orig_camRender) orig_camRender(cam, mi);

    if (!espEnabled || !cam) return;
    if (!p_getW2C || !p_getProj) return;

    // matrix, W/H — как в Frida, без MethodInfo
    p_getW2C(cam, gView);
    p_getProj(cam, gProj);
    if (p_getPW) gW = p_getPW(cam);
    if (p_getPH) gH = p_getPH(cam);
    gCamReady = true;
    drawEsp();
}

typedef void (*t_update)(void*, void*);
t_update orig_botUpdate = nullptr;

void hook_botUpdate(void* instance, void* mi) {
    if (orig_botUpdate) orig_botUpdate(instance, mi);

    if (!instance || !espEnabled) return;

    gBots.clear();
    void* list = *(void**)((uintptr_t)instance + 0x28);
    if (!list) return;
    void* items = *(void**)((uintptr_t)list + 0x10);
    int count = *(int*)((uintptr_t)list + 0x18);
    if (!items || count <= 0 || count > 100) return;

    int lim = count < 20 ? count : 20;
    for (int i = 0; i < lim; i++) {
        void* bot = *(void**)((uintptr_t)items + 0x20 + i * 8);
        if (!bot) continue;
        void* skel = *(void**)((uintptr_t)bot + 0x50);
        if (!skel) continue;
        void* body = pickBody(skel);
        if (!body) continue;
        void* bonesArr = nullptr;
        int blen = 0;
        if (!getBonesArray(body, bonesArr, blen)) continue;
        BotEntity e;
        e.bonesArr = bonesArr;
        e.blen = blen;
        gBots.push_back(e);
    }
    static int lastCount = -1;
    if (lastCount != (int)gBots.size()) {
        __android_log_print(ANDROID_LOG_INFO, "Mod_Menu", "bots=%zu", gBots.size());
        lastCount = (int)gBots.size();
    }
}

// ---------- меню ----------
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
    switch (featNum) {
        case 0:
            espEnabled = (boolean != 0);
            __android_log_print(ANDROID_LOG_INFO, "Mod_Menu", "ESP=%d", espEnabled);
            break;
        default:
            break;
    }
}

// ---------- hack_thread ----------
void hack_thread() {
    while (!isLibraryLoaded(targetLibName)) sleep(1);
    sleep(10);

    initIl2cpp();
    if (!il2cppDomain) { __android_log_print(ANDROID_LOG_ERROR, "Mod_Menu", "domain null"); return; }
    if (!p_resolve_icall) { __android_log_print(ANDROID_LOG_ERROR, "Mod_Menu", "resolve null"); return; }

    p_getPosInjected = (t_getPos)p_resolve_icall("UnityEngine.Transform::get_position_Injected");
    p_getW2C = (t_getMatrix)p_resolve_icall("UnityEngine.Camera::get_worldToCameraMatrix_Injected");
    p_getProj = (t_getMatrix)p_resolve_icall("UnityEngine.Camera::get_projectionMatrix_Injected");
    p_glBegin = (t_glBegin)p_resolve_icall("UnityEngine.GL::Begin");
    p_glEnd = (t_glEnd)p_resolve_icall("UnityEngine.GL::End");
    p_glVertex3 = (t_glVertex3)p_resolve_icall("UnityEngine.GL::Vertex3");
    p_glImmColor = (t_glImmColor)p_resolve_icall("UnityEngine.GL::ImmediateColor");
    p_glPush = (t_glPush)p_resolve_icall("UnityEngine.GL::PushMatrix");
    p_glPop = (t_glPop)p_resolve_icall("UnityEngine.GL::PopMatrix");
    p_glLoadPixelMatrix = (t_glLoadPixelMatrix)p_resolve_icall("UnityEngine.GL::GLLoadPixelMatrixScript");

    __android_log_print(ANDROID_LOG_INFO, "Mod_Menu", "icalls: pos=%p w2c=%p proj=%p glBegin=%p glV=%p glL=%p",
        p_getPosInjected, p_getW2C, p_getProj, p_glBegin, p_glVertex3, p_glLoadPixelMatrix);

    // SkinnedMeshRenderer.get_bones
    void* smrCls = findClass("UnityEngine", "SkinnedMeshRenderer");
    if (smrCls) {
        p_getBonesPtr = getMethodPtr(smrCls, "get_bones", 0);
        __android_log_print(ANDROID_LOG_INFO, "Mod_Menu", "get_bones ptr=%p", p_getBonesPtr);
    }

    // Camera.get_pixelWidth/Height, get_main
    void* camCls = findClass("UnityEngine", "Camera");
    if (camCls) {
        p_getPW = (t_getPix)getMethodPtr(camCls, "get_pixelWidth", 0);
        p_getPH = (t_getPix)getMethodPtr(camCls, "get_pixelHeight", 0);
        p_getMainMI = getMethodMI(camCls, "get_main", 0);
        __android_log_print(ANDROID_LOG_INFO, "Mod_Menu", "cam pw=%p ph=%p get_main=%p", p_getPW, p_getPH, p_getMainMI);

        void* renderPtr = getMethodPtr(camCls, "Render", 0);
        if (renderPtr) {
            DobbyHook(renderPtr, (void*)hook_camRender, (void**)&orig_camRender);
            __android_log_print(ANDROID_LOG_INFO, "Mod_Menu", "Camera.Render hooked");
        }
    }

    // BotDirector.Update
    void* botDirCls = findClass("ScarletWork.Training", "BotDirector");
    if (botDirCls) {
        void* botUpdatePtr = getMethodPtr(botDirCls, "Update", 0);
        if (botUpdatePtr) {
            DobbyHook(botUpdatePtr, (void*)hook_botUpdate, (void**)&orig_botUpdate);
            __android_log_print(ANDROID_LOG_INFO, "Mod_Menu", "BotDirector.Update hooked");
        }
    }

    __android_log_print(ANDROID_LOG_INFO, "Mod_Menu", "ESP init done");
}

__attribute__((constructor))
void lib_main() {
    std::thread(hack_thread).detach();
}
