// tsuicam UEVR adapter: a generic adapter for any Unreal Engine (4/5) game running in VR through UEVR.
// A UEVR plugin: adds a SceneCaptureComponent2D to the player pawn, places it every tick at the tsuicam camera pose
// (taken relative to the HMD, so it follows UEVR's VR origin), renders 1920x1080 and sends it through TsuicamKit
// (Spout2 "tsuicam"). TsuicamKit.dll is loaded from the "tsuicam" folder next to this DLL.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#define WIDL_EXPLICIT_AGGREGATE_RETURNS  // mingw: COM methods returning structs (ID3D12Resource::GetDesc)
#include <d3d12.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "uevr/API.hpp"

using namespace uevr;

namespace {

constexpr int kW = 1920, kH = 1080;
constexpr double kPi = 3.14159265358979323846;

// ---- TsuicamKit (loaded at runtime) ----
struct Kit {
    int (*init)(const char*, int, int);
    int (*get_camera)(float*);
    int (*send_d3d11)(void*);
    int (*send_d3d12)(void*, void*, int);
    int (*set)(const char*, float);
} g_kit{};
bool g_kitReady = false;

HMODULE g_self = nullptr;
std::wstring g_dir;  // folder of this DLL

int g_port = 0;  // 0 = the kit's default. Must match the tsuicam app; read at start only
bool g_showAvatar = true;
bool g_srgb = true;  // sRGB render target (a plain RGBA8 one comes out too dark)
// Exposure overrides for the capture (its auto exposure is computed apart from the player's view and can end up
// much darker). NAN = leave the game's value. Reloaded live when the properties file changes.
float g_exposureBias = NAN;    // exposure compensation in stops
int g_exposureMethod = -1;     // 0 histogram, 1 basic, 2 manual
float g_exposureMin = NAN, g_exposureMax = NAN;
std::atomic<bool> g_ppDirty{true};
int g_d3d12State = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
const UEVR_PluginInitializeParam* g_param = nullptr;
bool g_debug = false;  // debug=true: log the camera math every ~2 s
FILETIME g_cfgTime{};

void Log(const char* fmt, const char* a = "") {
    if (auto* api = API::get().get()) api->log_info(fmt, a);
}

void Logf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    Log("%s", buf);
}

std::wstring ConfigPath() { return g_dir + L"\\tsuicam\\tsuicam_uevr.properties"; }

void LoadConfig() {
    std::ifstream f{std::filesystem::path{ConfigPath()}};
    float bias = NAN, mn = NAN, mx = NAN;
    int method = -1;
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos || line[0] == '#') continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        while (!k.empty() && k.back() == ' ') k.pop_back();
        if (k == "showAvatar") g_showAvatar = v.find("false") == std::string::npos;
        else if (k == "port") g_port = std::atoi(v.c_str());
        else if (k == "srgb") g_srgb = v.find("false") == std::string::npos;
        else if (k == "exposureBias") bias = std::strtof(v.c_str(), nullptr);
        else if (k == "exposureMethod") method = std::atoi(v.c_str());
        else if (k == "exposureMin") mn = std::strtof(v.c_str(), nullptr);
        else if (k == "exposureMax") mx = std::strtof(v.c_str(), nullptr);
        else if (k == "d3d12State") g_d3d12State = (int)std::strtol(v.c_str(), nullptr, 0);
        else if (k == "debug") g_debug = v.find("true") != std::string::npos;
    }
    g_exposureBias = bias;
    g_exposureMethod = method;
    g_exposureMin = mn;
    g_exposureMax = mx;
    g_ppDirty = true;
}

// Reloads the properties file when it changed (checked about once a second).
void PollConfig() {
    static int tick = 0;
    if (++tick % 60) return;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(ConfigPath().c_str(), GetFileExInfoStandard, &a)) return;
    if (CompareFileTime(&a.ftLastWriteTime, &g_cfgTime) == 0) return;
    g_cfgTime = a.ftLastWriteTime;
    LoadConfig();
    Log("[tsuicam] settings reloaded%s", "");
}

