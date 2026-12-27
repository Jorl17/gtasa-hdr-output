/* AppRecipes.HdrOutput.asi: HDR output for GTA San Andreas with SA Proper Shaders.
 *
 * Direct3D 9 cannot show an HDR picture on Windows. We hook the game's Direct3D 9 device below Proper Shaders and,
 * in place of its Present, copy the finished frame into a texture shared with Direct3D 11. Direct3D 11 then draws the
 * frame into an HDR swap chain on the game's window: 16-bit float, scRGB (linear, Rec. 709 primaries, 1.0 = 80 nits).
 *
 * The game's device is a plain Direct3D 9 device, and d3d9.dll lets it create a shared texture only when a field of
 * the device object holds a set value: in d3d9.dll's CreateTexture, the helper it calls checks
 * "cmp dword [device + offset], value" before it accepts a shared handle. We read the offset and the value from those
 * instructions, confirm on a throwaway plain device that setting the field turns sharing on, and set it on the game's
 * device only around our own CreateTexture, putting the old value back right after.
 *
 * Stage 1, this file: the frame is SDR, so the shader only expands it. Up to the midtones it keeps the picture as it
 * is, at PaperWhiteNits; the highlights rise towards PeakNits. The HUD is part of the frame and rises with it.
 * Settings are in AppRecipes.HdrOutput.ini next to this file. With Enabled = 0, or when anything fails, the game shows
 * its frames through Direct3D 9 as before, and the reason is in AppRecipes.HdrOutput.log. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include "plugin_log.h"
#include <d3d9.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <algorithm>

namespace {

const int kSceneRing = 7;    // scenes kept: the current one and up to 6 older
const int kPictureRing = 3;  // pictures kept: the current one and up to 2 older

char g_dir[MAX_PATH];
DWORD g_main_thread;
char g_log[MAX_PATH];

void log_line(const char *format, ...) {
    va_list args;
    va_start(args, format);
    plugin_log_v(g_log, format, args);
    va_end(args);
}

enum { MODE_STRETCH = 0, MODE_SCENE = 1, MODE_OFF = 2, MODE_DIAGNOSTICS = 3 }; // Mode in the ini is 0 to 2

struct Settings {
    bool enabled = true;
    int mode = 1; // MODE_SCENE, MODE_STRETCH or MODE_OFF
    int toggle_key = VK_F9;
    bool scene_copy_at_present = false; // copy the scene when the frame is shown, not at the start of Composite
    int scene_offset = 0;               // frames the scene is older (1 to 6) or the picture older (-1, -2)
    int align_key = VK_F10;
    bool test_start_new_game = false;
    int test_exit_after_seconds = 0;
    bool debug_fake_scene = false;
    bool status_report = false;       // log the state of the output now and then, which waits for the graphics card
    bool log_brightness = false;      // write the brightness of the picture and the scene to a CSV file
    bool wait_for_frame = false;      // show the newest frame, and let the processor wait for the graphics card each time
    int test_toggle_every_frames = 0; // test: switch as with the toggle key every N frames // use the finished frame as the scene, to test the scene path without Proper Shaders
    float paper_white_nits = 203.0f;
    float peak_nits = 600.0f;
    float highlight_power = 4.0f;
    float saturation = 0.0f; // 0 to 1: colours pushed away from grey, into the wider range of HDR
    int saturation_key = VK_F7;
};
Settings g_settings;
char g_ini[MAX_PATH];

float ini_float(const char *ini, const char *key, float fallback) {
    char text[64];
    GetPrivateProfileStringA("HDR", key, "", text, sizeof text, ini);
    return text[0] ? (float)std::atof(text) : fallback;
}

/* The settings that can change while the game runs. */
void read_picture_settings() {
    const char *ini = g_ini;
    const int mode = (int)GetPrivateProfileIntA("HDR", "Mode", MODE_SCENE, ini);
    g_settings.mode = mode >= MODE_STRETCH && mode <= MODE_OFF ? mode : MODE_SCENE;
    g_settings.paper_white_nits = ini_float(ini, "PaperWhiteNits", g_settings.paper_white_nits);
    g_settings.peak_nits = ini_float(ini, "PeakNits", g_settings.peak_nits);
    g_settings.highlight_power = ini_float(ini, "HighlightPower", g_settings.highlight_power);
    g_settings.saturation = std::clamp(ini_float(ini, "Saturation", g_settings.saturation), 0.0f, 1.0f);
    if (g_settings.peak_nits < g_settings.paper_white_nits) g_settings.peak_nits = g_settings.paper_white_nits;
}

/* The App Recipes page in the SleekConfig menu calls this after it writes to our ini. */
extern "C" __declspec(dllexport) void AppRecipes_ReadSettings() {
    read_picture_settings();
}

void read_settings() {
    const char *ini = g_ini;
    std::snprintf(g_ini, sizeof g_ini, "%sAppRecipes.HdrOutput.ini", g_dir);
    g_settings.enabled = GetPrivateProfileIntA("HDR", "Enabled", 1, ini) != 0;
    g_settings.toggle_key = (int)GetPrivateProfileIntA("HDR", "ToggleKey", VK_F9, ini);
    g_settings.scene_copy_at_present = GetPrivateProfileIntA("HDR", "SceneCopyAtPresent", 0, ini) != 0;
    g_settings.wait_for_frame = GetPrivateProfileIntA("HDR", "WaitForFrame", 0, ini) != 0;
    char offset[16];
    GetPrivateProfileStringA("HDR", "SceneOffset", "2", offset, sizeof offset, ini);
    g_settings.scene_offset = std::clamp(std::atoi(offset), -(kPictureRing - 1), kSceneRing - 1);
    g_settings.align_key = (int)GetPrivateProfileIntA("HDR", "AlignKey", VK_F10, ini);
    read_picture_settings();
    g_settings.saturation_key = (int)GetPrivateProfileIntA("HDR", "SaturationKey", VK_F7, ini);
    g_settings.test_start_new_game = GetPrivateProfileIntA("Test", "StartNewGame", 0, ini) != 0;
    g_settings.test_exit_after_seconds = (int)GetPrivateProfileIntA("Test", "ExitAfterSeconds", 0, ini);
    g_settings.debug_fake_scene = GetPrivateProfileIntA("Test", "FakeScene", 0, ini) != 0;
    g_settings.test_toggle_every_frames = (int)GetPrivateProfileIntA("Test", "ToggleEveryFrames", 0, ini);
    g_settings.status_report = GetPrivateProfileIntA("Test", "StatusReport", 0, ini) != 0;
    g_settings.log_brightness = GetPrivateProfileIntA("Test", "LogBrightness", 0, ini) != 0;
}

const char kShader[] = R"(
Texture2D<float4> frame : register(t0);
Texture2D<float4> scene : register(t1);
Texture2D<float4> ratio_mid : register(t2);
Texture2D<float4> ratio_high : register(t3);
Texture2D<float4> fit_state : register(t4);
SamplerState point_sampler : register(s0);
cbuffer Tone : register(b0) { float paper; float peak; float power; float has_scene; float ratio_mip; float use_scene; float blend; float saturation; float lights; float distorted; float2 unused; };

float4 vs(uint id : SV_VertexID, out float2 uv : TEXCOORD0) : SV_Position {
    uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float3 srgb_to_linear(float3 c) {
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// Hue in degrees, 0 to 360 (0 red, 30 orange, 60 yellow, 120 green, 240 blue), of the colour as the screen shows
// it: on linear light, oranges and yellows bunch up near red.
float hue(float3 linear_colour) {
    float3 c = pow(max(linear_colour, 0.0), 1.0 / 2.2);
    float top = max(c.r, max(c.g, c.b)), bottom = min(c.r, min(c.g, c.b)), range = top - bottom;
    if (range <= 1e-6) return 0.0;
    float h = top == c.r ? (c.g - c.b) / range : top == c.g ? 2.0 + (c.b - c.r) / range : 4.0 + (c.r - c.g) / range;
    return frac(h / 6.0) * 360.0;
}

// How much saturation a colour gets, from the colour and the brightest channel of the SDR picture. Golden and yellow
// tones (from about 33 to 75 degrees) get none. Oranges (about 5 to 33 degrees) get none when dark, which are the
// browns, and the full amount when bright. Reds, greens, blues and purples get the full amount. The changes between
// them are soft.
float saturation_weight(float3 c, float brightest) {
    float h = hue(c);
    float yellow = smoothstep(28.0, 38.0, h) * (1.0 - smoothstep(70.0, 85.0, h));
    float orange = smoothstep(3.0, 10.0, h) * (1.0 - smoothstep(28.0, 38.0, h));
    float dark = 1.0 - smoothstep(0.35, 0.7, brightest);
    return 1.0 - max(yellow, orange * dark);
}

// How much a pixel counts as a light at night, 0 to 1: it is several times brighter than the midtones of the scene and
// not dark in the picture. We use the brightest channel, so that red and blue signs count as much as white lamps. White
// text of the HUD is bright only in the picture, so it does not count.
float light_weight(float3 picture, float3 in_scene, float log_midtones) {
    float shown = max(picture.r, max(picture.g, picture.b)), source = max(in_scene.r, max(in_scene.g, in_scene.b));
    float stands_out = smoothstep(2.5, 7.0, source * exp(-log_midtones));
    return stands_out * smoothstep(0.06, 0.35, shown);
}

// Samples of Proper Shaders' curve from scene to picture, as averages of log brightness: in the midtones (target 0)
// and in the bright areas below white (target 1), each (log picture, log scene, share).
// Target 2 has the average log brightness of the whole picture and scene, for LogBrightness.
struct Ratios { float4 mid : SV_Target0; float4 high : SV_Target1; float4 all : SV_Target2; };
Ratios ps_ratio(float4 pos : SV_Position, float2 uv : TEXCOORD0) {
    float3 shown = srgb_to_linear(saturate(frame.SampleLevel(point_sampler, uv, 0).rgb));
    float3 source = max(scene.SampleLevel(point_sampler, uv, 0).rgb, 0.0);
    float ys = luma(shown), yh = luma(source);
    float ls = log(max(ys, 1e-5)), lh = log(max(yh, 1e-5));
    float m = (ys > 0.02 && ys < 0.35 && yh > 1e-4) ? 1.0 : 0.0;
    float h = (ys > 0.6 && ys < 0.95 && yh > 1e-4) ? 1.0 : 0.0;
    Ratios r;
    r.mid = float4(m * ls, m * lh, m, m * (ls - lh) * (ls - lh)); // w: for the scatter of the ratio
    float4 fit = fit_state.SampleLevel(point_sampler, float2(0.5, 0.5), 0);
    r.high = float4(h * ls, h * lh, h, lights > 0.0 && fit.z > 0.5 ? light_weight(shown, source, fit.w) : 0.0); // w: for the log
    r.all = float4(ls, lh, 1, 0);
    return r;
}

// Proper Shaders' curve from scene to picture, fitted as picture = c * scene^p through the midtones and the bright
// areas below white, and blended into the last fit by `blend` per frame, so it glides instead of jumping as the view
// changes. Output (log c, p, valid, log brightness of the scene in the midtones). With too few bright samples the exponent keeps its last value.
float4 ps_fit(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 a = ratio_mid.SampleLevel(point_sampler, float2(0.5, 0.5), ratio_mip);
    float4 b = ratio_high.SampleLevel(point_sampler, float2(0.5, 0.5), ratio_mip);
    float4 last = fit_state.SampleLevel(point_sampler, float2(0.5, 0.5), 0);
    if (a.z < 0.01) return last;
    float ls_m = a.x / a.z, lh_m = a.y / a.z;
    float p = last.z > 0.5 ? last.y : 1.0;
    if (b.z > 0.002) {
        float ls_h = b.x / b.z, lh_h = b.y / b.z;
        if (lh_h - lh_m > 0.1) p = clamp((ls_h - ls_m) / (lh_h - lh_m), 0.5, 4.0);
    }
    float4 now = float4(ls_m - p * lh_m, p, 1.0, lh_m);
    return last.z > 0.5 ? lerp(last, now, blend) : now;
}

float4 ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float3 c = srgb_to_linear(saturate(frame.Sample(point_sampler, uv).rgb));
    float ys = luma(c);
    float top = peak / paper;
    float gain;
    float4 a = ratio_mid.SampleLevel(point_sampler, float2(0.5, 0.5), ratio_mip);
    float4 b = ratio_high.SampleLevel(point_sampler, float2(0.5, 0.5), ratio_mip);
    if (use_scene > 2.5) return float4(a.z, b.z, has_scene, use_scene); // diagnostics: what the shader reads
    if (use_scene > 1.5) return float4(c * paper, 1.0);                 // off: the SDR picture unchanged
    float4 fit = fit_state.SampleLevel(point_sampler, float2(0.5, 0.5), 0);
    float stretched = 1.0 + (top - 1.0) * pow(max(ys, 0.0), power); // stage 1: expand the SDR picture
    if (use_scene > 0.5 && has_scene > 0.5 && fit.z > 0.5) {
        // Real HDR: Proper Shaders' curve (see ps_fit), continued past white. A bright pixel shows as bright as that
        // curve says, up to the peak. Midtones and colours stay as Proper Shaders made them.
        float p = fit.y, log_c = fit.x;
        float3 source = max(scene.Sample(point_sampler, uv).rgb, 0.0);
        float yh = luma(source);
        float wanted = exp(log_c + p * log(max(yh, 1e-5)));
        float w = smoothstep(0.6, 0.95, ys);
        // A soft shoulder: the extra brightness approaches the peak gradually instead of being cut off at it.
        float extra = max(wanted / max(ys, 1e-4) - 1.0, 0.0), room = top - 1.0;
        gain = lerp(1.0, 1.0 + room * extra / (extra + room), w);
        // The "HDR lights" filter styles: lamps, their glow, signs and windows at night also rise, up to 1 + lights.
        if (lights > 0.0) gain = max(gain, min(1.0 + lights * light_weight(c, source, fit.w), top / max(ys, 1e-4)));
        // While a mod distorts the picture, the scene does not match it pixel by pixel (see picture_distortion).
        gain = lerp(gain, stretched, distorted);
    } else {
        gain = stretched;
    }
    // Saturation: colours pushed away from grey at the same brightness. In scRGB a channel may go below 0, which is a
    // colour outside the SDR range that an HDR display can show. Yellows and browns are left out, such as dirt, sand
    // and the yellow of a colour filter. Reds, bright oranges, greens, blues and purples get it, such as car paint,
    // signs, the sky and foliage.
    float3 hdr = c * gain;
    float y = luma(hdr);
    hdr = y + (hdr - y) * (1.0 + saturation * saturation_weight(hdr, max(c.r, max(c.g, c.b))));
    return float4(hdr * paper, 1.0);
}
)";

