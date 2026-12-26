#include <jni.h>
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
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Includes/Logger.h"
#include "Includes/obfuscate.h"
#include "Includes/Utils.hpp"
#include "Menu/Menu.hpp"
#include "Menu/Jni.hpp"
#include "Includes/Macros.h"
#include "dobby.h"

#define LOG_TAG "RigVisualizer"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

constexpr int GL_LINES = 1;
constexpr size_t kMaxBotListCount = 128;
constexpr size_t kMinBoneCount = 93;
constexpr size_t kMaxBoneCount = 256;
constexpr uint32_t kLogIntervalFrames = 180;

constexpr uintptr_t kOffsetBotDirectorBots = 0x28;
constexpr uintptr_t kOffsetListItems = 0x10;
constexpr uintptr_t kOffsetListCount = 0x18;
constexpr uintptr_t kOffsetArrayLength = 0x18;
constexpr uintptr_t kOffsetArrayData = 0x20;
constexpr uintptr_t kOffsetArenaBotSkeleton = 0x50;
constexpr uintptr_t kOffsetUnityCachedPtr = 0x10;

constexpr std::array<uintptr_t, 4> kSkeletonBodyOffsets = {0x240, 0x248, 0x368, 0x370};

constexpr std::array<std::pair<size_t, size_t>, 22> kBonePairs = {{
    {0,1},{1,2},{2,3},{3,4},{4,5},{5,6},
    {4,8},{8,9},{9,10},{10,11},
    {4,41},{41,42},{42,43},{43,44},
    {0,80},{80,81},{81,82},{82,83},
    {0,89},{89,90},{90,91},{91,92}
}};

static std::atomic<bool> g_enabled{false};
static std::atomic<bool> g_init_started{false};
static std::atomic<uintptr_t> g_bot_director{0};
static std::atomic<uint64_t> g_director_ticks{0};
static std::atomic<bool> g_il2cpp_ready{false};
static uint64_t g_render_frames = 0;

extern "C" void SetESPEnabled(bool enabled) {
    g_enabled.store(enabled, std::memory_order_release);
    LOGI("SetESPEnabled -> %s", enabled ? "true" : "false");
}

namespace mem_safe {

struct MemRange { uintptr_t start; uintptr_t end; };
static std::vector<MemRange> g_readable_ranges;
static uint64_t g_last_maps_refresh_ms = 0;

inline uint64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void RefreshMapsIfNeeded(bool force = false) {
    uint64_t now = NowMs();
    if (!force && !g_readable_ranges.empty() && (now - g_last_maps_refresh_ms) < 500) return;
    std::ifstream maps("/proc/self/maps");
    if (!maps.is_open()) return;
    std::vector<MemRange> next_ranges;
    next_ranges.reserve(256);
    std::string line;
    while (std::getline(maps, line)) {
        uintptr_t start = 0, end = 0;
        char perms[5] = {0};
        if (std::sscanf(line.c_str(), "%lx-%lx %4s", &start, &end, perms) == 3) {
            if (perms[0] == 'r') {
                if (!next_ranges.empty() && next_ranges.back().end == start) {
                    next_ranges.back().end = end;
                } else {
                    next_ranges.push_back({start, end});
                }
            }
        }
    }
    if (!next_ranges.empty()) {
        g_readable_ranges = std::move(next_ranges);
        g_last_maps_refresh_ms = now;
    }
}

inline uintptr_t UntagPtr(uintptr_t addr) {
    return addr & 0x00FFFFFFFFFFFFFFULL;
}

bool IsAddressReadable(uintptr_t raw_addr, size_t size = sizeof(void*)) {
    if (raw_addr == 0) return false;
    uintptr_t addr = UntagPtr(raw_addr);
    if (addr < 0x10000000ULL || addr >= 0x0000800000000000ULL) return false;
    if (addr + size < addr) return false;

    bool in_map = false;
    for (const auto& r : g_readable_ranges) {
        if (addr >= r.start && (addr + size) <= r.end) { in_map = true; break; }
    }
    if (!in_map) {
        RefreshMapsIfNeeded(true);
        for (const auto& r : g_readable_ranges) {
            if (addr >= r.start && (addr + size) <= r.end) { in_map = true; break; }
        }
        if (!in_map) return false;
    }

    static const size_t kPageSize = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    uintptr_t page_start = addr & ~(kPageSize - 1);
    uintptr_t page_end = (addr + size - 1) & ~(kPageSize - 1);
    size_t num_pages = ((page_end - page_start) / kPageSize) + 1;
    if (num_pages > 16) return false;
    unsigned char vec[16] = {0};
    if (mincore(reinterpret_cast<void*>(page_start), num_pages * kPageSize, vec) != 0) return false;
    return true;
}

inline bool IsAlignedPtr(uintptr_t addr, size_t align = alignof(void*)) {
    return (UntagPtr(addr) & (align - 1)) == 0;
}

template <typename T>
bool SafeRead(uintptr_t addr, T& out) {
    if (!IsAlignedPtr(addr, alignof(T)) || !IsAddressReadable(addr, sizeof(T))) return false;
    std::memcpy(&out, reinterpret_cast<const void*>(UntagPtr(addr)), sizeof(T));
    return true;
}

inline bool IsValidManagedObject(void* obj) {
    uintptr_t p = reinterpret_cast<uintptr_t>(obj);
    if (!IsAlignedPtr(p, 8) || !IsAddressReadable(p, 16)) return false;
    uintptr_t klass = 0;
    if (!SafeRead<uintptr_t>(p, klass)) return false;
    return IsAlignedPtr(klass, 8) && IsAddressReadable(klass, 16);
}

inline bool IsAliveUnityObject(void* obj) {
    if (!IsValidManagedObject(obj)) return false;
    uintptr_t cached_ptr = 0;
    if (!SafeRead<uintptr_t>(reinterpret_cast<uintptr_t>(obj) + kOffsetUnityCachedPtr, cached_ptr)) return false;
    return cached_ptr != 0 && IsAddressReadable(cached_ptr, 8);
}

}  // namespace mem_safe