bool LoadKit() {
    std::wstring path = g_dir + L"\\tsuicam\\TsuicamKit.dll";
    HMODULE m = LoadLibraryW(path.c_str());
    if (!m) return false;
    g_kit.init = (int (*)(const char*, int, int))GetProcAddress(m, "tak_init");
    g_kit.get_camera = (int (*)(float*))GetProcAddress(m, "tak_get_camera");
    g_kit.send_d3d11 = (int (*)(void*))GetProcAddress(m, "tak_send_frame_d3d11");
    g_kit.set = (int (*)(const char*, float))GetProcAddress(m, "tak_set");
    g_kit.send_d3d12 = (int (*)(void*, void*, int))GetProcAddress(m, "tak_send_frame_d3d12");  // optional
    if (!g_kit.init || !g_kit.get_camera || !g_kit.send_d3d11 || !g_kit.set) return false;
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string game = exe;
    game = game.substr(game.find_last_of("\\/") + 1);
    game = game.substr(0, game.rfind('.'));
    return g_kit.init(game.c_str(), g_port, 0 /* OpenVR space */) == 1;
}

// ---- small math (UE: X fwd, Y right, Z up, left-handed; OpenVR: X right, Y up, -Z fwd) ----
struct V3 { double x, y, z; };
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

struct M3 { V3 c[3]; };  // columns = local axes in parent space (OpenVR)

M3 FromQuat(double x, double y, double z, double w) {
    return {{{1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w)},
             {2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w)},
             {2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y)}}};
}
V3 MulT(const M3& m, V3 v) { return {Dot(m.c[0], v), Dot(m.c[1], v), Dot(m.c[2], v)}; }  // m^T * v

// OpenVR camera-local vector -> UE camera-local (fwd, right, up)
V3 VrToUeLocal(V3 v) { return {-v.z, v.x, v.y}; }

struct Axes { V3 x, y, z; };  // UE forward, right, up in world

Axes FromRotator(double pitch, double yaw, double roll) {
    double p = pitch * kPi / 180, y = yaw * kPi / 180, r = roll * kPi / 180;
    double SP = std::sin(p), CP = std::cos(p), SY = std::sin(y), CY = std::cos(y), SR = std::sin(r), CR = std::cos(r);
    return {{CP * CY, CP * SY, SP},
            {SR * SP * CY - CR * SY, SR * SP * SY + CR * CY, -SR * CP},
            {-(CR * SP * CY + SR * SY), CY * SR - CR * SP * SY, CR * CP}};
}

void ToRotator(const Axes& a, double out[3]) {  // pitch, yaw, roll (degrees)
    double pitch = std::atan2(a.x.z, std::sqrt(a.x.x * a.x.x + a.x.y * a.x.y));
    double yaw = std::atan2(a.x.y, a.x.x);
    V3 sy = {-std::sin(yaw), std::cos(yaw), 0};
    double roll = std::atan2(Dot(a.z, sy), Dot(a.y, sy));
    out[0] = pitch * 180 / kPi;
    out[1] = yaw * 180 / kPi;
    out[2] = roll * 180 / kPi;
}

V3 ToWorld(const Axes& a, V3 l) { return a.x * l.x + a.y * l.y + a.z * l.z; }

// ---- eye pose from UEVR (game thread) ----
std::mutex g_eyeLock;
// Indexed by the view index UEVR reports: 0/1 on newer engines, 1/2 (EStereoscopicPass) on older UE4.
V3 g_eyePos[4];
double g_eyeRot[4][3];
float g_worldToMeters = 100.f;
bool g_haveEyes[4] = {};
std::atomic<int> g_isDouble{-1};