typedef HRESULT(WINAPI *D3DCompileFn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR,
                                      UINT, UINT, ID3DBlob **, ID3DBlob **);

template <class T> void release(T *&p) {
    if (p) p->Release();
    p = nullptr;
}

struct Shared { // a texture of Direct3D 9 that Direct3D 11 reads
    IDirect3DTexture9 *tex9 = nullptr;
    IDirect3DSurface9 *surface9 = nullptr;
    IDirect3DQuery9 *done9 = nullptr; // whether the graphics card has finished the last copy into it
    HANDLE handle = nullptr;
    ID3D11Texture2D *tex11 = nullptr;
    ID3D11ShaderResourceView *view = nullptr;
};

/* While we show one frame, the graphics card draws the next one. If we showed the newest frame, the processor would
 * have to wait in every frame until the graphics card has finished it, and then the graphics card would wait for the
 * processor. So we copy into one of kFrames textures in turn and show the one from the frame before. */
const int kFrames = 2;

/* What App Recipes Recorder writes down: milliseconds that we waited for the graphics card, milliseconds in Present, the frames that we
 * showed, and the refreshes of the screen until the last one of them. */
struct Times { double waited = 0, presented = 0, frames = 0, refreshes = 0; };
Times g_times;

double milliseconds() {
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return (double)now.QuadPart * 1000 / (double)frequency.QuadPart;
}

extern "C" __declspec(dllexport) void __cdecl AppRecipes_Times(double *out) { std::memcpy(out, &g_times, sizeof g_times); }

void wait_for_copy(IDirect3DQuery9 *done) {
    if (!done) return;
    const double start = milliseconds();
    while (done->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE && milliseconds() - start < 1000) YieldProcessor();
    g_times.waited += milliseconds() - start;
}

/* A Direct3D 9 device that presents to the game window, with the texture it shares with Direct3D 11. In the menu
 * the game's own device presents; in the game Proper Shaders' upscaler bridge presents the upscaled frame from one of
 * its Direct3D 9Ex devices. */
struct Source {
    IDirect3DDevice9 *dev9 = nullptr;
    Shared frames[kFrames];
    unsigned copied = 0; // how many frames we have copied since the textures exist
    DWORD last_copy = 0; // when, in milliseconds
    UINT width = 0, height = 0;
    int frames_until_retry = 0;
    bool told_waiting = false;
    /* Those of the frame that we show now. */
    ID3D11Texture2D *shared11 = nullptr;
    ID3D11ShaderResourceView *shared_view = nullptr;
};

/* Everything we create: the Direct3D 11 side, the HDR swap chain, and one Source per presenting device. */
struct Output {
    bool failed = false;
    HWND window = nullptr;
    Source sources[4];
    Source *shown = nullptr;
    ID3D11Device *dev11 = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    IDXGISwapChain1 *chain = nullptr;
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    ID3D11SamplerState *sampler = nullptr;
    ID3D11Buffer *tone = nullptr;
    ID3D11PixelShader *ps_ratio = nullptr, *ps_fit = nullptr;
    ID3D11Texture2D *fit[2] = {};
    ID3D11RenderTargetView *fit_rtv[2] = {};
    ID3D11ShaderResourceView *fit_view[2] = {};
    int fit_current = 0;
    LARGE_INTEGER last_fit_time = {};
    ID3D11Texture2D *ratio = nullptr, *ratio_high = nullptr, *ratio_all = nullptr;
    ID3D11RenderTargetView *ratio_rtv = nullptr, *ratio_high_rtv = nullptr, *ratio_all_rtv = nullptr;
    ID3D11ShaderResourceView *ratio_view = nullptr, *ratio_high_view = nullptr, *ratio_all_view = nullptr;
    UINT ratio_mips = 0;
};
Output g_out;

void find_share_flag();
DWORD *share_flag_in(IDirect3DDevice9 *dev);
bool share_flag_found();
DWORD share_flag_value();

void release_shared(Shared &f) {
    release(f.done9);
    release(f.view);
    release(f.tex11);
    release(f.surface9);
    release(f.tex9);
    f.handle = nullptr;
}

void release_size_dependent(Source &s) {
    for (Shared &f : s.frames) release_shared(f);
    s.shared11 = nullptr;
    s.shared_view = nullptr;
    s.width = s.height = 0;
    s.copied = 0;
}

Source *source_for(IDirect3DDevice9 *dev, bool create) {
    for (Source &s : g_out.sources)
        if (s.dev9 == dev) return &s;
    if (!create) return nullptr;
    for (Source &s : g_out.sources)
        if (!s.dev9) {
            s.dev9 = dev;
            dev->AddRef();
            return &s;
        }
    return nullptr;
}

/* The window a device presents to: the one named in Present, else its swap chain's device window. */
HWND present_window(IDirect3DDevice9 *dev, HWND override) {
    if (override) return override;
    HWND window = nullptr;
    IDirect3DSwapChain9 *chain9 = nullptr;
    if (SUCCEEDED(dev->GetSwapChain(0, &chain9))) {
        D3DPRESENT_PARAMETERS pp;
        if (SUCCEEDED(chain9->GetPresentParameters(&pp))) window = pp.hDeviceWindow;
        chain9->Release();
    }
    if (!window) {
        D3DDEVICE_CREATION_PARAMETERS created = {};
        dev->GetCreationParameters(&created);
        window = created.hFocusWindow;
    }
    return window;
}

void fail(const char *what, HRESULT hr) {
    log_line("HDR output off: %s failed (0x%08lX). The game shows its frames through Direct3D 9.", what, (unsigned long)hr);
    g_out.failed = true;
}

/* The HDR swap chain on the game window: 16-bit float, scRGB. Created again when the HDR output is switched back on. */
bool create_swapchain() {
    IDXGIDevice *dxgi = nullptr;
    IDXGIAdapter *adapter = nullptr;
    IDXGIFactory2 *factory = nullptr;
    HRESULT hr = g_out.dev11->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi);
    if (SUCCEEDED(hr)) hr = dxgi->GetAdapter(&adapter);
    if (SUCCEEDED(hr)) hr = adapter->GetParent(__uuidof(IDXGIFactory2), (void **)&factory);
    release(adapter);
    release(dxgi);
    if (FAILED(hr)) return fail("finding the DXGI factory", hr), false;
    RECT client;
    GetClientRect(g_out.window, &client);
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width = client.right > 0 ? client.right : 1;
    desc.Height = client.bottom > 0 ? client.bottom : 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Scaling = DXGI_SCALING_STRETCH;
    hr = factory->CreateSwapChainForHwnd(g_out.dev11, g_out.window, &desc, nullptr, nullptr, &g_out.chain);
    if (SUCCEEDED(hr)) factory->MakeWindowAssociation(g_out.window, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    release(factory);
    if (FAILED(hr)) return fail("CreateSwapChainForHwnd", hr), false;
    IDXGISwapChain3 *chain3 = nullptr;
    if (SUCCEEDED(g_out.chain->QueryInterface(__uuidof(IDXGISwapChain3), (void **)&chain3))) {
        hr = chain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
        chain3->Release();
        if (FAILED(hr)) return fail("SetColorSpace1 (scRGB)", hr), false;
    }
    return true;
}

bool create_d3d11(IDirect3DDevice9 *dev9) {
    D3DDEVICE_CREATION_PARAMETERS created = {};
    dev9->GetCreationParameters(&created);
    IDirect3D9 *d3d9 = nullptr;
    dev9->GetDirect3D(&d3d9);
    D3DADAPTER_IDENTIFIER9 id = {};
    if (d3d9) d3d9->GetAdapterIdentifier(created.AdapterOrdinal, 0, &id);
    release(d3d9);

    IDXGIFactory2 *factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory2), (void **)&factory);
    if (FAILED(hr)) return fail("CreateDXGIFactory1", hr), false;
    IDXGIAdapter1 *adapter = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (desc.VendorId == id.VendorId && desc.DeviceId == id.DeviceId) break;
        release(adapter);
    }
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    hr = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
                           D3D11_SDK_VERSION, &g_out.dev11, nullptr, &g_out.ctx);
    release(adapter);
    if (FAILED(hr)) return release(factory), fail("D3D11CreateDevice", hr), false;

    release(factory);
    if (!create_swapchain()) return false;

    HMODULE compiler = LoadLibraryA("d3dcompiler_47.dll");
    D3DCompileFn compile = compiler ? (D3DCompileFn)(void *)GetProcAddress(compiler, "D3DCompile") : nullptr;
    if (!compile) return fail("loading D3DCompile from d3dcompiler_47.dll", E_FAIL), false;
    ID3DBlob *code = nullptr, *errors = nullptr;
    hr = compile(kShader, sizeof kShader - 1, "hdr", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &code, &errors);
    if (SUCCEEDED(hr)) hr = g_out.dev11->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_out.vs);
    release(code);
    if (SUCCEEDED(hr)) hr = compile(kShader, sizeof kShader - 1, "hdr", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &code, &errors);
    if (SUCCEEDED(hr)) hr = g_out.dev11->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_out.ps);
    release(code);
    if (SUCCEEDED(hr)) hr = compile(kShader, sizeof kShader - 1, "hdr", nullptr, nullptr, "ps_fit", "ps_5_0", 0, 0, &code, &errors);
    if (SUCCEEDED(hr)) hr = g_out.dev11->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_out.ps_fit);
    release(code);
    for (int i = 0; i < 2 && SUCCEEDED(hr); i++) {
        D3D11_TEXTURE2D_DESC fd = {};
        fd.Width = fd.Height = fd.MipLevels = fd.ArraySize = 1;
        fd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        fd.SampleDesc.Count = 1;
        fd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        const float zero[4] = {};
        D3D11_SUBRESOURCE_DATA init = {zero, 16, 16};
        hr = g_out.dev11->CreateTexture2D(&fd, &init, &g_out.fit[i]);
        if (SUCCEEDED(hr)) hr = g_out.dev11->CreateRenderTargetView(g_out.fit[i], nullptr, &g_out.fit_rtv[i]);
        if (SUCCEEDED(hr)) hr = g_out.dev11->CreateShaderResourceView(g_out.fit[i], nullptr, &g_out.fit_view[i]);
    }
    if (SUCCEEDED(hr)) hr = compile(kShader, sizeof kShader - 1, "hdr", nullptr, nullptr, "ps_ratio", "ps_5_0", 0, 0, &code, &errors);
    if (SUCCEEDED(hr)) hr = g_out.dev11->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_out.ps_ratio);
    release(code);
    if (SUCCEEDED(hr)) {
        D3D11_TEXTURE2D_DESC rd = {};
        rd.Width = 256;
        rd.Height = 128;
        rd.MipLevels = 0;
        rd.ArraySize = 1;
        rd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        rd.SampleDesc.Count = 1;
        rd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        rd.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        hr = g_out.dev11->CreateTexture2D(&rd, nullptr, &g_out.ratio);
        if (SUCCEEDED(hr)) hr = g_out.dev11->CreateRenderTargetView(g_out.ratio, nullptr, &g_out.ratio_rtv);
        if (SUCCEEDED(hr)) hr = g_out.dev11->CreateShaderResourceView(g_out.ratio, nullptr, &g_out.ratio_view);
        if (SUCCEEDED(hr)) hr = g_out.dev11->CreateTexture2D(&rd, nullptr, &g_out.ratio_high);
        if (SUCCEEDED(hr)) hr = g_out.dev11->CreateRenderTargetView(g_out.ratio_high, nullptr, &g_out.ratio_high_rtv);
        if (SUCCEEDED(hr)) hr = g_out.dev11->CreateShaderResourceView(g_out.ratio_high, nullptr, &g_out.ratio_high_view);
        if (SUCCEEDED(hr)) hr = g_out.dev11->CreateTexture2D(&rd, nullptr, &g_out.ratio_all);
        if (SUCCEEDED(hr)) hr = g_out.dev11->CreateRenderTargetView(g_out.ratio_all, nullptr, &g_out.ratio_all_rtv);
        if (SUCCEEDED(hr)) hr = g_out.dev11->CreateShaderResourceView(g_out.ratio_all, nullptr, &g_out.ratio_all_view);
        if (SUCCEEDED(hr)) {
            g_out.ratio->GetDesc(&rd);
            g_out.ratio_mips = rd.MipLevels;
        }
    }
    if (errors) log_line("Shader compiler: %s", (const char *)errors->GetBufferPointer());
    release(errors);
    if (FAILED(hr)) return fail("compiling the shaders", hr), false;

    D3D11_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX; // the ratios are read from the last mip level
    g_out.dev11->CreateSamplerState(&sampler, &g_out.sampler);
    D3D11_BUFFER_DESC buffer = {};
    buffer.ByteWidth = 48;
    buffer.Usage = D3D11_USAGE_DYNAMIC;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = g_out.dev11->CreateBuffer(&buffer, nullptr, &g_out.tone);
    if (FAILED(hr)) return fail("creating the constant buffer", hr), false;
    log_line("HDR output on: scRGB swap chain on the game window, paper white %.0f nits, peak %.0f nits.",
             g_settings.paper_white_nits, g_settings.peak_nits);
    return true;
}

