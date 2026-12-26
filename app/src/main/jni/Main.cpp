// app/src/main/jni/Main.cpp
#include <android/log.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "dobby.h"
#include "Includes/Logger.h"
#include "Includes/obfuscate.h"
#include "Includes/Utils.hpp"
#include "Includes/Macros.h"
#include "Menu/Menu.hpp"
#include "Menu/Jni.hpp"

namespace {

constexpr const char* kLogTag = "RigVisualizer";

#define RV_LOGI(...) __android_log_print(ANDROID_LOG_INFO, kLogTag, __VA_ARGS__)
#define RV_LOGW(...) __android_log_print(ANDROID_LOG_WARN, kLogTag, __VA_ARGS__)
#define RV_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kLogTag, __VA_ARGS__)

struct Il2CppDomain;
struct Il2CppAssembly;
struct Il2CppImage;
struct Il2CppClass;
struct MethodInfo;
struct Il2CppThread;

struct Vec3 { float x, y, z; };
struct Vec2 { float x, y; };
struct Mat4x4 { float m[16]; };
struct LineSegment { Vec2 a, b; };

struct MapRegion {
    uintptr_t start;
    uintptr_t end;
    bool readable;
};

using fn_domain_get = Il2CppDomain* (*)();
using fn_domain_get_assemblies = const Il2CppAssembly** (*)(const Il2CppDomain*, size_t*);
using fn_domain_assembly_open = const Il2CppAssembly* (*)(const Il2CppDomain*, const char*);
using fn_assembly_get_image = const Il2CppImage* (*)(const Il2CppAssembly*);
using fn_class_from_name = Il2CppClass* (*)(const Il2CppImage*, const char*, const char*);
using fn_class_get_method_from_name = const MethodInfo* (*)(Il2CppClass*, const char*, int);
using fn_class_get_name = const char* (*)(const Il2CppClass*);
using fn_resolve_icall = void* (*)(const char*);
using fn_thread_attach = Il2CppThread* (*)(Il2CppDomain*);

using fn_cam_get_dim = int (*)(void* self, const MethodInfo* method);
using fn_cam_get_main = void* (*)(const MethodInfo* method);
using fn_cam_fire_post_render = void (*)(void* cam, const MethodInfo* method);
using fn_smr_get_bones = void* (*)(void* self, const MethodInfo* method);
using fn_bot_update = void (*)(void* self, const MethodInfo* method);

using fn_transform_get_pos_injected = void (*)(void* self, Vec3* out);
using fn_cam_matrix_injected = void (*)(void* self, Mat4x4* out);
using fn_gl_begin = void (*)(int);
using fn_gl_end = void (*)();
using fn_gl_vertex3 = void (*)(float, float, float);
using fn_gl_color = void (*)(float, float, float, float);
using fn_gl_push_matrix = void (*)();
using fn_gl_pop_matrix = void (*)();
using fn_gl_load_pixel_matrix = void (*)(float, float, float, float);

struct Il2CppApi {
    fn_domain_get domain_get = nullptr;
    fn_domain_get_assemblies domain_get_assemblies = nullptr;
    fn_domain_assembly_open domain_assembly_open = nullptr;
    fn_assembly_get_image assembly_get_image = nullptr;
    fn_class_from_name class_from_name = nullptr;
    fn_class_get_method_from_name class_get_method_from_name = nullptr;
    fn_class_get_name class_get_name = nullptr;
    fn_resolve_icall resolve_icall = nullptr;
    fn_thread_attach thread_attach = nullptr;
};

struct GameBindings {
    const MethodInfo* mi_cam_pixel_w = nullptr;
    const MethodInfo* mi_cam_pixel_h = nullptr;
    const MethodInfo* mi_cam_get_main = nullptr;
    const MethodInfo* mi_cam_fire_post_render = nullptr;
    const MethodInfo* mi_smr_get_bones = nullptr;
    const MethodInfo* mi_bot_update = nullptr;

    fn_cam_get_dim cam_pixel_w = nullptr;
    fn_cam_get_dim cam_pixel_h = nullptr;
    fn_cam_get_main cam_get_main = nullptr;
    fn_cam_fire_post_render orig_cam_fire_post_render = nullptr;
    fn_smr_get_bones smr_get_bones = nullptr;
    fn_bot_update orig_bot_update = nullptr;