// ---- UFunction calls by parameter name ----
struct Call {
    API::UFunction* fn = nullptr;
    std::vector<uint8_t> buf;
    Call(API::UObject* obj, const wchar_t* name) {
        if (obj) fn = obj->get_class()->find_function(name);
        if (fn) buf.assign((size_t)fn->get_properties_size() + 64, 0);
    }
    int Offset(const wchar_t* p) const {
        for (auto* f = fn ? fn->get_child_properties() : nullptr; f; f = f->get_next())
            if (f->get_fname()->to_string() == p) return ((API::FProperty*)f)->get_offset();
        return -1;
    }
    template <class T> void Set(const wchar_t* p, const T& v) {
        int o = Offset(p);
        if (o >= 0) std::memcpy(&buf[o], &v, sizeof v);
    }
    void SetRaw(const wchar_t* p, const void* v, size_t n) {
        int o = Offset(p);
        if (o >= 0) std::memcpy(&buf[o], v, n);
    }
    template <class T> T Get(const wchar_t* p) const {
        T v{};
        int o = Offset(p);
        if (o >= 0) std::memcpy(&v, &buf[o], sizeof v);
        return v;
    }
    bool Run(API::UObject* obj) {
        if (!fn || !obj) return false;
        obj->process_event(fn, buf.data());
        return true;
    }
};

void SetVector(Call& c, const wchar_t* name, V3 v, bool dbl) {
    if (dbl) { double d[3] = {v.x, v.y, v.z}; c.SetRaw(name, d, sizeof d); }
    else { float f[3] = {(float)v.x, (float)v.y, (float)v.z}; c.SetRaw(name, f, sizeof f); }
}

// ---- post-process overrides on the capture (by reflection, so no engine offsets) ----
API::FProperty* FindProp(API::UStruct* st, const wchar_t* name) {
    for (auto* f = st ? st->get_child_properties() : nullptr; f; f = f->get_next())
        if (f->get_fname()->to_string() == name) return (API::FProperty*)f;
    return nullptr;
}

void SetOverride(API::UStruct* st, uint8_t* pp, const wchar_t* flag, bool on) {
    auto* b = (API::FBoolProperty*)FindProp(st, flag);
    if (!b) return;
    uint8_t* p = pp + b->get_offset() + b->get_byte_offset();
    if (on) *p |= (uint8_t)b->get_byte_mask();
    else *p &= (uint8_t)~b->get_byte_mask();
}

void SetFloatField(API::UStruct* st, uint8_t* pp, const wchar_t* name, float v) {
    if (auto* f = FindProp(st, name)) std::memcpy(pp + f->get_offset(), &v, sizeof v);
}

void ApplyPostProcess(API::UObject* comp) {
    auto* st = API::get()->find_uobject<API::UStruct>(L"ScriptStruct /Script/Engine.PostProcessSettings");
    auto* pp = comp->get_property_data<uint8_t>(L"PostProcessSettings");
    if (!st || !pp) return;
    SetOverride(st, pp, L"bOverride_AutoExposureBias", !std::isnan(g_exposureBias));
    if (!std::isnan(g_exposureBias)) SetFloatField(st, pp, L"AutoExposureBias", g_exposureBias);
    SetOverride(st, pp, L"bOverride_AutoExposureMethod", g_exposureMethod >= 0);
    if (g_exposureMethod >= 0)
        if (auto* f = FindProp(st, L"AutoExposureMethod")) pp[f->get_offset()] = (uint8_t)g_exposureMethod;
    SetOverride(st, pp, L"bOverride_AutoExposureMinBrightness", !std::isnan(g_exposureMin));
    if (!std::isnan(g_exposureMin)) SetFloatField(st, pp, L"AutoExposureMinBrightness", g_exposureMin);
    SetOverride(st, pp, L"bOverride_AutoExposureMaxBrightness", !std::isnan(g_exposureMax));
    if (!std::isnan(g_exposureMax)) SetFloatField(st, pp, L"AutoExposureMaxBrightness", g_exposureMax);
    if (auto* w = comp->get_property_data<float>(L"PostProcessBlendWeight")) *w = 1.f;
}

// ---- capture state ----
API::UObject* g_pawn = nullptr;
API::UObject* g_capture = nullptr;
std::atomic<API::UObject*> g_target{nullptr};  // UTextureRenderTarget2D
std::atomic<ID3D11Texture2D*> g_native{nullptr};