bool ensure_size(Source &s, UINT width, UINT height) {
    if (s.width && s.width == width && s.height == height) return true;
    if (s.frames_until_retry > 0) return s.frames_until_retry--, false;
    release_size_dependent(s);
    HRESULT hr = S_OK;
    for (Shared &f : s.frames) {
        auto create = [&] { return s.dev9->CreateTexture(width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &f.tex9, &f.handle); };
        hr = create();
        if (hr == D3DERR_INVALIDCALL) {
            find_share_flag();
            DWORD *flag = share_flag_found() ? share_flag_in(s.dev9) : nullptr;
            if (flag) {
                DWORD before = *flag;
                *flag = share_flag_value();
                hr = create();
                *flag = before;
            }
        }
        if (FAILED(hr)) break;
    }
    if (hr == D3DERR_INVALIDCALL) {
        /* Texture sharing is not on for this device yet. */
        if (!s.told_waiting) log_line("Texture sharing is off on the game's device; trying again every 30 frames.");
        s.told_waiting = true;
        s.frames_until_retry = 30;
        return false;
    }
    if (FAILED(hr)) return fail("creating the shared Direct3D 9 texture", hr), false;
    if (s.told_waiting) log_line("Texture sharing is on.");
    s.told_waiting = false;
    if (!g_out.dev11 && !create_d3d11(s.dev9)) return false;
    for (Shared &f : s.frames) {
        s.dev9->CreateQuery(D3DQUERYTYPE_EVENT, &f.done9);
        f.tex9->GetSurfaceLevel(0, &f.surface9);
        hr = g_out.dev11->OpenSharedResource(f.handle, __uuidof(ID3D11Texture2D), (void **)&f.tex11);
        if (FAILED(hr)) return fail("opening the shared texture in Direct3D 11", hr), false;
        hr = g_out.dev11->CreateShaderResourceView(f.tex11, nullptr, &f.view);
        if (FAILED(hr)) return fail("creating the shader resource view", hr), false;
    }
    s.width = width;
    s.height = height;

    RECT client;
    GetClientRect(g_out.window, &client);
    DXGI_SWAP_CHAIN_DESC1 desc;
    g_out.chain->GetDesc1(&desc);
    if ((LONG)desc.Width != client.right || (LONG)desc.Height != client.bottom) {
        g_out.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        hr = g_out.chain->ResizeBuffers(0, client.right, client.bottom, DXGI_FORMAT_UNKNOWN, 0);
        if (FAILED(hr)) return fail("resizing the swap chain", hr), false;
    }
    return true;
}

/* Returns true when we showed the frame, so Direct3D 9 must not. */
/* Proper Shaders' 16-bit scene before tone mapping (its texture HdrSceneTex), copied at the start of the SimulateHDR
 * Composite pass into a texture shared with Direct3D 11. */
struct Scene {
    IDirect3DDevice9 *dev9 = nullptr;           // the game's device
    IDirect3DBaseTexture9 *proper = nullptr;    // HdrSceneTex as last bound, with a reference of ours
    Shared frames[kFrames]; // copy number n is in frames[n % kFrames]
    LONG first_copy = 0;    // the number of the first copy in these textures
    UINT width = 0, height = 0;
    volatile bool copied = false, failed = false;
    /* Those of the copy that we show now. */
    ID3D11Texture2D *tex11 = nullptr;
    ID3D11ShaderResourceView *view = nullptr;
    /* The last kSceneRing scenes. With Proper Shaders' upscaler on, the picture shown and the scene can be from different
     * frames; SceneOffset (or the align key) chooses which scene goes with the picture. */
    ID3D11Texture2D *ring[kSceneRing] = {};
    ID3D11ShaderResourceView *ring_view[kSceneRing] = {};
    volatile LONG copies = 0;
    LONG ringed = 0;
    volatile bool effects_ran = false; // Proper Shaders bound a texture since the last picture we showed
    LONG copies_shown = 0;
    int pictures_without_copy = 0;
    CRITICAL_SECTION lock;
};
Scene g_scene;

void release_scene_textures() {
    for (Shared &f : g_scene.frames) release_shared(f);
    g_scene.tex11 = nullptr;
    g_scene.view = nullptr;
    g_scene.copied = false;
    g_scene.width = g_scene.height = 0;
}

void release_scene9() {
    EnterCriticalSection(&g_scene.lock);
    release_scene_textures();
    release(g_scene.proper);
    LeaveCriticalSection(&g_scene.lock);
}

void set_scene_texture(IDirect3DBaseTexture9 *tex) {
    if (tex == g_scene.proper) return;
    EnterCriticalSection(&g_scene.lock);
    if (tex) tex->AddRef();
    release(g_scene.proper);
    g_scene.proper = tex;
    LeaveCriticalSection(&g_scene.lock);
}

/* Proper Shaders releases its scene texture when its features change, for example when SimulateHDR is switched off.
 * Then the only reference left is ours, and the scene we copied last is out of date. */
void drop_released_scene() {
    EnterCriticalSection(&g_scene.lock);
    if (g_scene.proper) {
        g_scene.proper->AddRef();
        if (g_scene.proper->Release() == 1) {
            log_line("Real HDR: Proper Shaders released its scene; using the expanded picture until there is a new one.");
            release_scene9();
        }
    }
    LeaveCriticalSection(&g_scene.lock);
}

/* Whether Proper Shaders draws the world and the Composite pass, where we copy the scene, does not run any more, as
 * with SimulateHDR off. In the menu and in a pause the last scene still belongs to the picture. */
bool scene_out_of_date() {
    const bool paused = *(volatile BYTE *)0xBA67A4 || *(volatile BYTE *)0xB7CB48 || *(volatile BYTE *)0xB7CB49;
    const LONG copies = g_scene.copies;
    if (copies != g_scene.copies_shown) g_scene.pictures_without_copy = 0;
    else if (g_scene.effects_ran && !paused && g_scene.pictures_without_copy < 1000) g_scene.pictures_without_copy++;
    g_scene.copies_shown = copies;
    g_scene.effects_ran = false;
    if (g_scene.pictures_without_copy == 30) log_line("Real HDR: Proper Shaders draws no HDR scene; using the expanded picture.");
    return g_scene.pictures_without_copy >= 30;
}

/* On the thread that runs the Composite pass. */
void copy_scene() {
    drop_released_scene();
    if (g_scene.failed || !g_scene.dev9 || !g_scene.proper || !g_settings.enabled || g_settings.mode != MODE_SCENE) return;
    EnterCriticalSection(&g_scene.lock);
    IDirect3DTexture9 *proper = nullptr;
    if (SUCCEEDED(g_scene.proper->QueryInterface(__uuidof(IDirect3DTexture9), (void **)&proper))) {
        D3DSURFACE_DESC d;
        proper->GetLevelDesc(0, &d);
        if (!g_scene.width || g_scene.width != d.Width || g_scene.height != d.Height) {
            release_scene_textures();
            find_share_flag();
            DWORD *flag = share_flag_found() ? share_flag_in(g_scene.dev9) : nullptr;
            DWORD before = flag ? *flag : 0;
            if (flag) *flag = share_flag_value();
            HRESULT hr = S_OK;
            for (Shared &f : g_scene.frames)
                if (SUCCEEDED(hr))
                    hr = g_scene.dev9->CreateTexture(d.Width, d.Height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F,
                                                      D3DPOOL_DEFAULT, &f.tex9, &f.handle);
            if (flag) *flag = before;
            if (FAILED(hr)) {
                log_line("Real HDR off: creating the shared scene texture failed (0x%08lX); using the expanded picture.", (unsigned long)hr);
                g_scene.failed = true;
            } else {
                for (Shared &f : g_scene.frames) {
                    f.tex9->GetSurfaceLevel(0, &f.surface9);
                    g_scene.dev9->CreateQuery(D3DQUERYTYPE_EVENT, &f.done9);
                }
                g_scene.first_copy = g_scene.copies + 1;
                g_scene.width = d.Width;
                g_scene.height = d.Height;
                log_line("Real HDR: copying Proper Shaders' scene, %ux%u, format %d.", d.Width, d.Height, (int)d.Format);
            }
        }
        IDirect3DSurface9 *src = nullptr;
        Shared &fresh = g_scene.frames[(g_scene.copies + 1) % kFrames];
        if (fresh.surface9 && SUCCEEDED(proper->GetSurfaceLevel(0, &src))) {
            if (SUCCEEDED(g_scene.dev9->StretchRect(src, nullptr, fresh.surface9, nullptr, D3DTEXF_NONE))) {
                if (fresh.done9) {
                    fresh.done9->Issue(D3DISSUE_END);
                    fresh.done9->GetData(nullptr, 0, D3DGETDATA_FLUSH);
                }
                g_scene.copied = true;
                InterlockedIncrement(&g_scene.copies);
            }
            src->Release();
        }
        proper->Release();
    }
    LeaveCriticalSection(&g_scene.lock);
}

/* On the thread that presents: the view of the scene that belongs to the picture that we show, the newest copy or the
 * one before. */
ID3D11ShaderResourceView *scene_view(bool newest) {
    drop_released_scene();
    if (scene_out_of_date() || !g_scene.copied || g_scene.failed) return nullptr;
    EnterCriticalSection(&g_scene.lock);
    ID3D11ShaderResourceView *view = nullptr;
    const LONG copies = newest || g_scene.copies <= g_scene.first_copy ? g_scene.copies : g_scene.copies - 1;
    Shared &f = g_scene.frames[copies % kFrames];
    wait_for_copy(f.done9);
    if (f.handle && !f.view) {
        release(f.tex11);
        if (FAILED(g_out.dev11->OpenSharedResource(f.handle, __uuidof(ID3D11Texture2D), (void **)&f.tex11)) ||
            FAILED(g_out.dev11->CreateShaderResourceView(f.tex11, nullptr, &f.view)))
            log_line("Real HDR: opening the scene texture in Direct3D 11 failed.");
    }
    g_scene.tex11 = f.tex11;
    g_scene.view = f.view;
    view = g_scene.view;
    const int delay = g_settings.scene_offset > 0 ? g_settings.scene_offset : 0;
    if (view) {
        const int slots = kSceneRing;
        D3D11_TEXTURE2D_DESC d;
        g_scene.tex11->GetDesc(&d);
        D3D11_TEXTURE2D_DESC rd = {};
        if (g_scene.ring[0]) g_scene.ring[0]->GetDesc(&rd);
        if (!g_scene.ring[0] || rd.Width != d.Width || rd.Height != d.Height) {
            for (int i = 0; i < kSceneRing; i++) {
                release(g_scene.ring_view[i]);
                release(g_scene.ring[i]);
            }
            d.MiscFlags = 0;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            for (int i = 0; i < slots; i++)
                if (FAILED(g_out.dev11->CreateTexture2D(&d, nullptr, &g_scene.ring[i])) ||
                    FAILED(g_out.dev11->CreateShaderResourceView(g_scene.ring[i], nullptr, &g_scene.ring_view[i])))
                    break;
        }
        if (g_scene.ring_view[slots - 1]) {
            if (copies != g_scene.ringed) {
                g_scene.ringed = copies;
                g_out.ctx->CopyResource(g_scene.ring[copies % slots], g_scene.tex11);
            }
            /* The slot written delay copies ago. */
            if (delay > 0) view = g_scene.ring_view[(copies - delay + slots * 4) % slots];
        }
    }
    LeaveCriticalSection(&g_scene.lock);
    return view;
}

float filter_lights();

float half_to_float(unsigned short h) {
    unsigned sign = (h >> 15) & 1, exp = (h >> 10) & 31, mant = h & 1023;
    float v = exp == 0 ? std::ldexp((float)mant, -24) : exp == 31 ? 65504.0f : std::ldexp((float)(mant | 1024), (int)exp - 25);
    return sign ? -v : v;
}

/* For the first frames we show, the log gets the windows and the centre pixel at each step, to find where a
 * picture goes missing. */