struct Il2CppDomain;
struct Il2CppAssembly;
struct Il2CppImage;
struct Il2CppClass;
struct Il2CppThread;
struct MethodInfo;

namespace il2cpp_api {

using fn_domain_get = Il2CppDomain* (*)();
using fn_domain_get_assemblies = const Il2CppAssembly** (*)(const Il2CppDomain*, size_t*);
using fn_assembly_get_image = const Il2CppImage* (*)(const Il2CppAssembly*);
using fn_class_from_name = Il2CppClass* (*)(const Il2CppImage*, const char*, const char*);
using fn_class_get_method_from_name = const MethodInfo* (*)(Il2CppClass*, const char*, int);
using fn_class_get_name = const char* (*)(Il2CppClass*);
using fn_resolve_icall = void* (*)(const char*);
using fn_thread_attach = Il2CppThread* (*)(Il2CppDomain*);

fn_domain_get domain_get = nullptr;
fn_domain_get_assemblies domain_get_assemblies = nullptr;
fn_assembly_get_image assembly_get_image = nullptr;
fn_class_from_name class_from_name = nullptr;
fn_class_get_method_from_name class_get_method_from_name = nullptr;
fn_class_get_name class_get_name = nullptr;
fn_resolve_icall resolve_icall = nullptr;
fn_thread_attach thread_attach = nullptr;

using icall_Transform_get_position_Injected = void (*)(void* self, float out_pos[3]);
using icall_Camera_get_worldToCameraMatrix_Injected = void (*)(void* self, float out_mat[16]);
using icall_Camera_get_projectionMatrix_Injected = void (*)(void* self, float out_mat[16]);
using icall_GL_Begin = void (*)(int mode);
using icall_GL_End = void (*)();
using icall_GL_Vertex3 = void (*)(float x, float y, float z);
using icall_GL_ImmediateColor = void (*)(float r, float g, float b, float a);
using icall_GL_PushMatrix = void (*)();
using icall_GL_PopMatrix = void (*)();
using icall_GL_GLLoadPixelMatrixScript = void (*)(float left, float right, float bottom, float top);

icall_Transform_get_position_Injected Transform_get_position = nullptr;
icall_Camera_get_worldToCameraMatrix_Injected Camera_get_worldToCameraMatrix = nullptr;
icall_Camera_get_projectionMatrix_Injected Camera_get_projectionMatrix = nullptr;
icall_GL_Begin GL_Begin = nullptr;
icall_GL_End GL_End = nullptr;
icall_GL_Vertex3 GL_Vertex3 = nullptr;
icall_GL_ImmediateColor GL_ImmediateColor = nullptr;
icall_GL_PushMatrix GL_PushMatrix = nullptr;
icall_GL_PopMatrix GL_PopMatrix = nullptr;
icall_GL_GLLoadPixelMatrixScript GL_GLLoadPixelMatrixScript = nullptr;

using managed_Camera_get_pixelWidth = int (*)(void* self, const MethodInfo* method);
using managed_Camera_get_pixelHeight = int (*)(void* self, const MethodInfo* method);
using managed_Camera_get_main = void* (*)(const MethodInfo* method);
using managed_SkinnedMeshRenderer_get_bones = void* (*)(void* self, const MethodInfo* method);

const MethodInfo* mi_Camera_get_pixelWidth = nullptr;
const MethodInfo* mi_Camera_get_pixelHeight = nullptr;
const MethodInfo* mi_Camera_get_main = nullptr;
const MethodInfo* mi_SMR_get_bones = nullptr;

managed_Camera_get_pixelWidth fn_Camera_get_pixelWidth = nullptr;
managed_Camera_get_pixelHeight fn_Camera_get_pixelHeight = nullptr;
managed_Camera_get_main fn_Camera_get_main = nullptr;
managed_SkinnedMeshRenderer_get_bones fn_SMR_get_bones = nullptr;

using hook_BotDirector_Update = void (*)(void* self, const MethodInfo* method);
using hook_Camera_FireOnPostRender = void (*)(void* cam, const MethodInfo* method);

hook_BotDirector_Update orig_BotDirector_Update = nullptr;
hook_Camera_FireOnPostRender orig_Camera_FireOnPostRender = nullptr;

}  // namespace il2cpp_api