bool CreateCapture(API::UObject* pawn) {
    auto& api = API::get();
    auto* captureClass = api->find_uobject<API::UClass>(L"Class /Script/Engine.SceneCaptureComponent2D");
    auto* renderLibClass = api->find_uobject<API::UClass>(L"Class /Script/Engine.KismetRenderingLibrary");
    if (!captureClass || !renderLibClass) return false;

    // AActor::AddComponentByClass (Blueprint-callable, so no engine offsets needed)
    Call add(pawn, L"AddComponentByClass");
    add.Set(L"Class", (API::UObject*)captureClass);
    add.Set(L"bManualAttachment", false);
    if (g_isDouble == 1) {
        double t[12] = {0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0};  // FTransform: rotation, translation, scale
        add.SetRaw(L"RelativeTransform", t, sizeof t);
    } else {
        float t[12] = {0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0};
        add.SetRaw(L"RelativeTransform", t, sizeof t);
    }
    add.Set(L"bDeferredFinish", false);
    if (!add.Run(pawn)) return false;
    auto* comp = add.Get<API::UObject*>(L"ReturnValue");
    if (!comp) return false;

    // Place it in world space, not relative to the pawn
    Call abs(comp, L"K2_SetAbsolute");
    abs.Set(L"bNewAbsoluteLocation", true);
    abs.Set(L"bNewAbsoluteRotation", true);
    abs.Set(L"bNewAbsoluteScale", false);
    abs.Run(comp);

    auto* lib = renderLibClass->get_class_default_object();
    Call mk(lib, L"CreateRenderTarget2D");
    mk.Set(L"WorldContextObject", pawn);
    mk.Set(L"Width", (int32_t)kW);
    mk.Set(L"Height", (int32_t)kH);
    mk.Set(L"Format", (uint8_t)(g_srgb ? 3 : 2));  // RTF_RGBA8_SRGB / RTF_RGBA8
    float clear[4] = {0, 0, 0, 1};
    mk.SetRaw(L"ClearColor", clear, sizeof clear);
    mk.Set(L"bAutoGenerateMipMaps", false);
    if (!mk.Run(lib)) return false;
    auto* rt = mk.Get<API::UObject*>(L"ReturnValue");
    if (!rt) return false;

    if (auto* p = comp->get_property_data<API::UObject*>(L"TextureTarget")) *p = rt;
    if (auto* p = comp->get_property_data<uint8_t>(L"CaptureSource")) *p = 2;  // SCS_FinalColorLDR
    if (!g_showAvatar) {
        Call hide(comp, L"HideActorComponents");
        hide.Set(L"InActor", pawn);
        hide.Run(comp);
    }
    g_capture = comp;
    g_ppDirty = true;
    g_native = nullptr;
    g_target = rt;
    Log("[tsuicam] scene capture created%s", g_showAvatar ? "" : " (avatar hidden)");
    return true;
}

