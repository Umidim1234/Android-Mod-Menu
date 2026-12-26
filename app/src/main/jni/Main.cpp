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
#include "Includes/Logger.h"
#include "Includes/obfuscate.h"
#include "Includes/Utils.hpp"
#include "Menu/Menu.hpp"
#include "Menu/Jni.hpp"
#include "Includes/Macros.h"
#include "dobby.h"

// =========================
// НАСТРОЙКИ / ФЛАГИ
// =========================
bool espEnabled = false;

#define targetLibName OBFUSCATE("libil2cpp.so")

// =========================
// IL2CPP API (dlsym)
// =========================
typedef void* (*t_il2cpp_domain_get)();
typedef void** (*t_il2cpp_domain_get_assemblies)(void* domain, size_t* size);
typedef void* (*t_il2cpp_assembly_get_image)(void* assembly);
typedef void* (*t_il2cpp_class_from_name)(void* image, const char* ns, const char* name);
typedef void* (*t_il2cpp_class_get_method_from_name)(void* klass, const char* name, int argc);
typedef void* (*t_il2cpp_resolve_icall)(const char* name);
typedef void* (*t_il2cpp_thread_attach)(void* domain);

t_il2cpp_domain_get           p_domain_get = nullptr;
t_il2cpp_domain_get_assemblies p_domain_get_assemblies = nullptr;
t_il2cpp_assembly_get_image   p_assembly_get_image = nullptr;
t_il2cpp_class_from_name      p_class_from_name = nullptr;
t_il2cpp_class_get_method_from_name p_class_get_method_from_name = nullptr;
t_il2cpp_resolve_icall        p_resolve_icall = nullptr;
t_il2cpp_thread_attach        p_thread_attach = nullptr;

void* il2cppDomain = nullptr;

void initIl2cpp() {
    void* h = dlopen(OBFUSCATE("libil2cpp.so"), RTLD_LAZY);
    if (!h) return;
    p_domain_get = (t_il2cpp_domain_get)dlsym(h, "il2cpp_domain_get");
    p_domain_get_assemblies = (t_il2cpp_domain_get_assemblies)dlsym(h, "il2cpp_domain_get_assemblies");
    p_assembly_get_image = (t_il2cpp_assembly_get_image)dlsym(h, "il2cpp_assembly_get_image");
    p_class_from_name = (t_il2cpp_class_from_name)dlsym(h, "il2cpp_class_from_name");
    p_class_get_method_from_name = (t_il2cpp_class_get_method_from_name)dlsym(h, "il2cpp_class_get_method_from_name");
    p_resolve_icall = (t_il2cpp_resolve_icall)dlsym(h, "il2cpp_resolve_icall");
    p_thread_attach = (t_il2cpp_thread_attach)dlsym(h, "il2cpp_thread_attach");
    if (p_domain_get) {
        il2cppDomain = p_domain_get();
        if (p_thread_attach) p_thread_attach(il2cppDomain);
    }
}

void* findClass(const char* ns, const char* name) {
    if (!p_domain_get || !p_domain_get_assemblies || !p_assembly_get_image || !p_class_from_name) return nullptr;
    size_t size = 0;
    void** assemblies = p_domain_get_assemblies(il2cppDomain, &size);
    for (size_t i = 0; i < size; i++) {
        void* asm_ = assemblies[i];
        if (!asm_) continue;
        void* img = p_assembly_get_image(asm_);
        if (!img) continue;
        void* cls = p_class_from_name(img, ns, name);
        if (cls) return cls;
    }
    return nullptr;
}

void* getMethodPtr(void* cls, const char* name, int argc) {
    if (!cls || !p_class_get_method_from_name) return nullptr;
    void* mi = p_class_get_method_from_name(cls, name, argc);
    if (!mi) return nullptr;
    return *(void**)mi;  // methodPointer at +0x0
}

// =========================
// ICALLS Unity (функции)
// =========================
typedef void (*t_getPos)(void* transform, void* outVec3);
typedef void (*t_getMatrix)(void* camera, void* outMat);
typedef int  (*t_getPixel)(void* camera);

t_getPos p_getPosInjected = nullptr;
t_getMatrix p_getW2C = nullptr;
t_getMatrix p_getProj = nullptr;

typedef void (*t_glBegin)(int);
typedef void (*t_glEnd)();
typedef void (*t_glVertex3)(float,float,float);
typedef void (*t_glImmColor)(float,float,float,float);
typedef void (*t_glPush)();
typedef void (*t_glPop)();
typedef void (*t_glLoadPixelMatrix)(float,float,float,float);

