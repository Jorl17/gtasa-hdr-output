/* Shows frames with known colours through show_frame, on the graphics card and in a window that nobody sees. Checks that the picture and the
 * scene that we show belong together and are the right ones, and measures how long the processor waits.
 *     clang++ ... -static -Wl,--image-base,0x400000 -Wl,--disable-dynamicbase test_frames.cpp -ld3d9 -ld3d11 -ldxgi -lgdi32
 *     test_frames.exe <empty folder> */
#include <windows.h>
#include <cstdio>
#include "hdr.cpp"

/* Zeros where hdr.cpp reads variables of the game. The program is linked to the same address as the game. */
static char g_game_memory[0xA00000];
static int failures;
static void check(const char *what, bool ok) { std::printf("%s: %s\n", ok ? "ok" : "FAILED", what); failures += !ok; }

static float red_of(ID3D11Texture2D *from) {
    D3D11_TEXTURE2D_DESC d;
    from->GetDesc(&d);
    const bool is_half = d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.Width = d.Height = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *one = nullptr;
    float red = -1;
    if (FAILED(g_out.dev11->CreateTexture2D(&d, nullptr, &one))) return red;
    D3D11_BOX box = {5, 5, 0, 6, 6, 1};
    g_out.ctx->CopySubresourceRegion(one, 0, 0, 0, 0, from, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_out.ctx->Map(one, 0, D3D11_MAP_READ, 0, &m))) {
        red = is_half ? half_to_float(*(const unsigned short *)m.pData) * 255 : ((const unsigned char *)m.pData)[2];
        g_out.ctx->Unmap(one, 0);
    }
    one->Release();
    return red;
}

static LONG WINAPI say_where(EXCEPTION_POINTERS *e) {
    std::printf("FAILED: exception at %p, base %p, address %p\n", e->ExceptionRecord->ExceptionAddress, (void *)GetModuleHandleA(nullptr), (void *)e->ExceptionRecord->ExceptionInformation[1]);
    return EXCEPTION_EXECUTE_HANDLER;
}

static double ms() {
    LARGE_INTEGER n, f;
    QueryPerformanceCounter(&n);
    QueryPerformanceFrequency(&f);
    return (double)n.QuadPart * 1000 / (double)f.QuadPart;
}

int main(int, char **argv) {
    SetUnhandledExceptionFilter(say_where);
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::snprintf(g_dir, sizeof g_dir, "%s\\", argv[1]);
    std::snprintf(g_log, sizeof g_log, "%stest.log", g_dir);
    read_settings();
    InitializeCriticalSection(&g_scene.lock);
    InitializeCriticalSection(&g_originals_lock);
    if ((uintptr_t)g_game_memory > 0xB70000 || (uintptr_t)g_game_memory + sizeof g_game_memory < 0xBB0000) return std::printf("link with --image-base 0x400000\n"), 2;
    const int w = 2560, h = 1440;
    HWND window = CreateWindowA("STATIC", "test", WS_POPUP | WS_VISIBLE, 0, 0, w, h, nullptr, nullptr, nullptr, nullptr);
    IDirect3D9Ex *d3d = nullptr;
    IDirect3DDevice9Ex *dev = nullptr;
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = w;
    pp.BackBufferHeight = h;
    pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    if (FAILED(Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d)) ||
        FAILED(d3d->CreateDeviceEx(0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, &pp, nullptr, &dev)))
        return std::printf("no device\n"), 2;
    IDirect3DTexture9 *scene = nullptr, *big[2] = {};
    IDirect3DSurface9 *scene_surface = nullptr, *back = nullptr, *load[2] = {};
    dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &scene, nullptr);
    scene->GetSurfaceLevel(0, &scene_surface);
    for (int i = 0; i < 2; i++) {
        dev->CreateTexture(w * 2, h * 2, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &big[i], nullptr);
        big[i]->GetSurfaceLevel(0, &load[i]);
    }
    dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back);
    g_scene.dev9 = dev;
    g_settings.mode = MODE_SCENE;
    g_settings.scene_copy_at_present = true;
    g_settings.scene_offset = 0;
    set_scene_texture(scene);
    double frame_time[2] = {};
    for (int newest = 1; newest >= 0; newest--) {
        g_settings.wait_for_frame = newest != 0;
        int wrong_picture = 0, wrong_scene = 0, not_shown = 0;
        double took = 0;
        for (int n = 0; n < 160; n++) {
            const int red = 20 + n % 200;
            for (int i = 0; i < 15; i++) dev->StretchRect(load[i & 1], nullptr, load[~i & 1], nullptr, D3DTEXF_LINEAR); // work for the graphics card
            dev->ColorFill(back, nullptr, D3DCOLOR_ARGB(255, red, 0, 0));
            dev->ColorFill(scene_surface, nullptr, D3DCOLOR_ARGB(255, red, 0, 0));
            const bool shown = show_frame(dev, nullptr);
            for (const double until = ms() + 10; ms() < until;) {} // work for the processor
            if (n == 40) took = ms();
            if (!shown) { not_shown++; continue; }
            if (n < 2 || n >= 40) continue; // reading a pixel makes the processor wait, so only in the first part
            const float expected = (float)(newest ? red : red - 1), picture = red_of(g_out.shown->shared11), light = g_scene.tex11 ? red_of(g_scene.tex11) : -1;
            wrong_picture += std::fabs(picture - expected) > 0.5f;
            wrong_scene += std::fabs(light - expected) > 0.6f;
        }
        frame_time[newest] = (ms() - took) / 119;
        std::printf("%s: %.2f ms for a frame\n", newest ? "as before" : "one frame later", frame_time[newest]);
        check("every frame is shown", !not_shown);
        check("the picture is the right one", !wrong_picture);
        check("the scene is the one of this picture", !wrong_scene);
    }
    check("a frame takes less time than before", frame_time[0] < frame_time[1] * 0.85);
    Sleep(400);
    dev->ColorFill(back, nullptr, D3DCOLOR_ARGB(255, 250, 0, 0));
    show_frame(dev, nullptr);
    check("after a pause we show the new frame and not an old one", std::fabs(red_of(g_out.shown->shared11) - 250) < 0.5f);
    release_size_dependent(*g_out.shown);
    release_scene9();
    set_scene_texture(scene);
    bool again = true;
    for (int i = 0; i < 5; i++) again &= show_frame(dev, nullptr);
    check("after a reset of the device it goes on", again && !g_out.failed);
    std::printf("%d failed\n", failures);
    return failures;
}