void OnPreEngineTick(UEVR_UGameEngineHandle, float) {
    if (!g_kitReady || g_isDouble < 0) return;
    auto& api = API::get();
    auto* pawn = api->get_local_pawn(0);
    if (!pawn) return;
    if (pawn != g_pawn) {
        g_pawn = pawn;
        g_capture = nullptr;
        g_target = nullptr;
        if (!CreateCapture(pawn)) return;
    }
    if (!g_capture) return;
    PollConfig();
    if (g_ppDirty.exchange(false)) ApplyPostProcess(g_capture);

    float cam[8];
    if (g_kit.get_camera(cam) != 1) {
        static int n = 0;
        if (g_debug && ++n % 120 == 1) Log("[tsuicam] dbg no fresh camera pose from tsuicam%s", "");
        return;
    }

    V3 eye;
    double eyeRot[3];
    float w2m;
    {
        std::lock_guard<std::mutex> lock(g_eyeLock);
        int n = 0, first = -1;
        eye = {0, 0, 0};
        for (int i = 0; i < 4; i++)
            if (g_haveEyes[i]) { eye = eye + g_eyePos[i]; n++; if (first < 0) first = i; }
        if (n == 0) return;
        eye = eye * (1.0 / n);  // centre between the eyes
        std::memcpy(eyeRot, g_eyeRot[first], sizeof eyeRot);
        w2m = g_worldToMeters;
    }

    // Camera relative to the HMD, in the HMD's OpenVR-local frame
    auto hmd = API::VR::get_pose(0);
    M3 rh = FromQuat(hmd.rotation.x, hmd.rotation.y, hmd.rotation.z, hmd.rotation.w);
    M3 rc = FromQuat(cam[3], cam[4], cam[5], cam[6]);
    V3 d = MulT(rh, V3{cam[0] - hmd.position.x, cam[1] - hmd.position.y, cam[2] - hmd.position.z});
    V3 right = MulT(rh, rc.c[0]), up = MulT(rh, rc.c[1]), back = MulT(rh, rc.c[2]);

    Axes e = FromRotator(eyeRot[0], eyeRot[1], eyeRot[2]);
    V3 pos = eye + ToWorld(e, VrToUeLocal(d) * w2m);
    Axes c{ToWorld(e, VrToUeLocal(back * -1)), ToWorld(e, VrToUeLocal(right)), ToWorld(e, VrToUeLocal(up))};
    double rot[3];
    ToRotator(c, rot);

    bool dbl = g_isDouble == 1;
    Call set(g_capture, L"K2_SetWorldLocationAndRotation");
    SetVector(set, L"NewLocation", pos, dbl);
    SetVector(set, L"NewRotation", V3{rot[0], rot[1], rot[2]}, dbl);
    set.Set(L"bSweep", false);
    set.Set(L"bTeleport", true);
    bool ran = set.Run(g_capture);
    static int dbg = 0;
    if (g_debug && ++dbg % 120 == 1) {
        Logf("[tsuicam] dbg cam=(%.2f %.2f %.2f) hmd=(%.2f %.2f %.2f) d=(%.2f %.2f %.2f) eye=(%.0f %.0f %.0f) rot=(%.0f %.0f %.0f) "
             "w2m=%.0f out=(%.0f %.0f %.0f) outRot=(%.0f %.0f %.0f) setFn=%d dbl=%d",
             cam[0], cam[1], cam[2], hmd.position.x, hmd.position.y, hmd.position.z, d.x, d.y, d.z, eye.x, eye.y, eye.z,
             eyeRot[0], eyeRot[1], eyeRot[2], w2m, pos.x, pos.y, pos.z, rot[0], rot[1], rot[2], ran ? 1 : 0, dbl ? 1 : 0);
        Call get(g_capture, L"K2_GetComponentLocation");
        if (get.Run(g_capture)) {
            if (dbl) { auto v = get.Get<std::array<double, 3>>(L"ReturnValue"); Logf("[tsuicam] dbg capture at (%.0f %.0f %.0f)", v[0], v[1], v[2]); }
            else { auto v = get.Get<std::array<float, 3>>(L"ReturnValue"); Logf("[tsuicam] dbg capture at (%.0f %.0f %.0f)", v[0], v[1], v[2]); }
        }
    }

    // tsuicam sends vertical FOV; UE wants horizontal
    double hfov = 2 * std::atan(std::tan(cam[7] * kPi / 360) * kW / kH) * 180 / kPi;
    if (auto* p = g_capture->get_property_data<float>(L"FOVAngle")) *p = (float)hfov;
}

void OnPostStereo(UEVR_StereoRenderingDeviceHandle, int view, float w2m, UEVR_Vector3f* position, UEVR_Rotatorf* rotation,
                  bool is_double) {
    if (view < 0 || view > 3 || !position || !rotation) return;
    g_isDouble = is_double ? 1 : 0;
    std::lock_guard<std::mutex> lock(g_eyeLock);
    if (is_double) {
        auto* p = (double*)position;
        auto* r = (double*)rotation;
        g_eyePos[view] = {p[0], p[1], p[2]};
        g_eyeRot[view][0] = r[0]; g_eyeRot[view][1] = r[1]; g_eyeRot[view][2] = r[2];
    } else {
        g_eyePos[view] = {position->x, position->y, position->z};
        g_eyeRot[view][0] = rotation->pitch; g_eyeRot[view][1] = rotation->yaw; g_eyeRot[view][2] = rotation->roll;
    }
    g_worldToMeters = w2m;
    g_haveEyes[view] = true;
}