void report(int frame, Source &src, IDirect3DSurface9 *back, HWND override) {
    IDirect3DDevice9 *dev9 = src.dev9;
    D3DDEVICE_CREATION_PARAMETERS created = {};
    dev9->GetCreationParameters(&created);
    HWND device_window = nullptr;
    IDirect3DSwapChain9 *chain9 = nullptr;
    if (SUCCEEDED(dev9->GetSwapChain(0, &chain9))) {
        D3DPRESENT_PARAMETERS pp;
        if (SUCCEEDED(chain9->GetPresentParameters(&pp))) device_window = pp.hDeviceWindow;
        chain9->Release();
    }
    RECT r = {};
    GetClientRect(g_out.window, &r);
    log_line("Frame %d from device %p: focus window %p, device window %p, Present window %p; we show in %p (%ldx%ld, %s).", frame, (void *)dev9,
             (void *)created.hFocusWindow, (void *)device_window, (void *)override, (void *)g_out.window, r.right,
             r.bottom, IsWindowVisible(g_out.window) ? "visible" : "hidden");

    unsigned long pixel9 = 0;
    D3DSURFACE_DESC bd;
    back->GetDesc(&bd);
    IDirect3DSurface9 *one = nullptr, *sys = nullptr;
    RECT centre = {(LONG)bd.Width / 2, (LONG)bd.Height / 2, (LONG)bd.Width / 2 + 1, (LONG)bd.Height / 2 + 1};
    if (SUCCEEDED(dev9->CreateRenderTarget(1, 1, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &one, nullptr)) &&
        SUCCEEDED(dev9->CreateOffscreenPlainSurface(1, 1, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
        SUCCEEDED(dev9->StretchRect(back, &centre, one, nullptr, D3DTEXF_NONE)) && SUCCEEDED(dev9->GetRenderTargetData(one, sys))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            pixel9 = *(unsigned long *)lr.pBits;
            sys->UnlockRect();
        }
    }
    release(one);
    release(sys);

    unsigned long pixel11 = 0;
    float out[4] = {};
    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width = sd.Height = 1;
    sd.MipLevels = sd.ArraySize = 1;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    D3D11_BOX box = {(UINT)centre.left, (UINT)centre.top, 0, (UINT)centre.right, (UINT)centre.bottom, 1};
    ID3D11Texture2D *staging = nullptr;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (SUCCEEDED(g_out.dev11->CreateTexture2D(&sd, nullptr, &staging))) {
        g_out.ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, src.shared11, 0, &box);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(g_out.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
            pixel11 = *(unsigned long *)m.pData;
            g_out.ctx->Unmap(staging, 0);
        }
    }
    release(staging);
    ID3D11Texture2D *target = nullptr;
    sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (SUCCEEDED(g_out.chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&target)) &&
        SUCCEEDED(g_out.dev11->CreateTexture2D(&sd, nullptr, &staging))) {
        D3D11_TEXTURE2D_DESC td;
        target->GetDesc(&td);
        D3D11_BOX tbox = {td.Width / 2, td.Height / 2, 0, td.Width / 2 + 1, td.Height / 2 + 1, 1};
        g_out.ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, target, 0, &tbox);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(g_out.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
            const unsigned short *h = (const unsigned short *)m.pData;
            for (int i = 0; i < 4; i++) out[i] = half_to_float(h[i]);
            g_out.ctx->Unmap(staging, 0);
        }
    }
    release(staging);
    release(target);
    if (g_scene.view && g_out.ratio) {
        float k[4] = {}, sc[4] = {};
        D3D11_TEXTURE2D_DESC kd = sd;
        kd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        UINT last = g_out.ratio_mips - 1;
        float kh[4] = {};
        for (int t = 0; t < 2; t++)
            if (SUCCEEDED(g_out.dev11->CreateTexture2D(&kd, nullptr, &staging))) {
                g_out.ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, t ? g_out.ratio_high : g_out.ratio, last, nullptr);
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(g_out.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
                    std::memcpy(t ? kh : k, m.pData, sizeof k);
                    g_out.ctx->Unmap(staging, 0);
                }
                release(staging);
            }
        float p = 1.0f;
        if (k[2] > 0 && kh[2] > 0 && kh[1] / kh[2] - k[1] / k[2] > 0.1f)
            p = (kh[0] / kh[2] - k[0] / k[2]) / (kh[1] / kh[2] - k[1] / k[2]);
        kd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (SUCCEEDED(g_out.dev11->CreateTexture2D(&kd, nullptr, &staging))) {
            D3D11_BOX sbox = {g_scene.width / 2, g_scene.height / 2, 0, g_scene.width / 2 + 1, g_scene.height / 2 + 1, 1};
            g_out.ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, g_scene.tex11, 0, &sbox);
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(g_out.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
                const unsigned short *h = (const unsigned short *)m.pData;
                for (int i = 0; i < 4; i++) sc[i] = half_to_float(h[i]);
                g_out.ctx->Unmap(staging, 0);
            }
            release(staging);
        }
        log_line("Frame %d: real HDR: curve exponent %.3f; midtones share %.3f (log picture %.3f, log scene %.3f), "
                 "bright areas share %.4f (log picture %.3f, log scene %.3f); scene centre %.3f %.3f %.3f; scatter %.4f; HDR lights %.2f, share %.4f.",
                 frame, p, k[2], k[2] > 0 ? k[0] / k[2] : 0.0f, k[2] > 0 ? k[1] / k[2] : 0.0f, kh[2],
                 kh[2] > 0 ? kh[0] / kh[2] : 0.0f, kh[2] > 0 ? kh[1] / kh[2] : 0.0f, sc[0], sc[1], sc[2],
                 k[2] > 0 ? std::sqrt(std::max(0.0f, k[3] / k[2] - (k[0] - k[1]) / k[2] * ((k[0] - k[1]) / k[2]))) : 0.0f,
                 filter_lights(), kh[3]);
    }
    log_line("Frame %d: back buffer %ux%u format %d, centre %08lX; shared texture centre %08lX; HDR output centre %.3f %.3f %.3f.",
             frame, bd.Width, bd.Height, (int)bd.Format, pixel9, pixel11, out[0], out[1], out[2]);
}

namespace probe {
extern DWORD log_from;
}


/* With [Test] LogBrightness = 1, write one line per frame to AppRecipes.HdrOutput.brightness.csv: the time, the
 * game clock, the player position, the geometric mean brightness of the finished picture and of Proper Shaders'
 * scene, our fitted curve (log c, p), the share of midtones and bright areas, and the time cycle and weather values
 * that Proper Shaders' colour filter and radiosity glow follow. A step in the scene comes from the lighting; a step only in the picture comes from the exposure
 * and colour filter. The values are read back three frames later, so reading never stalls the frame. */