    fn_transform_get_pos_injected transform_get_pos_injected = nullptr;
    fn_cam_matrix_injected cam_world_to_cam_injected = nullptr;
    fn_cam_matrix_injected cam_proj_injected = nullptr;

    fn_gl_begin gl_begin = nullptr;
    fn_gl_end gl_end = nullptr;
    fn_gl_vertex3 gl_vertex3 = nullptr;
    fn_gl_color gl_color = nullptr;
    fn_gl_push_matrix gl_push_matrix = nullptr;
    fn_gl_pop_matrix gl_pop_matrix = nullptr;
    fn_gl_load_pixel_matrix gl_load_pixel_matrix = nullptr;
};

std::atomic<bool> g_esp_enabled{false};
std::atomic<bool> g_init_started{false};
std::atomic<bool> g_hooks_ready{false};
std::atomic<uintptr_t> g_bot_director{0};
std::atomic<uint64_t> g_bot_ticks{0};
std::atomic<uint64_t> g_render_frames{0};

Il2CppDomain* g_domain = nullptr;
Il2CppApi g_il2cpp{};
GameBindings g_bindings{};

std::mutex g_maps_mtx;
std::vector<MapRegion> g_maps_cache;
std::chrono::steady_clock::time_point g_maps_last_refresh{};

constexpr std::array<std::pair<int, int>, 22> kBonePairs = {{
    {0, 1}, {1, 2}, {2, 3}, {3, 4}, {4, 5}, {5, 6},
    {4, 8}, {8, 9}, {9, 10}, {10, 11},
    {4, 41}, {41, 42}, {42, 43}, {43, 44},
    {0, 80}, {80, 81}, {81, 82}, {82, 83},
    {0, 89}, {89, 90}, {90, 91}, {91, 92}
}};

// Подтверждено по dump.cs для R_9c940900adee471fb191663c9b15385e
constexpr std::array<uintptr_t, 8> kBodyOffsets = {
    0x240, 0x248, 0x338, 0x3a8, 0x878, 0x920, 0x940, 0xa58
};

inline uintptr_t StripTbi(uintptr_t addr) {
    return addr & 0x00FFFFFFFFFFFFFFULL;
}

void RefreshMapsCache() {
    std::vector<MapRegion> regions;
    std::ifstream ifs("/proc/self/maps");
    std::string line;
    while (std::getline(ifs, line)) {
        uintptr_t start = 0, end = 0;
        char perms[8] = {0};
        if (std::sscanf(line.c_str(), "%lx-%lx %7s", &start, &end, perms) == 3) {
            regions.push_back(MapRegion{StripTbi(start), StripTbi(end), perms[0] == 'r'});
        }
    }
    std::lock_guard<std::mutex> lock(g_maps_mtx);
    g_maps_cache = std::move(regions);
    g_maps_last_refresh = std::chrono::steady_clock::now();
}

bool IsReadableRange(uintptr_t raw_addr, size_t len) {
    if (raw_addr == 0 || len == 0) return false;
    const uintptr_t addr = StripTbi(raw_addr);
    if (addr > UINTPTR_MAX - len) return false;

    const long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) return false;
    const uintptr_t page_mask = ~static_cast<uintptr_t>(page_sz - 1);
    const uintptr_t page_start = addr & page_mask;
    const uintptr_t page_end = (addr + len - 1) & page_mask;
    const size_t page_count = ((page_end - page_start) / static_cast<size_t>(page_sz)) + 1;

    bool in_readable_map = false;
    {
        std::lock_guard<std::mutex> lock(g_maps_mtx);
        const auto now = std::chrono::steady_clock::now();
        if (g_maps_cache.empty() || (now - g_maps_last_refresh) > std::chrono::seconds(5)) {
            g_maps_mtx.unlock();
            RefreshMapsCache();
            g_maps_mtx.lock();
        }
        for (const auto& r : g_maps_cache) {
            if (r.readable && page_start >= r.start &&
                (page_end + static_cast<uintptr_t>(page_sz)) <= r.end) {
                in_readable_map = true;
                break;
            }
        }
    }
    if (!in_readable_map) return false;