// ---- find the ID3D11Texture2D behind the render target ----
// UE keeps it a few pointers deep (UTexture -> FTextureResource -> FRHITexture -> ID3D11Texture2D) at
// version-specific offsets, so search those pointers for an object with the ID3D11Texture2D vtable and our size.
// Readable-memory check with a small cache of known regions (the searches below probe many pointers).
std::vector<std::pair<uintptr_t, uintptr_t>> g_readable;

bool Readable(const void* p, size_t n) {
    uintptr_t a = (uintptr_t)p, e = a + n;
    for (auto& r : g_readable)
        if (a >= r.first && e <= r.second) return true;
    MEMORY_BASIC_INFORMATION mbi;
    if (!p || VirtualQuery(p, &mbi, sizeof mbi) == 0) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)))
        return false;
    uintptr_t rb = (uintptr_t)mbi.BaseAddress, re = rb + mbi.RegionSize;
    if (g_readable.size() < 4096) g_readable.emplace_back(rb, re);
    return e <= re;
}

ID3D11Texture2D* Search(const void* obj, int depth, void* vtable, std::unordered_set<const void*>& seen) {
    constexpr size_t kSpan = 0x400;
    if (!Readable(obj, kSpan) || !seen.insert(obj).second) return nullptr;
    auto* words = (void* const*)obj;
    for (size_t i = 0; i < kSpan / sizeof(void*); i++) {
        void* p = words[i];
        if (((uintptr_t)p & 7) != 0 || (uintptr_t)p < 0x10000) continue;
        if (Readable(p, sizeof(void*)) && *(void**)p == vtable) {
            auto* t = (ID3D11Texture2D*)p;
            D3D11_TEXTURE2D_DESC d;
            t->GetDesc(&d);
            if (d.Width == (UINT)kW && d.Height == (UINT)kH) return t;
        }
        if (depth > 0)
            if (auto* t = Search(p, depth - 1, vtable, seen)) return t;
    }
    return nullptr;
}

int g_searchCooldown = 0;

void OnPostRenderDx11(void* context, void*, void*) {
    auto* rt = g_target.load();
    if (!rt || !g_kitReady) return;
    auto* tex = g_native.load();
    if (!tex) {
        if (g_searchCooldown-- > 0) return;
        g_searchCooldown = 60;
        ID3D11Device* dev = nullptr;
        ((ID3D11DeviceContext*)context)->GetDevice(&dev);
        if (!dev) return;
        D3D11_TEXTURE2D_DESC d{};
        d.Width = d.Height = 4;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D* probe = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &probe))) {
            g_readable.clear();
            std::unordered_set<const void*> seen;
            tex = Search(rt, 2, *(void**)probe, seen);  // rt -> resource -> RHI texture -> ID3D11Texture2D
            probe->Release();
        }
        dev->Release();
        if (!tex) return;
        g_native = tex;
        Log("[tsuicam] found the capture texture%s", "");
    }
    g_kit.send_d3d11(tex);
}

// D3D12: the texture is an ID3D12Resource. Its vtable lives in D3D12Core.dll / d3d12.dll, so only objects whose
// vtable points there are asked (QueryInterface) whether they are a 1920x1080 2D texture.
bool InModule(HMODULE m, const void* p) {
    if (!m) return false;
    auto* dos = (IMAGE_DOS_HEADER*)m;
    auto* nt = (IMAGE_NT_HEADERS*)((uint8_t*)m + dos->e_lfanew);
    return (uintptr_t)p >= (uintptr_t)m && (uintptr_t)p < (uintptr_t)m + nt->OptionalHeader.SizeOfImage;
}