void log_brightness() {
    const int kRing = 4;
    static ID3D11Texture2D *all[kRing] = {}, *fit[kRing] = {}, *mid[kRing] = {}, *high[kRing] = {};
    static bool filled[kRing] = {};
    static int next = 0;
    static FILE *csv = nullptr;
    static LARGE_INTEGER start;
    if (!csv) {
        /* In the game folder: ModLoader does not allow new files in the folders of mods. */
        csv = std::fopen("AppRecipes.HdrOutput.brightness.csv", "w");
        if (!csv) {
            static bool told = false;
            if (!told) log_line("Brightness log: could not create AppRecipes.HdrOutput.brightness.csv in the game folder.");
            told = true;
            return;
        }
        std::fprintf(csv, "seconds,game_time,x,y,z,picture,scene,fit_log_c,fit_p,mid_share,bright_share,"
                          "postfx1_r,postfx1_g,postfx1_b,postfx1_a,postfx2_r,postfx2_g,postfx2_b,postfx2_a,"
                          "radiosity_limit,ambient_r,ambient_g,ambient_b,illumination,extra_colour_on,"
                          "weather_old,weather_new,weather_blend\n");
        QueryPerformanceCounter(&start);
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = d.Height = d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (int i = 0; i < kRing; i++) {
            g_out.dev11->CreateTexture2D(&d, nullptr, &all[i]);
            g_out.dev11->CreateTexture2D(&d, nullptr, &fit[i]);
            g_out.dev11->CreateTexture2D(&d, nullptr, &mid[i]);
            g_out.dev11->CreateTexture2D(&d, nullptr, &high[i]);
        }
    }
    if (!all[next] || !fit[next] || !mid[next] || !high[next]) return;
    g_out.ctx->CopySubresourceRegion(all[next], 0, 0, 0, 0, g_out.ratio_all, g_out.ratio_mips - 1, nullptr);
    g_out.ctx->CopySubresourceRegion(fit[next], 0, 0, 0, 0, g_out.fit[g_out.fit_current], 0, nullptr);
    g_out.ctx->CopySubresourceRegion(mid[next], 0, 0, 0, 0, g_out.ratio, g_out.ratio_mips - 1, nullptr);
    g_out.ctx->CopySubresourceRegion(high[next], 0, 0, 0, 0, g_out.ratio_high, g_out.ratio_mips - 1, nullptr);
    filled[next] = true;
    next = (next + 1) % kRing;
    if (!filled[next]) return;
    float va[4], vf[4], vm[4], vh[4];
    ID3D11Texture2D *sources[4] = {all[next], fit[next], mid[next], high[next]};
    float *values[4] = {va, vf, vm, vh};
    for (int i = 0; i < 4; i++) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(g_out.ctx->Map(sources[i], 0, D3D11_MAP_READ, 0, &m))) return;
        std::memcpy(values[i], m.pData, 4 * sizeof(float));
        g_out.ctx->Unmap(sources[i], 0);
    }
    /* CClock::ms_nGameClockHours and ms_nGameClockMinutes of GTA SA 1.0 US. */
    const uintptr_t clock_minutes = 0xB70152, clock_hours = 0xB70153;
    int hours = -1, minutes = -1;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery((const void *)clock_minutes, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
        hours = *(volatile unsigned char *)clock_hours;
        minutes = *(volatile unsigned char *)clock_minutes;
    }
    /* The player's position: the matrix of the player ped (FindPlayerPed's pointer), translation at +0x30. */
    float pos[3] = {0, 0, 0};
    const uintptr_t player_ped = 0xB6F5F0;
    if (hours >= 0) {
        uintptr_t ped = *(volatile uintptr_t *)player_ped;
        if (ped && VirtualQuery((const void *)ped, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
            uintptr_t matrix = *(volatile uintptr_t *)(ped + 0x14);
            if (matrix && VirtualQuery((const void *)matrix, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT)
                std::memcpy(pos, (const void *)(matrix + 0x30), sizeof pos);
        }
    }
    /* The time cycle's current values (CTimeCycle::m_CurrentColours, a CColourSet) and the weather (CWeather), which
     * Proper Shaders' colour filter and radiosity glow follow. */
    struct {
        float ambient[3];
        float postfx1[4], postfx2[4];
        int radiosity_limit;
        float illumination;
        unsigned extra_colour_on;
        short weather_old, weather_new;
        float weather_blend;
    } tc = {};
    const uintptr_t current_colours = 0xB7C4A0, extra_colour_on = 0xB7C484;
    const uintptr_t weather_old = 0xC81320, weather_new = 0xC8131C, weather_blend = 0xC8130C;
    if (hours >= 0) {
        std::memcpy(tc.ambient, (const void *)(current_colours + 0x00), sizeof tc.ambient);
        std::memcpy(tc.postfx1, (const void *)(current_colours + 0x78), sizeof tc.postfx1);
        std::memcpy(tc.postfx2, (const void *)(current_colours + 0x88), sizeof tc.postfx2);
        tc.radiosity_limit = *(volatile int *)(current_colours + 0x9C);
        tc.illumination = *(volatile float *)(current_colours + 0xA4);
        tc.extra_colour_on = *(volatile unsigned *)extra_colour_on;
        tc.weather_old = *(volatile short *)weather_old;
        tc.weather_new = *(volatile short *)weather_new;
        tc.weather_blend = *(volatile float *)weather_blend;
    }
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    double seconds = (double)(now.QuadPart - start.QuadPart) / frequency.QuadPart;
    double w = va[2] > 0 ? va[2] : 1;
    std::fprintf(csv,
                 "%.3f,%02d:%02d,%.1f,%.1f,%.1f,%.5f,%.5f,%.4f,%.4f,%.4f,%.5f,"
                 "%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%d,%.4f,%.4f,%.4f,%.3f,%u,%d,%d,%.3f\n",
                 seconds, hours, minutes, pos[0], pos[1], pos[2], std::exp(va[0] / w), std::exp(va[1] / w), vf[0], vf[1],
                 vm[2], vh[2], tc.postfx1[0], tc.postfx1[1], tc.postfx1[2], tc.postfx1[3], tc.postfx2[0], tc.postfx2[1],
                 tc.postfx2[2], tc.postfx2[3], tc.radiosity_limit, tc.ambient[0], tc.ambient[1], tc.ambient[2],
                 tc.illumination, tc.extra_colour_on, tc.weather_old, tc.weather_new, tc.weather_blend);
    static int lines = 0;
    if (++lines % 60 == 0) std::fflush(csv);
}

/* How far lights at night rise with the colour filter style in use: 0 by day and with every style but the "HDR lights"
 * ones. AppRecipes.ProperShadersFilters.asi exports it, and without that add-on it is 0. */
float filter_lights() {
    typedef float(__cdecl * HdrLights)();
    static HdrLights get = nullptr;
    static int wait = 0;
    if (!get && wait-- <= 0) {
        wait = 300;
        if (HMODULE filters = GetModuleHandleA("AppRecipes.ProperShadersFilters.asi"))
            get = (HdrLights)(void *)GetProcAddress(filters, "AppRecipesHdrLights");
    }
    return get ? get() : 0.0f;
}

/* How much Explosion Shockwave distorts the picture, 0 to 1. The mod bends and blurs the finished picture near an
 * explosion, after we copied the scene, so highlights from the scene would show at their undistorted places. We read the
 * list of waves in the mod, at offsets that are only valid for version 1.2, which we recognise by its PE header. */
float picture_distortion() {
    const DWORD kTimeStamp = 0x6B2F36C0, kImageSize = 0xEF000;
    const int kWaves = 16, kWaveSize = 0x74;
    static const unsigned char *mod = nullptr;
    static int wait = 0;
    if (!mod) {
        if (wait-- > 0) return 0.0f;
        wait = 300;
        const unsigned char *module = (const unsigned char *)GetModuleHandleA("ExplosionesPro.asi");
        if (!module) return 0.0f;
        const IMAGE_NT_HEADERS32 *nt = (const IMAGE_NT_HEADERS32 *)(module + ((const IMAGE_DOS_HEADER *)module)->e_lfanew);
        if (nt->FileHeader.TimeDateStamp != kTimeStamp || nt->OptionalHeader.SizeOfImage != kImageSize) {
            wait = 1 << 30;
            log_line("Explosion Shockwave: not the version we know, so highlights can show doubled during a wave.");
            return 0.0f;
        }
        mod = module;
        log_line("Explosion Shockwave found: highlights come from the picture during a wave.");
    }
    if (!*(const int *)(mod + 0x1208C)) return 0.0f; // the mod is switched off
    const unsigned now = *(const unsigned *)(mod + 0x125A0);
    float most = 0.0f;
    for (int i = 0; i < kWaves; i++) {
        const unsigned char *wave = mod + 0x49780 + i * kWaveSize;
        if (!wave[0x10]) continue;
        const float strength = *(const float *)(wave + 0x14);
        const float life = *(const int *)(wave + 0x2C) / 100.0f * 1800.0f; // milliseconds
        const float age = (float)(now - *(const unsigned *)(wave + 0x0C));
        if (age >= life) continue;
        /* All of it for the first half of the wave, then less, because the distortion weakens too. */
        most = std::max(most, std::min(strength / 0.15f, 1.0f) * std::min((1.0f - age / life) * 2.0f, 1.0f));
    }
    return most;
}

/* Draws the HDR output of source s into the swap chain's buffer, with the highlights from the scene (mode 1) or by
 * expanding the SDR picture (mode 0). With measure false, the ratios measured for this frame are used again. */
bool draw_output(Source &s, ID3D11ShaderResourceView *scene, int mode, bool measure = true, ID3D11ShaderResourceView *frame = nullptr) {
    if (!frame) frame = s.shared_view;
    ID3D11Texture2D *target = nullptr;
    HRESULT hr = g_out.chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&target);
    if (FAILED(hr)) return fail("getting the swap chain buffer", hr), false;
    ID3D11RenderTargetView *rtv = nullptr;
    hr = g_out.dev11->CreateRenderTargetView(target, nullptr, &rtv);
    D3D11_TEXTURE2D_DESC td;
    target->GetDesc(&td);
    target->Release();
    if (FAILED(hr)) return fail("creating the render target view", hr), false;

    /* We keep the last fit during a wave, because its flash would change the fit. */
    const float distorted = mode == MODE_SCENE ? picture_distortion() : 0.0f;
    const bool new_frame = measure;
    if (distorted > 0.0f) measure = false;
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (SUCCEEDED(g_out.ctx->Map(g_out.tone, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        float *tone = (float *)mapped.pData;
        tone[0] = g_settings.paper_white_nits / 80.0f;
        tone[1] = g_settings.peak_nits / 80.0f;
        tone[2] = g_settings.highlight_power;
        tone[3] = scene ? 1.0f : 0.0f;
        tone[4] = (float)(g_out.ratio_mips ? g_out.ratio_mips - 1 : 0);
        tone[5] = (float)mode;
        /* How much of a new fit to take this frame: a time constant of half a second, whatever the frame rate. */
        LARGE_INTEGER now, frequency;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&frequency);
        double seconds = g_out.last_fit_time.QuadPart ? (double)(now.QuadPart - g_out.last_fit_time.QuadPart) / frequency.QuadPart : 1.0;
        if (new_frame) g_out.last_fit_time = now;
        tone[6] = (float)(1.0 - std::exp(-std::min(seconds, 1.0) / 0.5));
        tone[7] = g_settings.saturation;
        tone[8] = filter_lights();
        tone[9] = distorted;
        tone[10] = tone[11] = 0.0f;
        g_out.ctx->Unmap(g_out.tone, 0);
    }
    g_out.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_out.ctx->IASetInputLayout(nullptr);
    g_out.ctx->VSSetShader(g_out.vs, nullptr, 0);
    g_out.ctx->PSSetSamplers(0, 1, &g_out.sampler);
    g_out.ctx->PSSetConstantBuffers(0, 1, &g_out.tone);
    if (scene && measure && mode == 1) {
        /* The ratios of the finished picture to the scene, averaged down to one pixel. */
        D3D11_VIEWPORT rvp = {0, 0, 256, 128, 0, 1};
        ID3D11ShaderResourceView *inputs[5] = {frame, scene, nullptr, nullptr, g_out.fit_view[g_out.fit_current]};
        ID3D11RenderTargetView *targets[3] = {g_out.ratio_rtv, g_out.ratio_high_rtv, g_out.ratio_all_rtv};
        g_out.ctx->OMSetRenderTargets(3, targets, nullptr);
        g_out.ctx->RSSetViewports(1, &rvp);
        g_out.ctx->PSSetShader(g_out.ps_ratio, nullptr, 0);
        g_out.ctx->PSSetShaderResources(0, 5, inputs);
        g_out.ctx->Draw(3, 0);
        g_out.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        g_out.ctx->GenerateMips(g_out.ratio_view);
        g_out.ctx->GenerateMips(g_out.ratio_high_view);
        if (g_settings.log_brightness) g_out.ctx->GenerateMips(g_out.ratio_all_view);
        /* Blend the new fit into the last one: read fit[current], write fit[other], then swap. */
        int other = 1 - g_out.fit_current;
        D3D11_VIEWPORT fvp = {0, 0, 1, 1, 0, 1};
        ID3D11ShaderResourceView *fit_inputs[5] = {nullptr, nullptr, g_out.ratio_view, g_out.ratio_high_view, g_out.fit_view[g_out.fit_current]};
        g_out.ctx->OMSetRenderTargets(1, &g_out.fit_rtv[other], nullptr);
        g_out.ctx->RSSetViewports(1, &fvp);
        g_out.ctx->PSSetShader(g_out.ps_fit, nullptr, 0);
        g_out.ctx->PSSetShaderResources(0, 5, fit_inputs);
        g_out.ctx->Draw(3, 0);
        g_out.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        ID3D11ShaderResourceView *none5[5] = {};
        g_out.ctx->PSSetShaderResources(0, 5, none5);
        g_out.fit_current = other;
        if (g_settings.log_brightness) log_brightness();
    }
    D3D11_VIEWPORT vp = {0, 0, (float)td.Width, (float)td.Height, 0, 1};
    g_out.ctx->OMSetRenderTargets(1, &rtv, nullptr);
    g_out.ctx->RSSetViewports(1, &vp);
    g_out.ctx->PSSetShader(g_out.ps, nullptr, 0);
    ID3D11ShaderResourceView *inputs[5] = {frame, scene, scene ? g_out.ratio_view : nullptr,
                                            scene ? g_out.ratio_high_view : nullptr, g_out.fit_view[g_out.fit_current]};
    g_out.ctx->PSSetShaderResources(0, 5, inputs);
    g_out.ctx->Draw(3, 0);
    ID3D11ShaderResourceView *none[5] = {};
    g_out.ctx->PSSetShaderResources(0, 5, none);
    rtv->Release();
    return true;
}

namespace test {
void after_frame();
void before_present(Source &s, IDirect3DSurface9 *back, HWND override);
}
extern DWORD g_last_frame_tick;

/* The toggle key cycles: highlights from the scene, stretched picture, off. The key saves the mode in the ini. Off shows the finished SDR picture
 * unchanged at paper white, with no scene copy and no measuring pass. (Handing the window back to Direct3D 9 left the
 * picture frozen: once a flip swap chain was on the window, Direct3D 9's frames no longer reached the screen.) The
 * game's help box says what is on. */
void tell(const char *text) {
    static const unsigned char kSetHelpMessageStart[] = {0xa0, 0xc0, 0xae, 0xba, 0x00, 0x84, 0xc0};
    static char message[96];
    log_line("%s", text);
    const uintptr_t set_help_message = 0x588BE0, game_state = 0xC8D4C0, game_state_idle = 9;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((const void *)game_state, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return; // not the game
    if (*(volatile int *)game_state != (int)game_state_idle || GetCurrentThreadId() != g_main_thread) return;
    if (std::memcmp((const void *)set_help_message, kSetHelpMessageStart, sizeof kSetHelpMessageStart) != 0) return;
    std::snprintf(message, sizeof message, "%s", text);
    ((void(__cdecl *)(const char *, bool, bool, bool))set_help_message)(message, true, false, false);
}

void toggle() {
    if (g_settings.mode == MODE_OFF) {
        g_settings.mode = MODE_SCENE;
        tell("HDR: real, from the scene");
    } else if (g_settings.mode == MODE_SCENE) {
        g_settings.mode = MODE_STRETCH;
        tell("HDR: stretched");
    } else {
        g_settings.mode = MODE_OFF;
        tell("HDR: off, the picture as without HDR");
    }
}

void check_align_key() {
    static bool was_down = false;
    bool down = (GetAsyncKeyState(g_settings.align_key) & 0x8000) != 0;
    if (down == was_down) return;
    was_down = down;
    if (!down || !g_out.window || GetForegroundWindow() != GetAncestor(g_out.window, GA_ROOT)) return;
    const int lowest = -(kPictureRing - 1), highest = kSceneRing - 1, count = highest - lowest + 1;
    int step = (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? -1 : 1;
    g_settings.scene_offset = lowest + ((g_settings.scene_offset - lowest + step + count) % count);
    char text[96];
    if (g_settings.scene_offset == 0) std::snprintf(text, sizeof text, "HDR alignment 0: picture and scene of the same frame");
    else if (g_settings.scene_offset > 0)
        std::snprintf(text, sizeof text, "HDR alignment %d: scene %d frame%s older", g_settings.scene_offset, g_settings.scene_offset,
                      g_settings.scene_offset > 1 ? "s" : "");
    else
        std::snprintf(text, sizeof text, "HDR alignment %d: picture %d frame%s older", g_settings.scene_offset, -g_settings.scene_offset,
                      g_settings.scene_offset < -1 ? "s" : "");
    tell(text);
}

/* The saturation key steps through 0, 10, 20, 30 and 50 %, and saves the value in the ini. */
void check_saturation_key() {
    static bool was_down = false;
    static const float kSteps[] = {0.0f, 0.1f, 0.2f, 0.3f, 0.5f};
    bool down = (GetAsyncKeyState(g_settings.saturation_key) & 0x8000) != 0;
    if (down == was_down) return;
    was_down = down;
    if (!down || !g_out.window || GetForegroundWindow() != GetAncestor(g_out.window, GA_ROOT)) return;
    int next = 0;
    while (next < 5 && kSteps[next] <= g_settings.saturation + 1e-3f) next++;
    g_settings.saturation = kSteps[next < 5 ? next : 0];
    char text[96];
    std::snprintf(text, sizeof text, "%.2f", g_settings.saturation);
    WritePrivateProfileStringA("HDR", "Saturation", text, g_ini);
    std::snprintf(text, sizeof text, "HDR saturation %.0f%%", g_settings.saturation * 100);
    tell(text);
}

void check_toggle_key() {
    check_align_key();
    check_saturation_key();
    static bool was_down = false;
    static int frames = 0;
    if (g_settings.test_toggle_every_frames > 0 && ++frames % g_settings.test_toggle_every_frames == 0) return toggle();
    bool down = (GetAsyncKeyState(g_settings.toggle_key) & 0x8000) != 0;
    if (down == was_down) return;
    was_down = down;
    if (down && g_out.window && GetForegroundWindow() == GetAncestor(g_out.window, GA_ROOT)) {
        toggle();
        const char text[] = {(char)('0' + g_settings.mode), 0};
        WritePrivateProfileStringA("HDR", "Mode", text, g_ini);
    }
}

bool show_frame(IDirect3DDevice9 *dev9, HWND override) {
    if (g_out.failed || !g_settings.enabled) return false;
    check_toggle_key();
    HWND window = present_window(dev9, override);
    if (!g_out.window) {
        /* The game window: the first visible window a device presents to. */
        if (!window || !IsWindowVisible(window)) return false;
        g_out.window = window;
    }
    if (window != g_out.window) return false;
    Source *src = source_for(dev9, true);
    if (!src) return false;
    if (src != g_out.shown) {
        log_line("Showing frames from device %p.", (void *)dev9);
        g_out.shown = src;
    }
    Source &s = *src;
    IDirect3DSurface9 *back = nullptr;
    HRESULT hr = dev9->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back);
    if (FAILED(hr)) return fail("GetBackBuffer", hr), false;
    D3DSURFACE_DESC bd;
    back->GetDesc(&bd);
    if (!ensure_size(s, bd.Width, bd.Height)) return back->Release(), false;
    /* After a pause of the game or of this device, the frame before is an old one, so we show the new one. */
    const DWORD now = GetTickCount();
    const bool newest = g_settings.wait_for_frame || !s.copied || now - s.last_copy > 250;
    s.last_copy = now;
    Shared &fresh = s.frames[s.copied % kFrames];
    Shared &shown = newest ? fresh : s.frames[(s.copied - 1) % kFrames];
    s.copied++;
    hr = dev9->StretchRect(back, nullptr, fresh.surface9, nullptr, D3DTEXF_NONE);
    static int frame = 0;
    frame++;
    bool reporting = g_settings.status_report && (frame == 1 || frame == 60 || frame % 1200 == 0);
    if (FAILED(hr)) return back->Release(), fail("StretchRect into the shared texture", hr), false;
    if (fresh.done9) fresh.done9->Issue(D3DISSUE_END);
    if (g_settings.scene_copy_at_present && g_settings.mode == MODE_SCENE) copy_scene();
    if (fresh.done9) fresh.done9->GetData(nullptr, 0, D3DGETDATA_FLUSH); // the graphics card starts with it now
    wait_for_copy(shown.done9);
    s.shared11 = shown.tex11;
    s.shared_view = shown.view;
    ID3D11ShaderResourceView *scene = g_out.ratio_view && g_settings.mode == MODE_SCENE ? scene_view(newest) : nullptr;
    if (!scene && g_settings.debug_fake_scene) scene = s.shared_view;
    /* With a negative SceneOffset the picture is older than the scene: we show an older picture with the current
     * scene. The last kPictureRing pictures are kept for that. */
    ID3D11ShaderResourceView *frame_view = s.shared_view;
    if (g_settings.mode == MODE_SCENE && scene && s.shared11) {
        static ID3D11Texture2D *pictures[kPictureRing] = {};
        static ID3D11ShaderResourceView *picture_views[kPictureRing] = {};
        static unsigned written = 0;
        D3D11_TEXTURE2D_DESC d, pd = {};
        s.shared11->GetDesc(&d);
        if (pictures[0]) pictures[0]->GetDesc(&pd);
        if (!pictures[0] || pd.Width != d.Width || pd.Height != d.Height) {
            for (int i = 0; i < kPictureRing; i++) release(picture_views[i]), release(pictures[i]);
            d.MiscFlags = 0;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            for (int i = 0; i < kPictureRing; i++)
                if (SUCCEEDED(g_out.dev11->CreateTexture2D(&d, nullptr, &pictures[i]))) {
                    g_out.dev11->CreateShaderResourceView(pictures[i], nullptr, &picture_views[i]);
                    g_out.ctx->CopyResource(pictures[i], s.shared11);
                }
        }
        if (picture_views[kPictureRing - 1]) {
            written++;
            g_out.ctx->CopyResource(pictures[written % kPictureRing], s.shared11);
            if (g_settings.scene_offset < 0)
                frame_view = picture_views[(written + kPictureRing * 4 + g_settings.scene_offset) % kPictureRing];
        }
    }
    if (!draw_output(s, scene, g_settings.mode, true, frame_view)) return back->Release(), false;
    if (reporting) report(frame, s, back, override);
    if (g_settings.test_exit_after_seconds > 0) test::before_present(s, back, override);
    const double before = milliseconds();
    hr = g_out.chain->Present(0, 0);
    g_times.presented += milliseconds() - before;
    g_times.frames++;
    DXGI_FRAME_STATISTICS statistics;
    if (SUCCEEDED(g_out.chain->GetFrameStatistics(&statistics))) g_times.refreshes = statistics.SyncRefreshCount;
    if (FAILED(hr)) return back->Release(), fail("Present of the swap chain", hr), false;
    g_last_frame_tick = GetTickCount();
    if (g_settings.test_start_new_game || g_settings.test_exit_after_seconds > 0) test::after_frame();
    back->Release();
    return true;
}

/* Test mode, for automated runs: start a new game from the main menu, and close the game a set time later, after
 * writing the report and a picture of the HDR output. Addresses are GTA San Andreas 1.0 US. */
namespace test {
const uintptr_t kMenuManager = 0xBA6748;           // FrontEndMenuManager
const uintptr_t kMenuActive = kMenuManager + 0x5C; // CMenuManager::m_bMenuActive
const uintptr_t kMissionPackGame = 0xB72910;       // CGame::bMissionPackGame
const uintptr_t kGameState = 0xC8D4C0;             // gGameState
enum { STATE_PLAYING_LOGO = 2, STATE_TITLE = 3, STATE_PLAYING_INTRO = 4, STATE_FRONTEND_LOADING = 5 };
const uintptr_t kDoSettingsBeforeStartingAGame = 0x573330;
const unsigned char kDoSettingsStart[] = {0x56, 0x8b, 0xf1, 0x57, 0x33, 0xc0, 0xb9, 0x0e, 0x00, 0x00, 0x00, 0xbf, 0x58, 0x8e, 0xb7, 0x00};

int menu_frames = 0;
DWORD started_at = 0;
bool exiting = false;

/* Write the HDR output, shrunk to a quarter, as a 24-bit BMP, with white_nits as 255. */
void save_picture(const char *path, float white_nits) {
    ID3D11Texture2D *target = nullptr, *staging = nullptr;
    HRESULT hr = g_out.chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&target);
    if (FAILED(hr)) return log_line("Test: GetBuffer for the picture failed (0x%08lX).", (unsigned long)hr);
    D3D11_TEXTURE2D_DESC td;
    target->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    hr = g_out.dev11->CreateTexture2D(&td, nullptr, &staging);
    if (FAILED(hr)) log_line("Test: creating the staging texture failed (0x%08lX).", (unsigned long)hr);
    if (SUCCEEDED(hr)) {
        g_out.ctx->CopyResource(staging, target);
        D3D11_MAPPED_SUBRESOURCE m;
        hr = g_out.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m);
        if (FAILED(hr)) log_line("Test: mapping the staging texture failed (0x%08lX).", (unsigned long)hr);
        if (SUCCEEDED(hr)) {
            const int step = 4, w = (int)td.Width / step, h = (int)td.Height / step, row = (w * 3 + 3) & ~3;
            FILE *f = std::fopen(path, "wb");
            if (!f) log_line("Test: could not create %s.", path);
            if (f) {
                unsigned char header[54] = {'B', 'M'};
                *(DWORD *)(header + 2) = 54 + row * h;
                *(DWORD *)(header + 10) = 54;
                *(DWORD *)(header + 14) = 40;
                *(LONG *)(header + 18) = w;
                *(LONG *)(header + 22) = h;
                *(WORD *)(header + 26) = 1;
                *(WORD *)(header + 28) = 24;
                std::fwrite(header, 1, 54, f);
                unsigned char *line = (unsigned char *)std::calloc(row, 1);
                const float paper = white_nits / 80.0f;
                for (int y = h - 1; y >= 0; y--) {
                    const unsigned short *src = (const unsigned short *)((const char *)m.pData + (size_t)(y * step) * m.RowPitch);
                    for (int x = 0; x < w; x++)
                        for (int c = 0; c < 3; c++) {
                            float v = half_to_float(src[(x * step) * 4 + c]) / paper;
                            v = v <= 0 ? 0 : v >= 1 ? 1 : v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - 0.055f;
                            line[x * 3 + (2 - c)] = (unsigned char)(v * 255 + 0.5f);
                        }
                    std::fwrite(line, 1, row, f);
                }
                std::free(line);
                std::fclose(f);
                double sum = 0;
                for (UINT y = 0; y < td.Height; y += 8) {
                    const unsigned short *src = (const unsigned short *)((const char *)m.pData + (size_t)y * m.RowPitch);
                    for (UINT x = 0; x < td.Width; x += 8) sum += half_to_float(src[x * 4 + 1]);
                }
                log_line("Test: %s, sum of green %.1f.", path, sum);
            }
            g_out.ctx->Unmap(staging, 0);
        }
    }
    release(staging);
    release(target);
}

/* While a video plays, move the game on as a key press does: from the logo video to the title, and from the title
 * video to loading the menu. The main loop starts the next state, and shuts the video player down. */
DWORD WINAPI skip_videos(LPVOID) {
    for (int i = 0; i < 20 * 120; i++) {
        volatile int *state = (volatile int *)kGameState;
        if (*state == STATE_PLAYING_LOGO) *state = STATE_TITLE;
        else if (*state == STATE_PLAYING_INTRO) *state = STATE_FRONTEND_LOADING;
        else if (*state > STATE_FRONTEND_LOADING) return 0;
        Sleep(50);
    }
    return 0;
}

/* Closes the game when no frame reached the HDR output for a while after the game started, so a test run never
 * hangs on a black screen. */
DWORD WINAPI watchdog(LPVOID) {
    const DWORD limit = (DWORD)(g_settings.test_exit_after_seconds > 0 ? g_settings.test_exit_after_seconds : 25) * 1000 + 10000;
    Sleep(limit);
    if (exiting) return 0;
    log_line("Test: no frame reached the HDR output for %lu ms; closing the game.", (unsigned long)(GetTickCount() - g_last_frame_tick));
    TerminateProcess(GetCurrentProcess(), 1);
    return 0;
}

/* Skip a cutscene that has run for two seconds, as pressing the skip button does. On the main thread only. */
const uintptr_t kCutsceneRunning = 0xB5F851;      // CCutsceneMgr::ms_running
const uintptr_t kSkipCutscene = 0x5B1700;         // CCutsceneMgr::SkipCutscene
const unsigned char kSkipCutsceneStart[] = {0xc6, 0x05, 0x40, 0xad, 0xba, 0x00, 0x00, 0xc6, 0x05, 0x54, 0xf8, 0xb5, 0x00, 0x01};
DWORD cutscene_since = 0;

void skip_cutscene() {
    if (GetCurrentThreadId() != g_main_thread) return;
    if (!*(volatile char *)kCutsceneRunning) {
        cutscene_since = 0;
        return;
    }
    if (!cutscene_since) cutscene_since = GetTickCount();
    if (GetTickCount() - cutscene_since < 2000) return;
    if (std::memcmp((const void *)kSkipCutscene, kSkipCutsceneStart, sizeof kSkipCutsceneStart) != 0) return;
    log_line("Test: skipping a cutscene.");
    ((void(__cdecl *)())kSkipCutscene)();
    cutscene_since = GetTickCount() + 3000;
}

/* Called after each frame we show, on the thread that presents. */
/* In test mode, turn the camera slowly with mouse movement while a game runs, so frames differ. */
void turn_camera() {
    if (!started_at || !g_out.window || GetForegroundWindow() != GetAncestor(g_out.window, GA_ROOT)) return;
    INPUT in = {};
    in.type = INPUT_MOUSE;
    in.mi.dx = 6;
    in.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &in, sizeof in);
}