    std::vector<unsigned char> vec(page_count, 0);
    if (mincore(reinterpret_cast<void*>(page_start),
                page_count * static_cast<size_t>(page_sz),
                vec.data()) != 0) {
        return false;
    }
    for (unsigned char v : vec) {
        if ((v & 0x1) == 0) return false;
    }
    return true;
}

bool IsValidAlignedPtr(uintptr_t raw_addr, size_t align = alignof(uintptr_t)) {
    const uintptr_t addr = StripTbi(raw_addr);
    return addr != 0 && (addr % align) == 0 && IsReadableRange(addr, sizeof(uintptr_t));
}

template <typename T>
bool SafeRead(uintptr_t raw_addr, T& out) {
    const uintptr_t addr = StripTbi(raw_addr);
    if (addr == 0 || (addr % alignof(T)) != 0 || !IsReadableRange(addr, sizeof(T))) {
        return false;
    }
    std::memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
    return true;
}

bool ReadPtr(uintptr_t base, uintptr_t offset, uintptr_t& out) {
    if (!IsValidAlignedPtr(base)) return false;
    uintptr_t val = 0;
    if (!SafeRead<uintptr_t>(StripTbi(base) + offset, val)) return false;
    out = StripTbi(val);
    return true;
}

bool ReadInt(uintptr_t base, uintptr_t offset, int32_t& out) {
    if (!IsValidAlignedPtr(base)) return false;
    return SafeRead<int32_t>(StripTbi(base) + offset, out);
}

bool IsAliveUnityObject(uintptr_t obj) {
    uintptr_t klass = 0, cached_ptr = 0;
    return IsValidAlignedPtr(obj) &&
           ReadPtr(obj, 0x0, klass) && IsValidAlignedPtr(klass) &&
           ReadPtr(obj, 0x10, cached_ptr) && cached_ptr != 0;
}

const char* GetObjectClassName(uintptr_t obj) {
    uintptr_t klass = 0;
    if (!g_il2cpp.class_get_name || !ReadPtr(obj, 0x0, klass) || !IsValidAlignedPtr(klass)) {
        return nullptr;
    }
    return g_il2cpp.class_get_name(reinterpret_cast<const Il2CppClass*>(klass));
}

bool AreMatrixFloatsFinite(const Mat4x4& m) {
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(m.m[i])) return false;
    }
    return true;
}

bool WorldToScreen(const Vec3& w, const Mat4x4& v, const Mat4x4& p,
                   float width, float height, Vec2& out) {
    if (!std::isfinite(w.x) || !std::isfinite(w.y) || !std::isfinite(w.z)) return false;

    const float vx = v.m[0] * w.x + v.m[4] * w.y + v.m[8] * w.z + v.m[12];
    const float vy = v.m[1] * w.x + v.m[5] * w.y + v.m[9] * w.z + v.m[13];
    const float vz = v.m[2] * w.x + v.m[6] * w.y + v.m[10] * w.z + v.m[14];
    const float vw = v.m[3] * w.x + v.m[7] * w.y + v.m[11] * w.z + v.m[15];

    const float cx = p.m[0] * vx + p.m[4] * vy + p.m[8] * vz + p.m[12] * vw;
    const float cy = p.m[1] * vx + p.m[5] * vy + p.m[9] * vz + p.m[13] * vw;
    const float cw = p.m[3] * vx + p.m[7] * vy + p.m[11] * vz + p.m[15] * vw;

    if (!std::isfinite(cw) || cw < 0.001f) return false;

    const float sx = (cx / cw + 1.0f) * 0.5f * width;
    const float sy = (1.0f - cy / cw) * 0.5f * height;
    if (!std::isfinite(sx) || !std::isfinite(sy)) return false;
    if (sx < -width || sx > 2.0f * width || sy < -height || sy > 2.0f * height) return false;

    out = Vec2{sx, sy};
    return true;
}