t_glBegin p_glBegin = nullptr;
t_glEnd p_glEnd = nullptr;
t_glVertex3 p_glVertex3 = nullptr;
t_glImmColor p_glImmColor = nullptr;
t_glPush p_glPush = nullptr;
t_glPop p_glPop = nullptr;
t_glLoadPixelMatrix p_glLoadPixelMatrix = nullptr;

// =========================
// Камера (FireOnPostRender)
// =========================
void* gCameraMain = nullptr;         // Camera*
void* gCameraMainMI = nullptr;       // MethodInfo* get_main
float gView[16], gProj[16];
int gW = 0, gH = 0;
bool gCamReady = false;

// BotDirector
void* gBotDirClass = nullptr;
void* gBotUpdatePtr = nullptr;

// локальный игрок
void* gLocalPlayerClass = nullptr;
void* gLocalUpdatePtr = nullptr;

// бот: массив Transform[]
struct BotBones {
    float pos[99 * 3];
    bool used;
};
std::vector<BotBones> gBots;

// =========================
// проекция
// =========================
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
    float nx = cx / cw;
    float ny = cy / cw;
    sx = (nx + 1.0f) * 0.5f * W;
    sy = (1.0f - ny) * 0.5f * H;
    return true;
}

// =========================
// Рисование скелета
// =========================
static const int BONE_PAIRS[][2] = {
    {0,1},{1,2},{2,3},{3,4},{4,5},{5,6},
    {4,8},{8,9},{9,10},{10,11},
    {4,41},{41,42},{42,43},{43,44},
    {0,80},{80,81},{81,82},{82,83},
    {0,89},{89,90},{90,91},{91,92},
};

void drawEsp() {
    if (!espEnabled || !gCamReady || gBots.empty()) return;
    if (!p_glBegin || !p_glEnd || !p_glVertex3 || !p_glImmColor || !p_glPush || !p_glPop || !p_glLoadPixelMatrix) return;

    p_glPush();
    p_glLoadPixelMatrix(0, (float)gW, (float)gH, 0);
    p_glBegin(1);
    p_glImmColor(1.0f, 0.25f, 0.25f, 1.0f);

    for (auto &bot : gBots) {
        float sx[99], sy[99];
        bool ok[99];
        for (int i = 0; i < 99; i++) {
            float wx = bot.pos[i*3], wy = bot.pos[i*3+1], wz = bot.pos[i*3+2];
            if (wx == 0 && wy == 0 && wz == 0) { ok[i] = false; continue; }
            float x, y;
            if (project(gView, gProj, gW, gH, wx, wy, wz, x, y)) {
                sx[i] = x; sy[i] = y; ok[i] = true;
            } else ok[i] = false;
        }
        for (auto &pair : BONE_PAIRS) {
            if (!ok[pair[0]] || !ok[pair[1]]) continue;
            p_glVertex3(sx[pair[0]], sy[pair[0]], -1.0f);
            p_glVertex3(sx[pair[1]], sy[pair[1]], -1.0f);
        }
    }

    p_glEnd();
    p_glPop();
}

// =========================
// Хуки
// =========================

// Camera.FireOnPostRender
typedef void (*t_firePost)(void* cam, void* mi);
t_firePost orig_firePost = nullptr;

void hook_firePost(void* cam, void* mi) {
    if (cam && cam == gCameraMain) {
        if (p_getW2C) p_getW2C(cam, gView);
        if (p_getProj) p_getProj(cam, gProj);
        gW = 1800; // fallback — можно уточнить через pixelWidth
        gH = 1080;
        // попробуем вызвать get_pixelWidth / get_pixelHeight через methodPointer
        // (если не получится — W/H hardcode или через ivec)
        gCamReady = true;
        drawEsp();
    }
    if (orig_firePost) orig_firePost(cam, mi);
}

// BotDirector.Update
typedef void (*t_update)(void* instance);
t_update orig_botUpdate = nullptr;