Il2CppClass* FindClassAcrossAssemblies(const char* namespaze, const char* name) {
    Il2CppDomain* domain = il2cpp_api::domain_get();
    if (!domain) return nullptr;
    size_t assembly_count = 0;
    const Il2CppAssembly** assemblies = il2cpp_api::domain_get_assemblies(domain, &assembly_count);
    if (!assemblies || assembly_count == 0 || assembly_count > 1024) return nullptr;
    for (size_t i = 0; i < assembly_count; ++i) {
        const Il2CppAssembly* assembly = assemblies[i];
        if (!assembly) continue;
        const Il2CppImage* image = il2cpp_api::assembly_get_image(assembly);
        if (!image) continue;
        Il2CppClass* klass = il2cpp_api::class_from_name(image, namespaze, name);
        if (klass) return klass;
    }
    return nullptr;
}

template <typename FnType>
bool ResolveManagedMethod(Il2CppClass* klass, const char* method_name, int arg_count,
                          const MethodInfo*& out_mi, FnType& out_fn) {
    if (!klass) return false;
    const MethodInfo* mi = il2cpp_api::class_get_method_from_name(klass, method_name, arg_count);
    if (!mi) { LOGE("MethodInfo not found: %s (args=%d)", method_name, arg_count); return false; }
    uintptr_t native_ptr = 0;
    if (!mem_safe::SafeRead<uintptr_t>(reinterpret_cast<uintptr_t>(mi), native_ptr) || native_ptr == 0) {
        LOGE("Invalid native function pointer in MethodInfo for %s", method_name);
        return false;
    }
    out_mi = mi;
    out_fn = reinterpret_cast<FnType>(native_ptr);
    return true;
}

struct Vec2 { float x; float y; };