void after_frame() {
    if (g_settings.test_start_new_game) turn_camera();
    if (exiting) return;
    if (g_settings.test_start_new_game && !started_at) {
        if (!*(volatile bool *)kMenuActive) {
            menu_frames = 0;
            return;
        }
        if (++menu_frames < 180) return;
        if (GetCurrentThreadId() != g_main_thread) {
            log_line("Test: frames are presented on another thread; not starting a game.");
            started_at = GetTickCount();
            return;
        }
        if (std::memcmp((const void *)kDoSettingsBeforeStartingAGame, kDoSettingsStart, sizeof kDoSettingsStart) != 0) {
            log_line("Test: DoSettingsBeforeStartingAGame is not where we expect it; not starting a game.");
            started_at = GetTickCount();
            return;
        }
        log_line("Test: starting a new game from the main menu.");
        probe::log_from = GetTickCount() + 8000;
        CloseHandle(CreateThread(nullptr, 0, watchdog, nullptr, 0, nullptr));
        *(volatile unsigned char *)kMissionPackGame = 0;
        ((void(__thiscall *)(void *))kDoSettingsBeforeStartingAGame)((void *)kMenuManager);
        started_at = GetTickCount();
        return;
    }
    if (!started_at) started_at = GetTickCount();
    if (g_settings.test_start_new_game) skip_cutscene();
}

/* Called with the HDR output drawn and not yet presented: a flip swap chain discards the buffer's content at Present.
 * When the test time is up, writes the report and the picture and closes the game. */