Il2CppClass* FindClassAcrossAssemblies(Il2CppDomain* domain, const char* ns, const char* name) {
    if (!domain || !g_il2cpp.domain_get_assemblies || !g_il2cpp.assembly_get_image ||
        !g_il2cpp.class_from_name) {
        return nullptr;
    }
    size_t count = 0;
    const Il2CppAssembly** assemblies = g_il2cpp.domain_get_assemblies(domain, &count);
    if (!assemblies || count == 0 || count > 4096) return nullptr;

    for (size_t i = 0; i < count; ++i) {
        const Il2CppAssembly* asm_ptr = assemblies[i];
        if (!IsValidAlignedPtr(reinterpret_cast<uintptr_t>(asm_ptr))) continue;
        const Il2CppImage* img = g_il2cpp.assembly_get_image(asm_ptr);
        if (!IsValidAlignedPtr(reinterpret_cast<uintptr_t>(img))) continue;
        if (Il2CppClass* klass = g_il2cpp.class_from_name(img, ns, name)) {
            return klass;
        }
    }
    return nullptr;
}

void* ExtractMethodPointer(Il2CppClass* klass, const char* name, int param_count,
                           const MethodInfo** out_mi) {
    if (!klass || !g_il2cpp.class_get_method_from_name) return nullptr;
    const MethodInfo* mi = g_il2cpp.class_get_method_from_name(klass, name, param_count);
    if (!IsValidAlignedPtr(reinterpret_cast<uintptr_t>(mi))) return nullptr;
    uintptr_t ptr = 0;
    if (!SafeRead<uintptr_t>(reinterpret_cast<uintptr_t>(mi), ptr) || ptr == 0) return nullptr;
    if (out_mi) *out_mi = mi;
    return reinterpret_cast<void*>(StripTbi(ptr));
}