bool InD3D12Module(const void* vtable) {
    return InModule(GetModuleHandleA("D3D12Core.dll"), vtable) || InModule(GetModuleHandleA("d3d12.dll"), vtable);
}

ID3D12Resource* Search12(const void* obj, int depth, std::unordered_set<const void*>& seen) {
    constexpr size_t kSpan = 0x400;
    if (!Readable(obj, kSpan) || !seen.insert(obj).second) return nullptr;
    auto* words = (void* const*)obj;
    for (size_t i = 0; i < kSpan / sizeof(void*); i++) {
        void* p = words[i];
        if (((uintptr_t)p & 7) != 0 || (uintptr_t)p < 0x10000) continue;
        if (Readable(p, sizeof(void*)) && InD3D12Module(*(void**)p)) {
            ID3D12Resource* r = nullptr;
            if (SUCCEEDED(((IUnknown*)p)->QueryInterface(__uuidof(ID3D12Resource), (void**)&r)) && r) {
                D3D12_RESOURCE_DESC d;
#ifdef __MINGW32__
                r->GetDesc(&d);  // see WIDL_EXPLICIT_AGGREGATE_RETURNS
#else
                d = r->GetDesc();
#endif
                r->Release();
                if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == (UINT64)kW && d.Height == (UINT)kH)
                    return r;
            }
            continue;
        }
        if (depth > 0)
            if (auto* r = Search12(p, depth - 1, seen)) return r;
    }
    return nullptr;
}

std::atomic<ID3D12Resource*> g_native12{nullptr};
API::UObject* g_native12For = nullptr;

void OnPostRenderDx12(void*, void*, void*) {
    auto* rt = g_target.load();
    if (!rt || !g_kitReady || !g_kit.send_d3d12 || !g_param || !g_param->renderer) return;
    void* queue = g_param->renderer->command_queue;
    if (!queue) return;
    if (g_native12For != rt) { g_native12 = nullptr; g_native12For = rt; }
    auto* tex = g_native12.load();
    if (!tex) {
        if (g_searchCooldown-- > 0) return;
        g_searchCooldown = 60;
        g_readable.clear();
        std::unordered_set<const void*> seen;
        tex = Search12(rt, 3, seen);  // rt -> resource -> RHI texture -> (location) -> ID3D12Resource
        if (!tex) return;
        g_native12 = tex;
        Log("[tsuicam] found the capture texture (D3D12)%s", "");
    }
    int r = g_kit.send_d3d12(queue, tex, g_d3d12State);
    static bool warned = false;
    if (r < 0 && !warned) { warned = true; Logf("[tsuicam] D3D12 send failed: %d", r); }
}

}  // namespace

extern "C" __declspec(dllexport) void uevr_plugin_required_version(UEVR_PluginVersion* version) {
    version->major = UEVR_PLUGIN_VERSION_MAJOR;
    version->minor = 0;  // only long-standing API parts are used
    version->patch = 0;
}

extern "C" __declspec(dllexport) bool uevr_plugin_initialize(const UEVR_PluginInitializeParam* param) {
    API::initialize(param);
    g_param = param;
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(g_self, buf, MAX_PATH);
    g_dir = buf;
    g_dir = g_dir.substr(0, g_dir.find_last_of(L"\\/"));
    LoadConfig();
    g_kitReady = LoadKit();
    if (!g_kitReady) {
        Log("[tsuicam] could not load tsuicam\\TsuicamKit.dll or listen on its UDP port%s", "");
        return true;
    }
    param->sdk->callbacks->on_pre_engine_tick(&OnPreEngineTick);
    param->sdk->callbacks->on_post_calculate_stereo_view_offset(&OnPostStereo);
    param->callbacks->on_post_render_vr_framework_dx11(&OnPostRenderDx11);
    param->callbacks->on_post_render_vr_framework_dx12(&OnPostRenderDx12);
    Log("[tsuicam] ready (showAvatar=%s)", g_showAvatar ? "true" : "false");
    return true;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) g_self = module;
    return TRUE;
}