void before_present(Source &s, IDirect3DSurface9 *back, HWND override) {
    if (exiting || !started_at || g_settings.test_exit_after_seconds <= 0) return;
    if (GetTickCount() - started_at < (DWORD)g_settings.test_exit_after_seconds * 1000) return;
    exiting = true;
    report(-1, s, back, override);
    /* In the game folder: ModLoader does not let a plugin create new files in its mod folder. */
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
    while (n > 0 && path[n - 1] != '\\') n--;
    path[n] = 0;
    /* The same frame with each way of making the highlights, each as a picture with paper white as white and one
     * with the peak as white. */
    static const char *const names[2][2] = {{"AppRecipes.HdrOutput.test-expand.bmp", "AppRecipes.HdrOutput.test-expand-peak.bmp"},
                                            {"AppRecipes.HdrOutput.test-scene.bmp", "AppRecipes.HdrOutput.test-scene-peak.bmp"}};
    ID3D11ShaderResourceView *scene = scene_view(true);
    if (!scene && g_settings.debug_fake_scene) scene = s.shared_view;
    {
        /* What the output shader reads from the constant buffer and the ratio textures, drawn as colour. */
        draw_output(s, scene, MODE_DIAGNOSTICS, false);
        ID3D11Texture2D *target = nullptr, *one = nullptr;
        if (SUCCEEDED(g_out.chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&target))) {
            D3D11_TEXTURE2D_DESC td;
            target->GetDesc(&td);
            D3D11_TEXTURE2D_DESC od = {};
            od.Width = od.Height = od.MipLevels = od.ArraySize = 1;
            od.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            od.SampleDesc.Count = 1;
            od.Usage = D3D11_USAGE_STAGING;
            od.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (SUCCEEDED(g_out.dev11->CreateTexture2D(&od, nullptr, &one))) {
                D3D11_BOX box = {td.Width / 2, td.Height / 2, 0, td.Width / 2 + 1, td.Height / 2 + 1, 1};
                g_out.ctx->CopySubresourceRegion(one, 0, 0, 0, 0, target, 0, &box);
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(g_out.ctx->Map(one, 0, D3D11_MAP_READ, 0, &m))) {
                    const unsigned short *h = (const unsigned short *)m.pData;
                    log_line("Test: the shader reads midtone share %.3f, bright share %.4f, has scene %.1f, mode %.1f.",
                             half_to_float(h[0]), half_to_float(h[1]), half_to_float(h[2]), half_to_float(h[3]));
                    g_out.ctx->Unmap(one, 0);
                }
            }
        }
        release(one);
        release(target);
        draw_output(s, scene, g_settings.mode, false);
    }
    for (int mode = 0; mode < 2; mode++) {
        if (mode != g_settings.mode) draw_output(s, scene, mode, false);
        log_line("Test: picture of mode %d, scene %p, ratio views %p %p, ratio mips %u.", mode, (void *)scene, (void *)g_out.ratio_view,
                 (void *)g_out.ratio_high_view, g_out.ratio_mips);
        std::strcpy(path + n, names[mode][0]);
        save_picture(path, g_settings.paper_white_nits);
        std::strcpy(path + n, names[mode][1]);
        save_picture(path, g_settings.peak_nits);
        if (mode != g_settings.mode) draw_output(s, scene, g_settings.mode, false);
    }
    log_line("Test: wrote the report and the picture; closing the game.");
    TerminateProcess(GetCurrentProcess(), 0);
}
} // namespace test

/* Vtable hooks on the real Direct3D 9 objects, below Proper Shaders. */
typedef HRESULT(STDMETHODCALLTYPE *PresentFn)(IDirect3DDevice9 *, const RECT *, const RECT *, HWND, const RGNDATA *);
typedef HRESULT(STDMETHODCALLTYPE *PresentExFn)(IDirect3DDevice9Ex *, const RECT *, const RECT *, HWND, const RGNDATA *, DWORD);
typedef HRESULT(STDMETHODCALLTYPE *ResetFn)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *);
typedef HRESULT(STDMETHODCALLTYPE *ResetExFn)(IDirect3DDevice9Ex *, D3DPRESENT_PARAMETERS *, D3DDISPLAYMODEEX *);
typedef HRESULT(STDMETHODCALLTYPE *CreateDeviceFn)(IDirect3D9 *, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS *, IDirect3DDevice9 **);
typedef HRESULT(STDMETHODCALLTYPE *CreateDeviceExFn)(IDirect3D9Ex *, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS *,
                                                     D3DDISPLAYMODEEX *, IDirect3DDevice9Ex **);
enum { VT_SWAPCHAIN_PRESENT = 3, VT_CREATE_ADDITIONAL_SWAPCHAIN = 13, VT_CREATE_TEXTURE = 23, VT_RESET = 16, VT_PRESENT = 17, VT_PRESENT_EX = 121, VT_RESET_EX = 132, VT_CREATE_DEVICE = 16, VT_CREATE_DEVICE_EX = 20 };

/* Plain and 9Ex objects can have different vtables, so we keep the original function for each vtable and slot, and
 * look it up from the object we are called with. */
struct Original {
    void **vtable;
    int index;
    void *function;
};
Original g_originals[32];
int g_original_count;
CRITICAL_SECTION g_originals_lock;

void *original(void *object, int index) {
    void **vtable = *(void ***)object;
    for (int i = 0; i < g_original_count; i++)
        if (g_originals[i].vtable == vtable && g_originals[i].index == index) return g_originals[i].function;
    return nullptr;
}

void patch(void **vtable, int index, void *hook) {
    EnterCriticalSection(&g_originals_lock);
    if (vtable[index] != hook && g_original_count < 32) {
        g_originals[g_original_count++] = {vtable, index, vtable[index]};
        DWORD protect;
        VirtualProtect(&vtable[index], sizeof(void *), PAGE_READWRITE, &protect);
        vtable[index] = hook;
        VirtualProtect(&vtable[index], sizeof(void *), protect, &protect);
    }
    LeaveCriticalSection(&g_originals_lock);
}

/* Present and Reset are hooked in their code, not in the vtable: Proper Shaders keeps the functions it read from the
 * vtable and calls them directly while a game runs, past any vtable hook. Both begin with the hot-patch prologue
 * "mov edi, edi; push ebp; mov ebp, esp", which we move into a trampoline. Plain and 9Ex devices may use different
 * functions, so there are two hooks of each. */
const unsigned char kHotPatch[] = {0x8b, 0xff, 0x55, 0x8b, 0xec};

void *hook_code(void *function, void *hook) {
    unsigned char *target = (unsigned char *)function;
    if (std::memcmp(target, kHotPatch, sizeof kHotPatch) != 0) return nullptr;
    unsigned char *tramp = (unsigned char *)VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return nullptr;
    std::memcpy(tramp, target, sizeof kHotPatch);
    tramp[5] = 0xe9;
    *(int *)(tramp + 6) = (int)((target + 5) - (tramp + 10));
    DWORD old;
    VirtualProtect(target, 5, PAGE_EXECUTE_READWRITE, &old);
    target[0] = 0xe9;
    *(int *)(target + 1) = (int)((unsigned char *)hook - (target + 5));
    VirtualProtect(target, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, 5);
    return tramp;
}

struct CodeHooks {
    void *function[2] = {};
    void *trampoline[2] = {};
};
CodeHooks g_present_code, g_reset_code;
DWORD g_last_frame_tick;

template <int N>
HRESULT STDMETHODCALLTYPE present_code_hook(IDirect3DDevice9 *dev, const RECT *src, const RECT *dst, HWND window, const RGNDATA *dirty) {
    if (show_frame(dev, window)) return S_OK;
    return ((PresentFn)g_present_code.trampoline[N])(dev, src, dst, window, dirty);
}

template <int N>
HRESULT STDMETHODCALLTYPE reset_code_hook(IDirect3DDevice9 *dev, D3DPRESENT_PARAMETERS *params) {
    if (Source *s = source_for(dev, false)) release_size_dependent(*s);
    if (dev == g_scene.dev9) release_scene9();
    return ((ResetFn)g_reset_code.trampoline[N])(dev, params);
}

void hook_in_code(CodeHooks &hooks, void *function, void *const hook[2], const char *name) {
    EnterCriticalSection(&g_originals_lock);
    int free_slot = -1;
    for (int i = 0; i < 2; i++) {
        if (hooks.function[i] == function) free_slot = -2;
        if (free_slot == -1 && !hooks.function[i]) free_slot = i;
    }
    if (free_slot >= 0) {
        if (void *tramp = hook_code(function, hook[free_slot])) {
            hooks.trampoline[free_slot] = tramp;
            hooks.function[free_slot] = function;
        } else {
            log_line("Could not hook %s at %p: it does not start with the hot-patch prologue.", name, function);
        }
    }
    LeaveCriticalSection(&g_originals_lock);
}

HRESULT STDMETHODCALLTYPE present_ex_hook(IDirect3DDevice9Ex *dev, const RECT *src, const RECT *dst, HWND window,
                                          const RGNDATA *dirty, DWORD flags) {
    if (show_frame(dev, window)) return S_OK;
    return ((PresentExFn)original(dev, VT_PRESENT_EX))(dev, src, dst, window, dirty, flags);
}

/* Proper Shaders could show frames through a swap chain instead of the device. We only count those calls and log
 * them, to see which way the game's frames go. */
typedef HRESULT(STDMETHODCALLTYPE *SwapChainPresentFn)(IDirect3DSwapChain9 *, const RECT *, const RECT *, HWND, const RGNDATA *, DWORD);
typedef HRESULT(STDMETHODCALLTYPE *CreateAdditionalSwapChainFn)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *, IDirect3DSwapChain9 **);

HRESULT STDMETHODCALLTYPE swapchain_present_hook(IDirect3DSwapChain9 *chain, const RECT *src, const RECT *dst, HWND window,
                                                 const RGNDATA *dirty, DWORD flags) {
    static int calls = 0;
    calls++;
    if (calls == 1 || (g_settings.status_report && calls % 1200 == 0)) {
        IDirect3DDevice9 *dev = nullptr;
        chain->GetDevice(&dev);
        D3DPRESENT_PARAMETERS pp = {};
        chain->GetPresentParameters(&pp);
        log_line("Swap chain Present call %d: swap chain %p of device %p (we show device %p), %ux%u, window %p, Present window %p.",
                 calls, (void *)chain, (void *)dev, (void *)(g_out.shown ? g_out.shown->dev9 : nullptr), pp.BackBufferWidth, pp.BackBufferHeight,
                 (void *)pp.hDeviceWindow, (void *)window);
        release(dev);
    }
    return ((SwapChainPresentFn)original(chain, VT_SWAPCHAIN_PRESENT))(chain, src, dst, window, dirty, flags);
}

void hook_swapchain(IDirect3DSwapChain9 *chain) { patch(*(void ***)chain, VT_SWAPCHAIN_PRESENT, (void *)swapchain_present_hook); }

HRESULT STDMETHODCALLTYPE create_additional_swapchain_hook(IDirect3DDevice9 *dev, D3DPRESENT_PARAMETERS *params,
                                                           IDirect3DSwapChain9 **out) {
    HRESULT hr = ((CreateAdditionalSwapChainFn)original(dev, VT_CREATE_ADDITIONAL_SWAPCHAIN))(dev, params, out);
    if (SUCCEEDED(hr) && out && *out) {
        log_line("Device %p created an additional swap chain %ux%u on window %p.", (void *)dev, params->BackBufferWidth,
                 params->BackBufferHeight, (void *)params->hDeviceWindow);
        hook_swapchain(*out);
    }
    return hr;
}


HRESULT STDMETHODCALLTYPE reset_ex_hook(IDirect3DDevice9Ex *dev, D3DPRESENT_PARAMETERS *params, D3DDISPLAYMODEEX *mode) {
    if (Source *s = source_for(dev, false)) release_size_dependent(*s);
    if (dev == g_scene.dev9) release_scene9();
    return ((ResetExFn)original(dev, VT_RESET_EX))(dev, params, mode);
}

/* Diagnostics in test mode: which textures Proper Shaders binds, by name, and which of them its SimulateHDR
 * Composite pass reads. We hook ProperShaders.asi 12-26's function that binds a texture to an effect parameter by
 * name (thiscall: effect, name, texture; ret 8) and a spot at the start of the Composite pass. A few seconds into the
 * game, each name is logged once with its texture, and the names bound during Composite are marked. */