void RenderESP(void* cam) {
    if (!g_hooks_ready.load(std::memory_order_acquire)) return;
    const uintptr_t cam_addr = StripTbi(reinterpret_cast<uintptr_t>(cam));
    if (!IsAliveUnityObject(cam_addr)) return;
    if (!g_bindings.cam_pixel_w || !g_bindings.cam_pixel_h || !g_bindings.mi_cam_pixel_w ||
        !g_bindings.mi_cam_pixel_h || !g_bindings.cam_world_to_cam_injected ||
        !g_bindings.cam_proj_injected || !g_bindings.smr_get_bones ||
        !g_bindings.mi_smr_get_bones || !g_bindings.transform_get_pos_injected) {
        return;
    }

    const int w = g_bindings.cam_pixel_w(reinterpret_cast<void*>(cam_addr), g_bindings.mi_cam_pixel_w);
    const int h = g_bindings.cam_pixel_h(reinterpret_cast<void*>(cam_addr), g_bindings.mi_cam_pixel_h);
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return;

    Mat4x4 view{}, proj{};
    g_bindings.cam_world_to_cam_injected(reinterpret_cast<void*>(cam_addr), &view);
    g_bindings.cam_proj_injected(reinterpret_cast<void*>(cam_addr), &proj);
    if (!AreMatrixFloatsFinite(view) || !AreMatrixFloatsFinite(proj)) return;

    const uintptr_t director = StripTbi(g_bot_director.load(std::memory_order_acquire));
    if (!IsAliveUnityObject(director)) return;

    uintptr_t list = 0, items = 0;
    int32_t count = 0, items_len = 0;
    if (!ReadPtr(director, 0x28, list) || !IsValidAlignedPtr(list)) return;
    if (!ReadPtr(list, 0x10, items) || !IsValidAlignedPtr(items)) return;
    if (!ReadInt(list, 0x18, count) || count <= 0 || count > 128) return;
    if (!ReadInt(items, 0x18, items_len) || count > items_len) return;

    thread_local std::vector<LineSegment> segments;
    segments.clear();
    segments.reserve(static_cast<size_t>(count) * kBonePairs.size());

    int valid_entities = 0;
    for (int32_t i = 0; i < count; ++i) {
        uintptr_t bot = 0, skeleton = 0;
        if (!ReadPtr(items, 0x20 + static_cast<uintptr_t>(i) * 8, bot) || !IsAliveUnityObject(bot)) continue;
        if (!ReadPtr(bot, 0x50, skeleton) || !IsValidAlignedPtr(skeleton)) continue;

        uintptr_t body = 0;
        for (uintptr_t off : kBodyOffsets) {
            uintptr_t cand = 0;
            if (ReadPtr(skeleton, off, cand) && IsAliveUnityObject(cand)) {
                const char* cls_name = GetObjectClassName(cand);
                if (cls_name && std::strcmp(cls_name, "SkinnedMeshRenderer") == 0) {
                    body = cand;
                    break;
                }
            }
        }
        if (body == 0) continue;

        void* bones_raw = g_bindings.smr_get_bones(reinterpret_cast<void*>(body), g_bindings.mi_smr_get_bones);
        const uintptr_t bones_arr = StripTbi(reinterpret_cast<uintptr_t>(bones_raw));
        if (!IsValidAlignedPtr(bones_arr)) continue;

        int32_t bone_count = 0;
        uintptr_t bone_data = 0;
        if (!ReadInt(bones_arr, 0x18, bone_count) || bone_count < 93 || bone_count > 256) continue;
        if (!ReadPtr(bones_arr, 0x20, bone_data) || !IsValidAlignedPtr(bone_data)) continue;

        std::array<bool, 256> resolved{};
        std::array<bool, 256> valid_proj{};
        std::array<Vec2, 256> projected{};

        auto ensure_bone = [&](int idx) -> bool {
            if (idx < 0 || idx >= bone_count || idx >= 256) return false;
            if (resolved[idx]) return valid_proj[idx];
            resolved[idx] = true;

            uintptr_t tr = 0;
            if (!ReadPtr(bone_data, static_cast<uintptr_t>(idx) * 8, tr) || !IsAliveUnityObject(tr)) {
                valid_proj[idx] = false;
                return false;
            }
            Vec3 world{};
            g_bindings.transform_get_pos_injected(reinterpret_cast<void*>(tr), &world);
            Vec2 screen{};
            if (!WorldToScreen(world, view, proj, static_cast<float>(w), static_cast<float>(h), screen)) {
                valid_proj[idx] = false;
                return false;
            }
            projected[idx] = screen;
            valid_proj[idx] = true;
            return true;
        };

        bool any_bone_ok = false;
        for (const auto& pair : kBonePairs) {
            if (ensure_bone(pair.first) && ensure_bone(pair.second)) {
                segments.push_back(LineSegment{projected[pair.first], projected[pair.second]});
                any_bone_ok = true;
            }
        }
        if (any_bone_ok) ++valid_entities;
    }

    const uint64_t frame_num = g_render_frames.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((frame_num % 180) == 0) {
        RV_LOGI("frame=%llu cam=0x%lx W=%d H=%d bots=%d valid=%d segs=%zu ticks=%llu",
                static_cast<unsigned long long>(frame_num),
                static_cast<unsigned long>(cam_addr),
                w, h, count, valid_entities, segments.size(),
                static_cast<unsigned long long>(g_bot_ticks.load(std::memory_order_relaxed)));
    }

    if (segments.empty() || !g_bindings.gl_push_matrix || !g_bindings.gl_load_pixel_matrix ||
        !g_bindings.gl_begin || !g_bindings.gl_color || !g_bindings.gl_vertex3 ||
        !g_bindings.gl_end || !g_bindings.gl_pop_matrix) {
        return;
    }

    g_bindings.gl_push_matrix();
    g_bindings.gl_load_pixel_matrix(0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f);
    g_bindings.gl_begin(1);
    g_bindings.gl_color(0.15f, 0.95f, 0.35f, 0.90f);
    for (const auto& seg : segments) {
        g_bindings.gl_vertex3(seg.a.x, seg.a.y, 0.0f);
        g_bindings.gl_vertex3(seg.b.x, seg.b.y, 0.0f);
    }
    g_bindings.gl_end();
    g_bindings.gl_pop_matrix();
}

void hook_bot_update(void* self, const MethodInfo* method) {
    g_bot_director.store(StripTbi(reinterpret_cast<uintptr_t>(self)), std::memory_order_release);
    g_bot_ticks.fetch_add(1, std::memory_order_relaxed);
    if (g_bindings.orig_bot_update) g_bindings.orig_bot_update(self, method);
}