void hook_botUpdate(void* instance) {
    if (instance && espEnabled) {
        gBots.clear();
        // _bots at +0x28 (List<ArenaBot>)
        void* list = *(void**)((uintptr_t)instance + 0x28);
        if (list) {
            void* items = *(void**)((uintptr_t)list + 0x10);
            int count = *(int*)((uintptr_t)list + 0x18);
            if (items && count > 0) {
                int lim = count < 16 ? count : 16;
                for (int i = 0; i < lim; i++) {
                    void* bot = *(void**)((uintptr_t)items + 0x20 + i * 8);
                    if (!bot) continue;
                    int hp = *(int*)((uintptr_t)bot + 0x94);
                    if (hp <= 0) continue;
                    void* skel = *(void**)((uintptr_t)bot + 0x50);
                    if (!skel) continue;
                    void* body = *(void**)((uintptr_t)skel + 0x240);
                    if (!body) body = *(void**)((uintptr_t)skel + 0x368);
                    if (!body) continue;
                    // get_bones
                    void* bonesArr = nullptr;
                    if (p_getPosInjected) {
                        // вызов get_bones у SkinnedMeshRenderer
                        static void* smrBonesMI = nullptr;
                        if (!smrBonesMI) {
                            void* smrCls = findClass("UnityEngine", "SkinnedMeshRenderer");
                            smrBonesMI = getMethodPtr(smrCls, "get_bones", 0);
                        }
                        if (smrBonesMI) {
                            typedef void* (*t_getBones)(void*, void*);
                            t_getBones fn = (t_getBones)smrBonesMI;
                            bonesArr = fn(body, nullptr);
                        }
                    }
                    if (!bonesArr) continue;
                    int len = *(int*)((uintptr_t)bonesArr + 0x18);
                    if (len < 99) continue;
                    BotBones bb;
                    memset(bb.pos, 0, sizeof(bb.pos));
                    for (int b = 0; b < 99; b++) {
                        void* tr = *(void**)((uintptr_t)bonesArr + 0x20 + b * 8);
                        if (!tr) continue;
                        float pos[3] = {0,0,0};
                        p_getPosInjected(tr, pos);
                        bb.pos[b*3] = pos[0];
                        bb.pos[b*3+1] = pos[1];
                        bb.pos[b*3+2] = pos[2];
                    }
                    gBots.push_back(bb);
                }
            }
        }
    }
    if (orig_botUpdate) orig_botUpdate(instance);
}

// =========================
// Меню
// =========================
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
            break;
        default:
            break;
    }
}

// =========================
// Инициализация
// =========================
void hack_thread() {
    while (!isLibraryLoaded(targetLibName)) sleep(1);

    initIl2cpp();
    if (!il2cppDomain) return;

    p_getPosInjected = (t_getPos)p_resolve_icall("UnityEngine.Transform::get_position_Injected");
    p_getW2C = (t_getMatrix)p_resolve_icall("UnityEngine.Camera::get_worldToCameraMatrix_Injected");
    p_getProj = (t_getMatrix)p_resolve_icall("UnityEngine.Camera::get_projectionMatrix_Injected");

    p_glBegin = (t_glBegin)p_resolve_icall("UnityEngine.GL::Begin");
    p_glEnd   = (t_glEnd)p_resolve_icall("UnityEngine.GL::End");
    p_glVertex3 = (t_glVertex3)p_resolve_icall("UnityEngine.GL::Vertex3");
    p_glImmColor = (t_glImmColor)p_resolve_icall("UnityEngine.GL::ImmediateColor");
    p_glPush = (t_glPush)p_resolve_icall("UnityEngine.GL::PushMatrix");
    p_glPop  = (t_glPop)p_resolve_icall("UnityEngine.GL::PopMatrix");
    p_glLoadPixelMatrix = (t_glLoadPixelMatrix)p_resolve_icall("UnityEngine.GL::GLLoadPixelMatrixScript");

    // Camera.get_main — static managed
    void* camCls = findClass("UnityEngine", "Camera");
    if (camCls) {
        gCameraMainMI = getMethodPtr(camCls, "get_main", 0);
        // hook FireOnPostRender
        void* fireMI = getMethodPtr(camCls, "FireOnPostRender", 1);
        if (fireMI) {
            void* fp = fireMI;
            if (DobbyHook(fp, (void*)hook_firePost, (void**)&orig_firePost) == 0) {
                LOGI(OBFUSCATE("Hooked FireOnPostRender"));
            }
        }
    }

    // BotDirector
    gBotDirClass = findClass("ScarletWork.Training", "BotDirector");
    if (gBotDirClass) {
        gBotUpdatePtr = getMethodPtr(gBotDirClass, "Update", 0);
        if (gBotUpdatePtr) {
            if (DobbyHook(gBotUpdatePtr, (void*)hook_botUpdate, (void**)&orig_botUpdate) == 0) {
                LOGI(OBFUSCATE("Hooked BotDirector.Update"));
            }
        }
    }

    LOGI(OBFUSCATE("ESP init done"));
}

__attribute__((constructor))
void lib_main() {
    std::thread(hack_thread).detach();
}