namespace probe {
const DWORD kCompositeRva = 0xb2714, kSetTextureRva = 0xfea80;
const unsigned char kCompositeCode[] = {0xff, 0xb5, 0x6c, 0xff, 0xff, 0xff};
const unsigned char kSetTextureCode[] = {0x55, 0x8b, 0xec, 0x53, 0x56, 0x57};
volatile int composite_calls_left = 0;
DWORD log_from = 0;
char seen[64][48];
int seen_count = 0;

extern "C" void __cdecl composite_begin(unsigned char *) {
    composite_calls_left = 16;
    if (!g_settings.scene_copy_at_present) copy_scene();
}

typedef void(__fastcall *SetTextureFn)(void *, void *, const char *, IDirect3DBaseTexture9 *);
SetTextureFn set_texture_original;

void __fastcall set_texture_hook(void *effect, void *edx, const char *name, IDirect3DBaseTexture9 *tex) {
    if (name && name[0] == 'H' && std::strcmp(name, "HdrSceneTex") == 0) set_scene_texture(tex);
    g_scene.effects_ran = true;
    bool in_composite = composite_calls_left > 0;
    if (in_composite) composite_calls_left--;
    if (log_from && GetTickCount() > log_from && name && seen_count < 64) {
        char key[48];
        std::snprintf(key, sizeof key, "%s%s", in_composite ? "C:" : "", name);
        bool known = false;
        for (int i = 0; i < seen_count && !known; i++) known = std::strcmp(seen[i], key) == 0;
        if (!known) {
            std::strcpy(seen[seen_count++], key);
            IDirect3DTexture9 *t = nullptr;
            D3DSURFACE_DESC d = {};
            if (tex && SUCCEEDED(tex->QueryInterface(__uuidof(IDirect3DTexture9), (void **)&t))) {
                t->GetLevelDesc(0, &d);
                t->Release();
            }
            log_line("Texture %s%s = %p %ux%u format %d", in_composite ? "[Composite] " : "", name, (void *)tex, d.Width, d.Height, (int)d.Format);
        }
    }
    set_texture_original(effect, edx, name, tex);
}

unsigned char *jump_stub(unsigned char *at, const unsigned char *code, size_t size, void *call_first) {
    /* pushad; pushfd; push ebp; call call_first; add esp, 4; popfd; popad; <moved code>; jmp back. With call_first
     * null, only the moved code and the jump back: a trampoline. */
    unsigned char *stub = (unsigned char *)VirtualAlloc(nullptr, 48, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    unsigned char *p = stub;
    if (call_first) {
        *p++ = 0x60, *p++ = 0x9c, *p++ = 0x55, *p++ = 0xe8;
        *(int *)p = (int)((unsigned char *)call_first - (p + 4));
        p += 4;
        *p++ = 0x83, *p++ = 0xc4, *p++ = 0x04, *p++ = 0x9d, *p++ = 0x61;
    }
    std::memcpy(p, code, size);
    p += size;
    *p++ = 0xe9;
    *(int *)p = (int)((at + size) - (p + 4));
    return stub;
}

void jump_to(unsigned char *at, size_t size, void *to) {
    DWORD old;
    VirtualProtect(at, size, PAGE_EXECUTE_READWRITE, &old);
    at[0] = 0xe9;
    *(int *)(at + 1) = (int)((unsigned char *)to - (at + 5));
    for (size_t i = 5; i < size; i++) at[i] = 0x90;
    VirtualProtect(at, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, size);
}

void install(IDirect3DDevice9 *) {
    static bool done = false;
    if (done) return;
    done = true;
    HMODULE ps = GetModuleHandleA("ProperShaders.asi");
    unsigned char *composite = ps ? (unsigned char *)ps + kCompositeRva : nullptr;
    unsigned char *set_texture = ps ? (unsigned char *)ps + kSetTextureRva : nullptr;
    if (!composite || std::memcmp(composite, kCompositeCode, sizeof kCompositeCode) != 0 ||
        std::memcmp(set_texture, kSetTextureCode, sizeof kSetTextureCode) != 0)
        return log_line("Probe: ProperShaders.asi is not the version we know.");
    jump_to(composite, sizeof kCompositeCode, jump_stub(composite, kCompositeCode, sizeof kCompositeCode, (void *)composite_begin));
    set_texture_original = (SetTextureFn)(void *)jump_stub(set_texture, kSetTextureCode, sizeof kSetTextureCode, nullptr);
    jump_to(set_texture, sizeof kSetTextureCode, (void *)set_texture_hook);
    log_line("Probe: watching Proper Shaders' texture bindings.");
}
} // namespace probe

void hook_device(IDirect3DDevice9 *dev) {
    void **vt = *(void ***)dev;
    static void *const present_hooks[2] = {(void *)present_code_hook<0>, (void *)present_code_hook<1>};
    static void *const reset_hooks[2] = {(void *)reset_code_hook<0>, (void *)reset_code_hook<1>};
    hook_in_code(g_present_code, vt[VT_PRESENT], present_hooks, "Present");
    hook_in_code(g_reset_code, vt[VT_RESET], reset_hooks, "Reset");
    {
        IDirect3DDevice9Ex *probe_ex = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDirect3DDevice9Ex), (void **)&probe_ex))) {
            probe_ex->Release();
        } else if (!g_scene.dev9) {
            g_scene.dev9 = dev;
            probe::install(dev);
        }
    }
    patch(vt, VT_CREATE_ADDITIONAL_SWAPCHAIN, (void *)create_additional_swapchain_hook);
    IDirect3DSwapChain9 *chain = nullptr;
    if (SUCCEEDED(dev->GetSwapChain(0, &chain))) {
        hook_swapchain(chain);
        chain->Release();
    }
    IDirect3DDevice9Ex *ex = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDirect3DDevice9Ex), (void **)&ex))) {
        void **vtx = *(void ***)ex;
        patch(vtx, VT_PRESENT_EX, (void *)present_ex_hook);
        patch(vtx, VT_RESET_EX, (void *)reset_ex_hook);
        ex->Release();
    }
    D3DDEVICE_CREATION_PARAMETERS created = {};
    dev->GetCreationParameters(&created);
    log_line("Hooked the Direct3D 9 device %p (focus window %p).", (void *)dev, (void *)created.hFocusWindow);
}

HRESULT STDMETHODCALLTYPE create_device_hook(IDirect3D9 *d3d, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                             D3DPRESENT_PARAMETERS *params, IDirect3DDevice9 **out) {
    HRESULT hr = ((CreateDeviceFn)original(d3d, VT_CREATE_DEVICE))(d3d, adapter, type, focus, flags, params, out);
    if (SUCCEEDED(hr) && out && *out) hook_device(*out);
    return hr;
}

HRESULT STDMETHODCALLTYPE create_device_ex_hook(IDirect3D9Ex *d3d, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                                D3DPRESENT_PARAMETERS *params, D3DDISPLAYMODEEX *mode, IDirect3DDevice9Ex **out) {
    HRESULT hr = ((CreateDeviceExFn)original(d3d, VT_CREATE_DEVICE_EX))(d3d, adapter, type, focus, flags, params, mode, out);
    if (SUCCEEDED(hr) && out && *out) hook_device(*out);
    return hr;
}

/* We hook the d3d9.dll exports Direct3DCreate9 and Direct3DCreate9Ex, and the CreateDevice and CreateDeviceEx of the
 * objects they return. Both exports begin with the hot-patch prologue "mov edi, edi; push ebp; mov ebp, esp", which
 * we move into a trampoline. We create no Direct3D object of our own: done from a thread at load, that hung the game
 * together with Proper Shaders' own Direct3D 9 hooks. */
typedef IDirect3D9 *(WINAPI *Create9Fn)(UINT);
typedef HRESULT(WINAPI *Create9ExFn)(UINT, IDirect3D9Ex **);
Create9Fn g_create9;
Create9ExFn g_create9ex;

IDirect3D9 *WINAPI create9_hook(UINT version) {
    IDirect3D9 *d3d = g_create9(version);
    if (d3d) patch(*(void ***)d3d, VT_CREATE_DEVICE, (void *)create_device_hook);
    return d3d;
}

HRESULT WINAPI create9ex_hook(UINT version, IDirect3D9Ex **out) {
    HRESULT hr = g_create9ex(version, out);
    if (SUCCEEDED(hr) && out && *out) {
        void **vt = *(void ***)*out;
        patch(vt, VT_CREATE_DEVICE_EX, (void *)create_device_ex_hook);
        patch(vt, VT_CREATE_DEVICE, (void *)create_device_hook);
    }
    return hr;
}

/* The field of a device object that lets it share textures: the dword at [device + offset] set to value. */
struct ShareFlag {
    bool found = false;
    DWORD offset = 0, value = 0;
};
ShareFlag g_share_flag;

bool can_share(IDirect3DDevice9 *dev) {
    IDirect3DTexture9 *t = nullptr;
    HANDLE h = nullptr;
    HRESULT hr = dev->CreateTexture(16, 16, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &t, &h);
    release(t);
    return SUCCEEDED(hr) && h;
}

/* In CreateTexture, the first relative call goes to the helper, and in the helper "83 BE <offset> <value>" is
 * "cmp dword [esi + offset], value", with esi the device. */
bool read_share_flag(IDirect3DDevice9 *dev) {
    const unsigned char *create = (const unsigned char *)(*(void ***)dev)[VT_CREATE_TEXTURE];
    const unsigned char *helper = nullptr;
    for (int i = 0; i < 0x80 && !helper; i++)
        if (create[i] == 0xe8) helper = create + i + 5 + *(const int *)(create + i + 1);
    if (!helper) return false;
    for (int i = 0; i < 0x60; i++) {
        if (helper[i] != 0x83 || helper[i + 1] != 0xbe) continue;
        DWORD offset = *(const DWORD *)(helper + i + 2);
        if (offset < 0x100 || offset > 0x10000) continue;
        g_share_flag.offset = offset;
        g_share_flag.value = helper[i + 6];
        return true;
    }
    return false;
}

DWORD *share_flag_in(IDirect3DDevice9 *dev) { return (DWORD *)((unsigned char *)dev + g_share_flag.offset); }

void find_share_flag() {
    static bool tried = false;
    if (tried) return;
    tried = true;
    HWND window = CreateWindowExA(0, "STATIC", "", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, nullptr, nullptr);
    IDirect3D9 *d3d = g_create9 ? g_create9(D3D_SDK_VERSION) : nullptr;
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = window;
    pp.BackBufferWidth = pp.BackBufferHeight = 16;
    IDirect3DDevice9 *plain = nullptr;
    if (d3d)
        ((CreateDeviceFn)original(d3d, VT_CREATE_DEVICE))(d3d, 0, D3DDEVTYPE_HAL, window,
                                                          D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, &pp, &plain);
    if (plain && !can_share(plain) && read_share_flag(plain)) {
        DWORD *field = share_flag_in(plain), before = *field;
        *field = g_share_flag.value;
        bool on = can_share(plain);
        *field = before;
        g_share_flag.found = on && !can_share(plain);
    }
    release(plain);
    release(d3d);
    if (window) DestroyWindow(window);
    if (g_share_flag.found)
        log_line("Texture sharing for plain devices: [device+0x%lX] = %lu, confirmed on a throwaway device.",
                 (unsigned long)g_share_flag.offset, (unsigned long)g_share_flag.value);
    else
        log_line("Could not find how d3d9.dll turns texture sharing on for plain devices.");
}

bool share_flag_found() { return g_share_flag.found; }
DWORD share_flag_value() { return g_share_flag.value; }

void *hook_export(HMODULE module, const char *name, void *hook) {
    static const unsigned char kHotPatch[] = {0x8b, 0xff, 0x55, 0x8b, 0xec};
    unsigned char *target = (unsigned char *)(void *)GetProcAddress(module, name);
    if (!target || std::memcmp(target, kHotPatch, sizeof kHotPatch) != 0) {
        log_line("HDR output off: %s in d3d9.dll does not start as expected.", name);
        return nullptr;
    }
    unsigned char *tramp = (unsigned char *)VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return nullptr;
    std::memcpy(tramp, target, sizeof kHotPatch);
    tramp[5] = 0xe9;
    *(int *)(tramp + 6) = (int)((target + 5) - (tramp + 10));
    DWORD old;
    VirtualProtect(target, 5, PAGE_EXECUTE_READWRITE, &old);
    target[0] = 0xe9;
    *(int *)(target + 1) = (int)((unsigned char *)hook - (target + 5));
    VirtualProtect(target, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, 5);
    return tramp;
}

void install() {
    HMODULE d3d9 = GetModuleHandleA("d3d9.dll");
    if (!d3d9) d3d9 = LoadLibraryA("d3d9.dll");
    if (!d3d9) return log_line("HDR output off: d3d9.dll did not load.");
    g_create9 = (Create9Fn)hook_export(d3d9, "Direct3DCreate9", (void *)create9_hook);
    g_create9ex = (Create9ExFn)hook_export(d3d9, "Direct3DCreate9Ex", (void *)create9ex_hook);
    log_line("Waiting for the Direct3D 9 device.");
}

} // namespace

/* In test mode: log where a crash happened, relative to this module. */
HMODULE g_self;
LONG WINAPI log_crash(EXCEPTION_POINTERS *e) {
    unsigned char *at = (unsigned char *)e->ExceptionRecord->ExceptionAddress;
    if (e->ExceptionRecord->ExceptionCode < 0xC0000000) return EXCEPTION_CONTINUE_SEARCH;
    log_line("Crash 0x%08lX at %p (this module +0x%lX), reading/writing %p.", (unsigned long)e->ExceptionRecord->ExceptionCode, (void *)at,
             (unsigned long)(at - (unsigned char *)g_self), (void *)e->ExceptionRecord->ExceptionInformation[1]);
    return EXCEPTION_CONTINUE_SEARCH;
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(self);
        DWORD n = GetModuleFileNameA(self, g_dir, MAX_PATH);
        while (n > 0 && g_dir[n - 1] != '\\') n--;
        g_dir[n] = 0;
        std::snprintf(g_log, sizeof g_log, "%sAppRecipes.HdrOutput.log", g_dir);
        read_settings();
        g_main_thread = GetCurrentThreadId();
        g_self = self;
        if (g_settings.test_exit_after_seconds > 0) AddVectoredExceptionHandler(0, log_crash);
        InitializeCriticalSection(&g_scene.lock);
        if (g_settings.test_start_new_game) CloseHandle(CreateThread(nullptr, 0, test::skip_videos, nullptr, 0, nullptr));
        InitializeCriticalSection(&g_originals_lock);
        if (g_settings.enabled) install();
        else log_line("HDR output off (Enabled = 0).");
    }
    return TRUE;
}