void hook_cam_post(void* cam, const MethodInfo* method) {
    thread_local bool attached = false;
    if (!attached) {
        Il2CppDomain* dom = g_domain ? g_domain : (g_il2cpp.domain_get ? g_il2cpp.domain_get() : nullptr);
        if (dom && g_il2cpp.thread_attach) {
            g_il2cpp.thread_attach(dom);
            attached = true;
        }
    }
    if (g_esp_enabled.load(std::memory_order_acquire)) RenderESP(cam);
    if (g_bindings.orig_cam_fire_post_render) g_bindings.orig_cam_fire_post_render(cam, method);
}

bool InstallHooks(Il2CppDomain* domain) {
    Il2CppClass* cam_klass = FindClassAcrossAssemblies(domain, "UnityEngine", "Camera");
    Il2CppClass* smr_klass = FindClassAcrossAssemblies(domain, "UnityEngine", "SkinnedMeshRenderer");
    Il2CppClass* bot_dir_klass = FindClassAcrossAssemblies(domain, "ScarletWork.Training", "BotDirector");
    if (!cam_klass || !smr_klass || !bot_dir_klass) {
        RV_LOGE("missing classes cam=%p smr=%p botdir=%p", cam_klass, smr_klass, bot_dir_klass);
        return false;
    }

    void* p_cam_pw = ExtractMethodPointer(cam_klass, "get_pixelWidth", 0, &g_bindings.mi_cam_pixel_w);
    void* p_cam_ph = ExtractMethodPointer(cam_klass, "get_pixelHeight", 0, &g_bindings.mi_cam_pixel_h);
    void* p_cam_main = ExtractMethodPointer(cam_klass, "get_main", 0, &g_bindings.mi_cam_get_main);
    void* p_cam_post = ExtractMethodPointer(cam_klass, "FireOnPostRender", 1, &g_bindings.mi_cam_fire_post_render);
    void* p_smr_bones = ExtractMethodPointer(smr_klass, "get_bones", 0, &g_bindings.mi_smr_get_bones);
    void* p_bot_upd = ExtractMethodPointer(bot_dir_klass, "Update", 0, &g_bindings.mi_bot_update);
    if (!p_cam_pw || !p_cam_ph || !p_cam_post || !p_smr_bones || !p_bot_upd) {
        RV_LOGE("missing methodPointers");
        return false;
    }

    g_bindings.cam_pixel_w = reinterpret_cast<fn_cam_get_dim>(p_cam_pw);
    g_bindings.cam_pixel_h = reinterpret_cast<fn_cam_get_dim>(p_cam_ph);
    g_bindings.cam_get_main = reinterpret_cast<fn_cam_get_main>(p_cam_main);
    g_bindings.smr_get_bones = reinterpret_cast<fn_smr_get_bones>(p_smr_bones);

    g_bindings.transform_get_pos_injected = reinterpret_cast<fn_transform_get_pos_injected>(
        g_il2cpp.resolve_icall("UnityEngine.Transform::get_position_Injected"));
    g_bindings.cam_world_to_cam_injected = reinterpret_cast<fn_cam_matrix_injected>(
        g_il2cpp.resolve_icall("UnityEngine.Camera::get_worldToCameraMatrix_Injected"));
    g_bindings.cam_proj_injected = reinterpret_cast<fn_cam_matrix_injected>(
        g_il2cpp.resolve_icall("UnityEngine.Camera::get_projectionMatrix_Injected"));
    g_bindings.gl_begin = reinterpret_cast<fn_gl_begin>(g_il2cpp.resolve_icall("UnityEngine.GL::Begin"));
    g_bindings.gl_end = reinterpret_cast<fn_gl_end>(g_il2cpp.resolve_icall("UnityEngine.GL::End"));
    g_bindings.gl_vertex3 = reinterpret_cast<fn_gl_vertex3>(g_il2cpp.resolve_icall("UnityEngine.GL::Vertex3"));
    g_bindings.gl_color = reinterpret_cast<fn_gl_color>(g_il2cpp.resolve_icall("UnityEngine.GL::ImmediateColor"));
    g_bindings.gl_push_matrix = reinterpret_cast<fn_gl_push_matrix>(g_il2cpp.resolve_icall("UnityEngine.GL::PushMatrix"));
    g_bindings.gl_pop_matrix = reinterpret_cast<fn_gl_pop_matrix>(g_il2cpp.resolve_icall("UnityEngine.GL::PopMatrix"));
    g_bindings.gl_load_pixel_matrix = reinterpret_cast<fn_gl_load_pixel_matrix>(
        g_il2cpp.resolve_icall("UnityEngine.GL::GLLoadPixelMatrixScript"));

    if (!g_bindings.transform_get_pos_injected || !g_bindings.cam_world_to_cam_injected ||
        !g_bindings.cam_proj_injected || !g_bindings.gl_begin || !g_bindings.gl_end ||
        !g_bindings.gl_vertex3 || !g_bindings.gl_color || !g_bindings.gl_push_matrix ||
        !g_bindings.gl_pop_matrix || !g_bindings.gl_load_pixel_matrix) {
        RV_LOGE("failed to resolve icalls");
        return false;
    }

    void* orig_bot = nullptr;
    if (DobbyHook(p_bot_upd, reinterpret_cast<void*>(hook_bot_update), &orig_bot) != 0 || !orig_bot) {
        RV_LOGE("DobbyHook BotDirector.Update failed");
        return false;
    }
    g_bindings.orig_bot_update = reinterpret_cast<fn_bot_update>(orig_bot);

    void* orig_cam = nullptr;
    if (DobbyHook(p_cam_post, reinterpret_cast<void*>(hook_cam_post), &orig_cam) != 0 || !orig_cam) {
        RV_LOGE("DobbyHook Camera.FireOnPostRender failed");
        return false;
    }
    g_bindings.orig_cam_fire_post_render = reinterpret_cast<fn_cam_fire_post_render>(orig_cam);

    g_hooks_ready.store(true, std::memory_order_release);
    RV_LOGI("hooks installed successfully");
    return true;
}