inline bool IsFiniteVec3(const float v[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}
inline bool IsFiniteMat4(const float m[16]) {
    for (int i = 0; i < 16; ++i) if (!std::isfinite(m[i])) return false;
    return true;
}

bool WorldToScreen(const float world[3], const float v[16], const float p[16],
                   float width, float height, Vec2& out_screen) {
    if (!IsFiniteVec3(world)) return false;
    const float x = world[0], y = world[1], z = world[2];
    const float vx = v[0]*x + v[4]*y + v[8]*z + v[12];
    const float vy = v[1]*x + v[5]*y + v[9]*z + v[13];
    const float vz = v[2]*x + v[6]*y + v[10]*z + v[14];
    const float vw = v[3]*x + v[7]*y + v[11]*z + v[15];
    const float cx = p[0]*vx + p[4]*vy + p[8]*vz + p[12]*vw;
    const float cy = p[1]*vx + p[5]*vy + p[9]*vz + p[13]*vw;
    const float cw = p[3]*vx + p[7]*vy + p[11]*vz + p[15]*vw;
    if (!std::isfinite(cw) || cw < 0.001f) return false;
    const float inv_w = 1.0f / cw;
    const float sx = (cx * inv_w + 1.0f) * 0.5f * width;
    const float sy = (1.0f - cy * inv_w) * 0.5f * height;
    if (!std::isfinite(sx) || !std::isfinite(sy)) return false;
    if (sx < -width || sx > 2.0f * width || sy < -height || sy > 2.0f * height) return false;
    out_screen = {sx, sy};
    return true;
}

void* ResolveSkinnedMeshRenderer(uintptr_t skeleton_ptr) {
    if (!mem_safe::IsAliveUnityObject(reinterpret_cast<void*>(skeleton_ptr))) return nullptr;
    for (uintptr_t offset : kSkeletonBodyOffsets) {
        uintptr_t candidate = 0;
        if (!mem_safe::SafeRead<uintptr_t>(skeleton_ptr + offset, candidate)) continue;
        if (!mem_safe::IsAliveUnityObject(reinterpret_cast<void*>(candidate))) continue;
        uintptr_t klass_ptr = 0;
        if (!mem_safe::SafeRead<uintptr_t>(candidate, klass_ptr)) continue;
        const char* name = il2cpp_api::class_get_name(reinterpret_cast<Il2CppClass*>(klass_ptr));
        if (name && mem_safe::IsAddressReadable(reinterpret_cast<uintptr_t>(name), 20)) {
            if (std::strcmp(name, "SkinnedMeshRenderer") == 0) return reinterpret_cast<void*>(candidate);
        }
    }
    return nullptr;
}

void RenderBonesForCamera(void* cam) {
    if (!g_enabled.load(std::memory_order_acquire)) return;
    if (!mem_safe::IsAliveUnityObject(cam)) return;
    mem_safe::RefreshMapsIfNeeded(false);

    const int pixel_w = il2cpp_api::fn_Camera_get_pixelWidth(cam, il2cpp_api::mi_Camera_get_pixelWidth);
    const int pixel_h = il2cpp_api::fn_Camera_get_pixelHeight(cam, il2cpp_api::mi_Camera_get_pixelHeight);
    if (pixel_w <= 0 || pixel_h <= 0 || pixel_w > 16384 || pixel_h > 16384) return;

    const float width = static_cast<float>(pixel_w);
    const float height = static_cast<float>(pixel_h);

    float view_mat[16] = {0};
    float proj_mat[16] = {0};
    il2cpp_api::Camera_get_worldToCameraMatrix(cam, view_mat);
    il2cpp_api::Camera_get_projectionMatrix(cam, proj_mat);
    if (!IsFiniteMat4(view_mat) || !IsFiniteMat4(proj_mat)) return;

    uintptr_t director_ptr = g_bot_director.load(std::memory_order_acquire);
    if (!mem_safe::IsAliveUnityObject(reinterpret_cast<void*>(director_ptr))) return;

    uintptr_t bots_list_ptr = 0;
    if (!mem_safe::SafeRead<uintptr_t>(director_ptr + kOffsetBotDirectorBots, bots_list_ptr) ||
        !mem_safe::IsValidManagedObject(reinterpret_cast<void*>(bots_list_ptr))) return;

    int32_t bot_count_raw = 0;
    uintptr_t items_array_ptr = 0;
    if (!mem_safe::SafeRead<int32_t>(bots_list_ptr + kOffsetListCount, bot_count_raw) ||
        !mem_safe::SafeRead<uintptr_t>(bots_list_ptr + kOffsetListItems, items_array_ptr)) return;
    if (bot_count_raw <= 0 || static_cast<size_t>(bot_count_raw) > kMaxBotListCount) return;
    if (!mem_safe::IsValidManagedObject(reinterpret_cast<void*>(items_array_ptr))) return;

    uint64_t array_capacity = 0;
    if (!mem_safe::SafeRead<uint64_t>(items_array_ptr + kOffsetArrayLength, array_capacity)) return;
    const size_t bot_count = std::min(static_cast<size_t>(bot_count_raw), static_cast<size_t>(array_capacity));

    struct LineSegment { Vec2 a; Vec2 b; };
    static thread_local std::vector<LineSegment> segments;
    segments.clear();
    segments.reserve(bot_count * kBonePairs.size());
    size_t valid_entities = 0;

    for (size_t i = 0; i < bot_count; ++i) {
        uintptr_t bot_ptr = 0;
        if (!mem_safe::SafeRead<uintptr_t>(items_array_ptr + kOffsetArrayData + i * sizeof(void*), bot_ptr)) continue;
        if (!mem_safe::IsAliveUnityObject(reinterpret_cast<void*>(bot_ptr))) continue;

        uintptr_t skeleton_ptr = 0;
        if (!mem_safe::SafeRead<uintptr_t>(bot_ptr + kOffsetArenaBotSkeleton, skeleton_ptr)) continue;
        void* smr_obj = ResolveSkinnedMeshRenderer(skeleton_ptr);
        if (!smr_obj) continue;

        void* bones_array_obj = il2cpp_api::fn_SMR_get_bones(smr_obj, il2cpp_api::mi_SMR_get_bones);
        uintptr_t bones_array_ptr = reinterpret_cast<uintptr_t>(bones_array_obj);
        if (!mem_safe::IsValidManagedObject(bones_array_obj)) continue;

        uint64_t bone_count = 0;
        if (!mem_safe::SafeRead<uint64_t>(bones_array_ptr + kOffsetArrayLength, bone_count)) continue;
        if (bone_count < kMinBoneCount || bone_count > kMaxBoneCount) continue;

        const uintptr_t bones_data_base = bones_array_ptr + kOffsetArrayData;
        if (!mem_safe::IsAddressReadable(bones_data_base, static_cast<size_t>(bone_count) * sizeof(void*))) continue;

        std::array<Vec2, kMaxBoneCount> screen_bones{};
        std::array<bool, kMaxBoneCount> bone_valid{};

        for (const auto& pair : kBonePairs) {
            const size_t indices[2] = {pair.first, pair.second};
            for (size_t idx : indices) {
                if (idx >= bone_count || bone_valid[idx]) continue;
                uintptr_t transform_ptr = 0;
                if (!mem_safe::SafeRead<uintptr_t>(bones_data_base + idx * sizeof(void*), transform_ptr)) continue;
                if (!mem_safe::IsAliveUnityObject(reinterpret_cast<void*>(transform_ptr))) continue;

                float world_pos[3] = {0.0f, 0.0f, 0.0f};
                il2cpp_api::Transform_get_position(reinterpret_cast<void*>(transform_ptr), world_pos);
                Vec2 scr{};
                if (WorldToScreen(world_pos, view_mat, proj_mat, width, height, scr)) {
                    screen_bones[idx] = scr;
                    bone_valid[idx] = true;
                }
            }
        }
        bool any_segment_added = false;
        for (const auto& pair : kBonePairs) {
            if (bone_valid[pair.first] && bone_valid[pair.second]) {
                segments.push_back({screen_bones[pair.first], screen_bones[pair.second]});
                any_segment_added = true;
            }
        }
        if (any_segment_added) ++valid_entities;
    }

    ++g_render_frames;
    if ((g_render_frames % kLogIntervalFrames) == 0) {
        LOGI("[Diag] cam=%p | %dx%d | entities=%zu/%zu | segments=%zu | ticks=%llu",
             cam, pixel_w, pixel_h, valid_entities, bot_count, segments.size(),
             static_cast<unsigned long long>(g_director_ticks.load(std::memory_order_relaxed)));
    }
    if (segments.empty()) return;

    il2cpp_api::GL_PushMatrix();
    il2cpp_api::GL_GLLoadPixelMatrixScript(0.0f, width, height, 0.0f);
    il2cpp_api::GL_Begin(GL_LINES);
    il2cpp_api::GL_ImmediateColor(0.15f, 0.95f, 0.35f, 0.90f);
    for (const auto& seg : segments) {
        if (!std::isfinite(seg.a.x) || !std::isfinite(seg.a.y) ||
            !std::isfinite(seg.b.x) || !std::isfinite(seg.b.y)) continue;
        il2cpp_api::GL_Vertex3(seg.a.x, seg.a.y, 0.0f);
        il2cpp_api::GL_Vertex3(seg.b.x, seg.b.y, 0.0f);
    }
    il2cpp_api::GL_End();
    il2cpp_api::GL_PopMatrix();
}

void Hooked_BotDirector_Update(void* self, const MethodInfo* method) {
    if (self && mem_safe::IsAliveUnityObject(self)) {
        g_bot_director.store(reinterpret_cast<uintptr_t>(self), std::memory_order_release);
    }
    uint64_t ticks = g_director_ticks.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((ticks % 180) == 1) {
        LOGI("[Diag] BotDirector.Update alive self=%p ticks=%llu", self, (unsigned long long)ticks);
    }
    if (il2cpp_api::orig_BotDirector_Update) {
        il2cpp_api::orig_BotDirector_Update(self, method);
    }
}

void Hooked_Camera_FireOnPostRender(void* cam, const MethodInfo* method) {
    static thread_local bool t_il2cpp_attached = false;
    if (!t_il2cpp_attached && il2cpp_api::domain_get && il2cpp_api::thread_attach) {
        if (auto* dom = il2cpp_api::domain_get()) {
            il2cpp_api::thread_attach(dom);
            t_il2cpp_attached = true;
            LOGI("Render thread attached to il2cpp");
        }
    }
    RenderBonesForCamera(cam);
    if (il2cpp_api::orig_Camera_FireOnPostRender) {
        il2cpp_api::orig_Camera_FireOnPostRender(cam, method);
    }
}

typedef void (*fn_il2cpp_init)(const char*);
typedef void (*fn_il2cpp_init_utf16)(const uint16_t*);
static fn_il2cpp_init orig_il2cpp_init = nullptr;
static fn_il2cpp_init_utf16 orig_il2cpp_init_utf16 = nullptr;

static void hooked_il2cpp_init(const char* domain_name) {
    LOGI("il2cpp_init called domain=%s", domain_name ? domain_name : "(null)");
    if (orig_il2cpp_init) orig_il2cpp_init(domain_name);
    g_il2cpp_ready.store(true);
    LOGI("il2cpp_init finished");
}

static void hooked_il2cpp_init_utf16(const uint16_t* domain_name) {
    LOGI("il2cpp_init_utf16 called");
    if (orig_il2cpp_init_utf16) orig_il2cpp_init_utf16(domain_name);
    g_il2cpp_ready.store(true);
    LOGI("il2cpp_init_utf16 finished");
}

template <typename T>
bool LoadIl2CppSymbol(void* handle, const char* sym_name, T& out_fn) {
    void* sym = dlsym(handle, sym_name);
    if (!sym) { LOGE("Step Failed: dlsym('%s') returned null", sym_name); return false; }
    out_fn = reinterpret_cast<T>(sym);
    return true;
}

template <typename T>
bool LoadUnityIcall(const char* icall_sig, T& out_fn) {
    void* fn = il2cpp_api::resolve_icall(icall_sig);
    if (!fn) { LOGE("Step Failed: il2cpp_resolve_icall('%s') returned null", icall_sig); return false; }
    out_fn = reinterpret_cast<T>(fn);
    return true;
}

void InitWorkerThread() {
    LOGI("Step 1/7: init thread started");
    constexpr int kMaxAttempts = 120;
    void* il2cpp_handle = nullptr;
    for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
        il2cpp_handle = dlopen("libil2cpp.so", RTLD_NOLOAD);
        if (!il2cpp_handle) il2cpp_handle = dlopen("libil2cpp.so", RTLD_LAZY);
        if (il2cpp_handle) { LOGI("Step 1/7 OK: libil2cpp.so loaded (attempt %d)", attempt); break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (!il2cpp_handle) { LOGE("Step 1/7 TIMEOUT"); return; }

    LOGI("Step 2/7: resolving core symbols");
    bool symbols_ok =
        LoadIl2CppSymbol(il2cpp_handle, "il2cpp_domain_get", il2cpp_api::domain_get) &&
        LoadIl2CppSymbol(il2cpp_handle, "il2cpp_domain_get_assemblies", il2cpp_api::domain_get_assemblies) &&
        LoadIl2CppSymbol(il2cpp_handle, "il2cpp_assembly_get_image", il2cpp_api::assembly_get_image) &&
        LoadIl2CppSymbol(il2cpp_handle, "il2cpp_class_from_name", il2cpp_api::class_from_name) &&
        LoadIl2CppSymbol(il2cpp_handle, "il2cpp_class_get_method_from_name", il2cpp_api::class_get_method_from_name) &&
        LoadIl2CppSymbol(il2cpp_handle, "il2cpp_class_get_name", il2cpp_api::class_get_name) &&
        LoadIl2CppSymbol(il2cpp_handle, "il2cpp_resolve_icall", il2cpp_api::resolve_icall) &&
        LoadIl2CppSymbol(il2cpp_handle, "il2cpp_thread_attach", il2cpp_api::thread_attach);
    if (!symbols_ok) { LOGE("Step 2/7 FAILED"); return; }
    LOGI("Step 2/7 OK");

    LOGI("Step 2.5/7: hooking il2cpp_init");
    void* init_ptr = dlsym(il2cpp_handle, "il2cpp_init");
    if (init_ptr) {
        if (DobbyHook(init_ptr, (void*)hooked_il2cpp_init, (void**)&orig_il2cpp_init) == 0) {
            LOGI("il2cpp_init hooked");
        } else {
            LOGE("DobbyHook il2cpp_init failed");
        }
    } else {
        LOGI("il2cpp_init not found, trying il2cpp_init_utf16");
        void* init_utf16_ptr = dlsym(il2cpp_handle, "il2cpp_init_utf16");
        if (init_utf16_ptr) {
            if (DobbyHook(init_utf16_ptr, (void*)hooked_il2cpp_init_utf16, (void**)&orig_il2cpp_init_utf16) == 0) {
                LOGI("il2cpp_init_utf16 hooked");
            }
        } else {
            LOGE("Neither il2cpp_init nor il2cpp_init_utf16 found");
        }
    }

    for (int i = 0; i < 120 && !g_il2cpp_ready.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (!g_il2cpp_ready.load()) {
        LOGE("il2cpp_init never fired (60s timeout), abort");
        return;
    }
    LOGI("Step 3/7: il2cpp_init done, getting domain");

    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    Il2CppDomain* domain = il2cpp_api::domain_get();
    if (!domain) { LOGE("domain null"); return; }
    size_t count = 0;
    const Il2CppAssembly** assemblies = il2cpp_api::domain_get_assemblies(domain, &count);
    if (!assemblies || count == 0) { LOGE("assemblies empty"); return; }
    LOGI("Step 3/7 OK: domain=%p assemblies=%zu", domain, count);

    il2cpp_api::thread_attach(domain);
    mem_safe::RefreshMapsIfNeeded(true);
    LOGI("Step 3/7: attached");

    LOGI("Step 4/7: resolving icalls");
    bool icalls_ok =
        LoadUnityIcall("UnityEngine.Transform::get_position_Injected", il2cpp_api::Transform_get_position) &&
        LoadUnityIcall("UnityEngine.Camera::get_worldToCameraMatrix_Injected", il2cpp_api::Camera_get_worldToCameraMatrix) &&
        LoadUnityIcall("UnityEngine.Camera::get_projectionMatrix_Injected", il2cpp_api::Camera_get_projectionMatrix) &&
        LoadUnityIcall("UnityEngine.GL::Begin", il2cpp_api::GL_Begin) &&
        LoadUnityIcall("UnityEngine.GL::End", il2cpp_api::GL_End) &&
        LoadUnityIcall("UnityEngine.GL::Vertex3", il2cpp_api::GL_Vertex3) &&
        LoadUnityIcall("UnityEngine.GL::ImmediateColor", il2cpp_api::GL_ImmediateColor) &&
        LoadUnityIcall("UnityEngine.GL::PushMatrix", il2cpp_api::GL_PushMatrix) &&
        LoadUnityIcall("UnityEngine.GL::PopMatrix", il2cpp_api::GL_PopMatrix) &&
        LoadUnityIcall("UnityEngine.GL::GLLoadPixelMatrixScript", il2cpp_api::GL_GLLoadPixelMatrixScript);
    if (!icalls_ok) { LOGE("Step 4/7 FAILED"); return; }
    LOGI("Step 4/7 OK");

    LOGI("Step 5/7: resolving UnityEngine methods");
    Il2CppClass* klass_camera = FindClassAcrossAssemblies("UnityEngine", "Camera");
    Il2CppClass* klass_smr = FindClassAcrossAssemblies("UnityEngine", "SkinnedMeshRenderer");
    if (!klass_camera || !klass_smr) { LOGE("Step 5/7 FAILED: cam=%p smr=%p", klass_camera, klass_smr); return; }

    bool engine_methods_ok =
        ResolveManagedMethod(klass_camera, "get_pixelWidth", 0, il2cpp_api::mi_Camera_get_pixelWidth, il2cpp_api::fn_Camera_get_pixelWidth) &&
        ResolveManagedMethod(klass_camera, "get_pixelHeight", 0, il2cpp_api::mi_Camera_get_pixelHeight, il2cpp_api::fn_Camera_get_pixelHeight) &&
        ResolveManagedMethod(klass_camera, "get_main", 0, il2cpp_api::mi_Camera_get_main, il2cpp_api::fn_Camera_get_main) &&
        ResolveManagedMethod(klass_smr, "get_bones", 0, il2cpp_api::mi_SMR_get_bones, il2cpp_api::fn_SMR_get_bones);
    if (!engine_methods_ok) { LOGE("Step 5/7 FAILED"); return; }
    LOGI("Step 5/7 OK");

    LOGI("Step 6/7: resolving BotDirector");
    Il2CppClass* klass_bot_director = FindClassAcrossAssemblies("ScarletWork.Training", "BotDirector");
    if (!klass_bot_director) {
        LOGI("Fallback: empty namespace");
        klass_bot_director = FindClassAcrossAssemblies("", "BotDirector");
    }
    if (!klass_bot_director) { LOGE("Step 6/7 FAILED: BotDirector"); return; }

    const MethodInfo* mi_bot_update = nullptr;
    const MethodInfo* mi_cam_post_render = nullptr;
    void* addr_bot_update = nullptr;
    void* addr_cam_post_render = nullptr;
    if (!ResolveManagedMethod(klass_bot_director, "Update", 0, mi_bot_update, addr_bot_update) ||
        !ResolveManagedMethod(klass_camera, "FireOnPostRender", 1, mi_cam_post_render, addr_cam_post_render)) {
        LOGE("Step 6/7 FAILED: method resolution");
        return;
    }
    LOGI("Step 6/7 OK: Update=%p FireOnPostRender=%p", addr_bot_update, addr_cam_post_render);

    LOGI("Step 7/7: installing Dobby hooks");
    int hook_res_1 = DobbyHook(addr_bot_update, reinterpret_cast<void*>(Hooked_BotDirector_Update),
                               reinterpret_cast<void**>(&il2cpp_api::orig_BotDirector_Update));
    int hook_res_2 = DobbyHook(addr_cam_post_render, reinterpret_cast<void*>(Hooked_Camera_FireOnPostRender),
                               reinterpret_cast<void**>(&il2cpp_api::orig_Camera_FireOnPostRender));
    if (hook_res_1 != 0 || hook_res_2 != 0) {
        LOGE("Step 7/7 FAILED: Dobby ret bot=%d cam=%d", hook_res_1, hook_res_2);
        return;
    }
    LOGI("Step 7/7 OK: hooks installed");
}

__attribute__((constructor))
static void OnLibraryLoad() {
    bool expected = false;
    if (g_init_started.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        LOGI("constructor: init thread start");
        std::thread(InitWorkerThread).detach();
    }
}

jobjectArray GetFeatureList(JNIEnv *env, jobject context) {
    jobjectArray ret;
    const char *features[] = { OBFUSCATE("Toggle_ESP") };
    int Total_Feature = (sizeof features / sizeof features[0]);
    ret = (jobjectArray)env->NewObjectArray(Total_Feature, env->FindClass("java/lang/String"), env->NewStringUTF(""));
    for (int i = 0; i < Total_Feature; i++)
        env->SetObjectArrayElement(ret, i, env->NewStringUTF(features[i]));
    return ret;
}

void Changes(JNIEnv *env, jclass clazz, jobject obj, jint featNum, jstring featName, jint value, jlong Lvalue, jboolean boolean, jstring text) {
    LOGI("Changes feat=%d bool=%d", (int)featNum, (int)boolean);
    switch (featNum) {
        case 0: SetESPEnabled(boolean != 0); break;
        default: break;
    }
}