void InitWorkerThread() {
    RV_LOGI("InitWorkerThread started");
    RefreshMapsCache();

    void* il2cpp_handle = nullptr;
    while ((il2cpp_handle = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD)) == nullptr) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    RV_LOGI("step 1: libil2cpp.so loaded handle=%p", il2cpp_handle);

    g_il2cpp.domain_get = reinterpret_cast<fn_domain_get>(dlsym(il2cpp_handle, "il2cpp_domain_get"));
    g_il2cpp.domain_get_assemblies = reinterpret_cast<fn_domain_get_assemblies>(dlsym(il2cpp_handle, "il2cpp_domain_get_assemblies"));
    g_il2cpp.domain_assembly_open = reinterpret_cast<fn_domain_assembly_open>(dlsym(il2cpp_handle, "il2cpp_domain_assembly_open"));
    g_il2cpp.assembly_get_image = reinterpret_cast<fn_assembly_get_image>(dlsym(il2cpp_handle, "il2cpp_assembly_get_image"));
    g_il2cpp.class_from_name = reinterpret_cast<fn_class_from_name>(dlsym(il2cpp_handle, "il2cpp_class_from_name"));
    g_il2cpp.class_get_method_from_name = reinterpret_cast<fn_class_get_method_from_name>(dlsym(il2cpp_handle, "il2cpp_class_get_method_from_name"));
    g_il2cpp.class_get_name = reinterpret_cast<fn_class_get_name>(dlsym(il2cpp_handle, "il2cpp_class_get_name"));
    g_il2cpp.resolve_icall = reinterpret_cast<fn_resolve_icall>(dlsym(il2cpp_handle, "il2cpp_resolve_icall"));
    g_il2cpp.thread_attach = reinterpret_cast<fn_thread_attach>(dlsym(il2cpp_handle, "il2cpp_thread_attach"));

    if (!g_il2cpp.domain_get || !g_il2cpp.domain_get_assemblies || !g_il2cpp.assembly_get_image ||
        !g_il2cpp.class_from_name || !g_il2cpp.class_get_method_from_name ||
        !g_il2cpp.class_get_name || !g_il2cpp.resolve_icall || !g_il2cpp.thread_attach) {
        RV_LOGE("step 2: failed to resolve required il2cpp exports");
        return;
    }
    RV_LOGI("step 2: il2cpp exports resolved");

    void* unity_handle = nullptr;
    while ((unity_handle = dlopen("libunity.so", RTLD_NOW | RTLD_NOLOAD)) == nullptr) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    RV_LOGI("step 3: libunity.so loaded handle=%p", unity_handle);

    RV_LOGI("step 4: sleeping 8s before first domain_get");
    std::this_thread::sleep_for(std::chrono::seconds(8));

    Il2CppDomain* domain = g_il2cpp.domain_get();
    if (!domain) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!domain && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            domain = g_il2cpp.domain_get();
        }
    }
    if (!domain) {
        RV_LOGE("step 5-6: domain null after 30s");
        return;
    }
    g_domain = domain;
    RV_LOGI("step 5-6: domain=%p", static_cast<void*>(domain));

    size_t prev_count = 0;
    int stable_polls = 0;
    const auto asm_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    bool assemblies_ready = false;
    while (std::chrono::steady_clock::now() < asm_deadline) {
        size_t count = 0;
        const Il2CppAssembly** list = g_il2cpp.domain_get_assemblies(domain, &count);
        if (list && count >= 50) {
            stable_polls = (count == prev_count) ? (stable_polls + 1) : 1;
            prev_count = count;
            if (stable_polls >= 2) {
                assemblies_ready = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!assemblies_ready) {
        RV_LOGE("step 7: assemblies not ready last=%zu", prev_count);
        return;
    }
    RV_LOGI("step 7: assemblies stable count=%zu", prev_count);

    if (g_il2cpp.domain_assembly_open) {
        const Il2CppAssembly* asm_cs = nullptr;
        const auto cs_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!asm_cs && std::chrono::steady_clock::now() < cs_deadline) {
            asm_cs = g_il2cpp.domain_assembly_open(domain, "Assembly-CSharp.dll");
            if (!asm_cs) std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        if (!asm_cs) {
            RV_LOGE("step 8: Assembly-CSharp.dll missing");
            return;
        }
        RV_LOGI("step 8: Assembly-CSharp.dll confirmed=%p", static_cast<const void*>(asm_cs));
    }

    Il2CppThread* attached = g_il2cpp.thread_attach(domain);
    RV_LOGI("step 9: thread_attach=%p", static_cast<void*>(attached));

    if (!InstallHooks(domain)) {
        RV_LOGE("step 10: InstallHooks failed");
        return;
    }
    RV_LOGI("step 10: initialization complete");
}

} // namespace

extern "C" void SetESPEnabled(bool enabled) {
    g_esp_enabled.store(enabled, std::memory_order_release);
    RV_LOGI("SetESPEnabled(%d)", enabled ? 1 : 0);
}

jobjectArray GetFeatureList(JNIEnv* env, jobject context) {
    (void)context;
    const char* features[] = { OBFUSCATE("Toggle_ESP") };
    const int total_feature = sizeof(features) / sizeof(features[0]);
    jobjectArray ret = env->NewObjectArray(total_feature,
                                           env->FindClass(OBFUSCATE("java/lang/String")),
                                           env->NewStringUTF(""));
    for (int i = 0; i < total_feature; ++i) {
        env->SetObjectArrayElement(ret, i, env->NewStringUTF(features[i]));
    }
    return ret;
}

void Changes(JNIEnv* env, jclass clazz, jobject obj, jint featNum, jstring featName,
             jint value, jlong Lvalue, jboolean boolean, jstring text) {
    (void)env; (void)clazz; (void)obj; (void)featName;
    (void)value; (void)Lvalue; (void)text;
    switch (featNum) {
        case 0:
            SetESPEnabled(boolean != JNI_FALSE);
            break;
        default:
            break;
    }
}

__attribute__((constructor))
static void RigVisualizerConstructor() {
    bool expected = false;
    if (g_init_started.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        RV_LOGI("constructor: starting InitWorkerThread");
        std::thread(InitWorkerThread).detach();
    }
}
