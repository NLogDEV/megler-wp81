// The test program's way to the shell's drawing: megler_gfx_host as
// app/Megler/player/GfxHost.cpp implements it over Direct2D, DirectWrite
// and WIC, for mg_tests --gfx-windows (mg_tests_main.c), which hands it to
// the scenes of mg_gfx_scenes.c.
//
// Only tools/build-tests.sh win builds this file, with GfxHost.cpp itself
// beside it: the build for qemu-arm has no Direct2D to link, and the phone's
// package gets its GfxHost from the shell.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d11.h>

#include "player/GfxHost.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

/// A window for GfxHost to show pictures in (GfxHost::setWindow), as the
/// shell's WindowHost is: a texture on GfxHost's device that holds the
/// picture bottom row first, and a count of the pictures shown.
struct TestWindow {
    ID3D11Texture2D* texture = nullptr;
    int width = 0, height = 0;
    int shown = 0;
    unsigned generation = 0; // which of GfxHost's devices the texture is on (GfxHost::deviceGeneration)
} g_window;

#if MG_MOBILE_GRAPHICS
ID3D11Texture2D* windowTarget(void*, int width, int height) {
#else
ID3D11Texture2D* testWindowTexture(int width, int height) {
#endif
    // (Made again on GfxHost's device once a lost one is replaced, as WindowHost makes its swap chain again.)
    const unsigned generation = megler::app::GfxHost::shared().deviceGeneration();
    if (g_window.texture && (g_window.width != width || g_window.height != height || g_window.generation != generation)) {
        g_window.texture->Release();
        g_window.texture = nullptr;
    }
    if (!g_window.texture) {
        ID3D11Device* device = megler::app::GfxHost::shared().device();
        if (!device) return nullptr;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = UINT(width);
        td.Height = UINT(height);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &g_window.texture))) return nullptr;
        g_window.width = width;
        g_window.height = height;
        g_window.generation = generation;
    }
    return g_window.texture;
}

#if MG_MOBILE_GRAPHICS
void windowShow(void*) { g_window.shown++; }

/// The swap chain's back buffer, as WindowHost hands it for a picture to be drawn straight into (GfxHost::Window::back):
/// here the window's own texture, said to have no picture of its own yet, so that each is drawn whole.
ID3D11Texture2D* windowBack(void* user, int width, int height, int* age) {
    *age = 0;
    return windowTarget(user, width, height);
#else
ID3D11Texture2D* windowTarget(void*, int width, int height) {
    ID3D11Texture2D* texture = testWindowTexture(width, height);
    if (texture) texture->AddRef();
    return texture;
}

void windowShow(void*, ID3D11Texture2D* texture) {
    if (texture && texture == g_window.texture) g_window.shown++;
}

/// The swap chain's back buffer, as WindowHost hands it for a picture to be drawn straight into (GfxHost::Window::back):
/// here the window's own texture, said to have no picture of its own yet, so that each is drawn whole.
ID3D11Texture2D* windowBack(void*, int width, int height, int* age) {
    *age = 0;
    return testWindowTexture(width, height);
#endif
}

/// What the window shows, top row first, read through a staging copy under
/// Direct2D's lock on the device, as WindowHost uses the device's context.
bool readWindow(std::vector<uint32_t>& out) {
    megler::app::GfxHost& gfx = megler::app::GfxHost::shared();
    ID3D11Device* device = gfx.device();
    if (!device || !g_window.texture) return false;
    D3D11_TEXTURE2D_DESC td = {};
    g_window.texture->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &staging))) return false;
    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);
    bool ok = false;
    gfx.lockDevice();
    context->CopyResource(staging, g_window.texture);
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (SUCCEEDED(context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
        out.resize(size_t(td.Width) * td.Height);
        for (UINT y = 0; y < td.Height; y++)
            memcpy(out.data() + size_t(td.Height - 1 - y) * td.Width, static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch, size_t(td.Width) * 4);
        context->Unmap(staging, 0);
        ok = true;
    }
    gfx.unlockDevice();
    context->Release();
    staging->Release();
    return ok;
}

} // namespace

extern "C" {

/// The host, its lines going to `line`, drawing as `way` says: 0 on this
/// machine's graphics processor (where it has none, in memory, said in its
/// log), 1 in memory with every canvas copied to a WIC bitmap and back
/// (GfxHost::setCopying, the way a Direct2D that refused the app's memory
/// would be left with), 2 in memory, 3 on WARP, Direct3D's software device,
/// which draws as a graphics processor does. The environment's
/// MEGLER_GFX_FONTS names a folder of Android's own fonts
/// (GfxHost::setFontFolder; build/android9/root/fonts), for a run with those.
const megler_gfx_host* mg_gfx_windows_host(void (*line)(const char* text, void* user), void* user, int way) {
    static megler_gfx_host host;
    megler::app::GfxHost& gfx = megler::app::GfxHost::shared();
    gfx.setLog(line, user);
    gfx.setCopying(way == 1);
    gfx.setDrawing(way == 3   ? megler::app::GfxHost::Drawing::warp
                   : way == 0 ? megler::app::GfxHost::Drawing::graphicsProcessor
                              : megler::app::GfxHost::Drawing::memory);
    if (const char* fonts = std::getenv("MEGLER_GFX_FONTS")) {
        std::wstring folder;
        for (const char* at = fonts; *at; at++) folder += wchar_t(static_cast<unsigned char>(*at));
        gfx.setFontFolder(folder.c_str());
    }
    host = gfx.callbacks();
    return &host;
}

/// What the host did, in a line.
void mg_gfx_windows_counts(char* out, size_t size) {
    const megler::app::GfxHost::Counts c = megler::app::GfxHost::shared().counts();
    typedef unsigned long long ull;
    int n = snprintf(out, size,
                     "%llu canvases, %llu times Direct2D began and ended drawing, %llu drawing calls put on by Direct2D and %llu by the host's own arithmetic, "
                     "%llu layers; %llu runs of text laid out and %llu found laid out; %llu kinds of thing said to be drawn not as asked; %llu times a target "
                     "moved to a part",
                     ull(c.canvases), ull(c.sessions), ull(c.direct), ull(c.composed), ull(c.layers), ull(c.runsShaped), ull(c.runsReused), ull(c.notes),
                     ull(c.partTargets));
    if (c.gpu && n > 0 && size_t(n) < size)
        snprintf(out + n, size - size_t(n),
                 "; on the graphics processor (%s%s): %llu uploads, %llu read-backs, %llu calls by Direct2D's effects and %llu through memory, %llu bitmaps "
                 "kept and drawn again %llu times",
                 c.device, c.gpuLost ? ", lost since" : "", ull(c.uploads), ull(c.readBacks), ull(c.byEffects), ull(c.throughMemory), ull(c.keptMade),
                 ull(c.keptReused));
}

/// Whether the host draws on a graphics processor (or WARP) now.
int mg_gfx_windows_on_gpu(void) {
    const megler::app::GfxHost::Counts c = megler::app::GfxHost::shared().counts();
    return c.gpu && !c.gpuLost;
}

/// The graphics processor's device taken as lost, for the test of what a canvas does then.
void mg_gfx_windows_lose_device(void) { megler::app::GfxHost::shared().loseDevice(); }

/// The waits between tries at a new device after losses in a row, in units of this many milliseconds (GfxHost::setRecoveryDelays).
void mg_gfx_windows_recovery_delays(unsigned unit_ms) { megler::app::GfxHost::shared().setRecoveryDelays(unit_ms); }

/// Which of the graphics processor's devices canvases are drawn with (GfxHost::deviceGeneration); 0 for none.
unsigned mg_gfx_windows_generation(void) { return megler::app::GfxHost::shared().deviceGeneration(); }

/// Whether the host has given up on the graphics processor after losses in a row: drawn in memory for good.
int mg_gfx_windows_gave_up(void) { return megler::app::GfxHost::shared().counts().gaveUp; }

/// The window composed of an OpenGL ES view's frames and the views
/// (megler_gfx_host.gl_frame, gl_place): a second Direct3D device stands for
/// ANGLE's, a texture of it shared by handle for a GL surface, its rows
/// bottom first as OpenGL's are. The frame shows where the views leave a
/// hole, the right way up, under what the views have there; a new frame is
/// shown without the views being shown again, and so is one of the surface
/// made again at another size (another texture, another handle) and the
/// first surface's after it; a layer taken away leaves the
/// views alone; a layer over the views is over them, its premultiplied alpha
/// kept where it is translucent; nothing is read back. Twice: the texture shared plainly, and
/// shared with a keyed mutex, as gecko-w10m's ANGLE shares every pbuffer --
/// "ANGLE's" device then draws holding it and lets go of it for gl_frame, as
/// the core does, and the shell copies holding it (without, Direct3D drops
/// the copy and the frame is nothing). Lines to `line`; checks that failed.
int mg_gfx_windows_check_gl(const megler_gfx_host* h, void (*line)(const char* text, void* user), int* checks) {
    megler::app::GfxHost& gfx = megler::app::GfxHost::shared();
    int failed = 0;
    char text[300];
    bool keyedRun = false;
    auto check = [&](bool ok, const char* what) {
        ++*checks;
        if (ok) return;
        ++failed;
        snprintf(text, sizeof(text), "  FAIL the window composed of OpenGL ES frames and the views%s: %s", keyedRun ? " (a keyed mutex)" : "", what);
        line(text, nullptr);
    };
    line("  the window composed on the graphics processor of an OpenGL ES view's frames and the views (megler_gfx_host.gl_frame, gl_place)", nullptr);
    // ANGLE's device, on the adapter GfxHost's is on (a texture is shared on one adapter only, and ANGLE and the shell use the
    // phone's one), and the surface's texture: 32 x 24, its bottom half (rows 0 to 11, the picture's bottom) blue, its top yellow.
    ID3D11Device* angle = nullptr;
    ID3D11DeviceContext* angleContext = nullptr;
    IDXGIDevice* drawing = nullptr;
    IDXGIAdapter* adapter = nullptr;
    if (gfx.device()) gfx.device()->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&drawing));
    if (drawing) drawing->GetAdapter(&adapter);
    const HRESULT made = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                           nullptr, 0, D3D11_SDK_VERSION, &angle, nullptr, &angleContext);
    if (adapter) adapter->Release();
    if (drawing) drawing->Release();
    if (FAILED(made)) {
        check(false, "no second Direct3D device");
        return failed;
    }
    const int fw = 32, fh = 24;
    for (int keyed = 0; keyed < 2; keyed++) {
        keyedRun = keyed != 0;
        std::vector<uint32_t> frame(size_t(fw) * fh);
        for (int y = 0; y < fh; y++)
            for (int x = 0; x < fw; x++) frame[size_t(y) * fw + x] = y < fh / 2 ? 0xFF0000FFu : 0xFFFFFF00u;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = UINT(fw);
        td.Height = UINT(fh);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = keyed ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : D3D11_RESOURCE_MISC_SHARED;
        ID3D11Texture2D* surface = nullptr;
        IDXGIResource* resource = nullptr;
        IDXGIKeyedMutex* mutex = nullptr;
        HANDLE handle = nullptr;
        if (FAILED(angle->CreateTexture2D(&td, nullptr, &surface)) || FAILED(surface->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&resource))) ||
            FAILED(resource->GetSharedHandle(&handle)) || (keyed && FAILED(surface->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&mutex))))) {
            check(false, "no shared texture on the second device");
            if (mutex) mutex->Release();
            if (resource) resource->Release();
            if (surface) surface->Release();
            continue;
        }
        // "ANGLE" draws holding the mutex, as the core has ANGLE's device hold it from the pbuffer's making; and lets go of it
        // for the shell, as the core does around gl_frame. (What glFinish does on ANGLE's side: the frame is in the texture.)
        const auto draw = [&]() {
            if (mutex) mutex->AcquireSync(0, INFINITE);
            angleContext->UpdateSubresource(surface, 0, nullptr, frame.data(), UINT(fw * 4), 0);
            D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
            ID3D11Query* done = nullptr;
            if (SUCCEEDED(angle->CreateQuery(&qd, &done))) {
                angleContext->End(done);
                angleContext->Flush();
                while (angleContext->GetData(done, nullptr, 0, 0) == S_FALSE) SwitchToThread();
                done->Release();
            }
            if (mutex) mutex->ReleaseSync(0);
        };
        draw();
        megler::app::GfxHost::Window window;
        window.target = windowTarget;
        window.show = windowShow;
        gfx.setWindow(window);
        // The views: white, a hole where the GL view is (16, 8, 32 x 24), and over the hole's lower right a half transparent red.
        const int w = 64, hgt = 48;
        std::vector<uint32_t> memory(size_t(w) * hgt, 0), shown;
        void* cv = h->canvas_new(h->user, memory.data(), w, hgt, w * 4);
        megler_gfx_paint p = {};
        p.miter_limit = 4;
        p.text_size = 12;
        p.text_scale_x = 1;
        p.blend = MEGLER_GFX_BLEND_SRC_OVER;
        p.filter_mode = -1;
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        p.blend = MEGLER_GFX_BLEND_CLEAR;
        h->draw_rect(h->user, cv, 16, 8, 48, 32, &p, nullptr);
        p.blend = MEGLER_GFX_BLEND_SRC_OVER;
        p.color = 0x80FF0000u;
        h->draw_rect(h->user, cv, 40, 20, 48, 32, &p, nullptr);
        const megler::app::GfxHost::Counts before = gfx.counts();
        // The frame comes before the views have been shown with the layer placed: kept, not shown.
        const int shownBefore = g_window.shown;
        check(h->gl_frame(h->user, 0, handle, fw, fh), "the first frame was not taken");
        check(g_window.shown == shownBefore, "a frame was shown before the views were");
        h->gl_place(h->user, 0, 16, 8, 32, 24, 0);
        check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown), "the views were not shown");
        // (Within two steps a channel: the mix is the processor's arithmetic.)
        const auto alike = [](uint32_t a, uint32_t b) {
            for (int s = 0; s < 32; s += 8)
                if (abs(int((a >> s) & 255) - int((b >> s) & 255)) > 2) return false;
            return true;
        };
        check(shown.size() == memory.size() && (shown[2 * w + 2] | 0xFF000000u) == 0xFFFFFFFFu, "the views are not white beside the GL view");
        check(shown.size() == memory.size() && (shown[10 * w + 20] & 0x00FFFFFFu) == 0x00FFFF00u, "the frame's top (yellow) is not at the GL view's top");
        check(shown.size() == memory.size() && (shown[30 * w + 20] & 0x00FFFFFFu) == 0x000000FFu, "the frame's bottom (blue) is not at the GL view's bottom");
        check(shown.size() == memory.size() && alike(shown[30 * w + 44] | 0xFF000000u, 0xFF80007Fu), "half transparent red over the frame's blue is not their mix");
        // A new frame: green all over. Shown without the views being shown again.
        for (uint32_t& px : frame) px = 0xFF00FF00u;
        draw();
        const int shownAgain = g_window.shown;
        check(h->gl_frame(h->user, 0, handle, fw, fh) && g_window.shown == shownAgain + 1 && readWindow(shown), "the new frame was not shown");
        check(shown.size() == memory.size() && (shown[10 * w + 20] & 0x00FFFFFFu) == 0x0000FF00u && (shown[2 * w + 2] | 0xFF000000u) == 0xFFFFFFFFu,
              "the new frame (green) is not under the views' hole, or the views changed");
        if (mutex) {
            // Handed over, the mutex is there to be taken back at once: the shell gave it back after its copy.
            check(mutex->AcquireSync(0, 0) == S_OK, "the shell kept the surface's keyed mutex");
            mutex->ReleaseSync(0);
        }
        // The surface made again at another size, as a GLSurfaceView's is when its view grows (another pbuffer, another
        // handle; a libGDX game's surface grew after its first frames, issue #26): its frames, magenta, are shown in the
        // layer's place, scaled to it; and then the first surface's again, as they come.
        {
            const int sw = 16, sh = 12;
            std::vector<uint32_t> magenta(size_t(sw) * sh, 0xFFFF00FFu);
            D3D11_TEXTURE2D_DESC sd = td;
            sd.Width = UINT(sw);
            sd.Height = UINT(sh);
            ID3D11Texture2D* other = nullptr;
            IDXGIResource* otherResource = nullptr;
            IDXGIKeyedMutex* otherMutex = nullptr;
            HANDLE otherHandle = nullptr;
            const bool made = SUCCEEDED(angle->CreateTexture2D(&sd, nullptr, &other)) &&
                              SUCCEEDED(other->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&otherResource))) &&
                              SUCCEEDED(otherResource->GetSharedHandle(&otherHandle)) &&
                              (!keyed || SUCCEEDED(other->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&otherMutex))));
            check(made, "no second shared texture of another size");
            if (made) {
                // (As draw() does: the picture finished on "ANGLE's" device before it is handed over.)
                if (otherMutex) otherMutex->AcquireSync(0, INFINITE);
                angleContext->UpdateSubresource(other, 0, nullptr, magenta.data(), UINT(sw * 4), 0);
                D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
                ID3D11Query* done = nullptr;
                if (SUCCEEDED(angle->CreateQuery(&qd, &done))) {
                    angleContext->End(done);
                    angleContext->Flush();
                    while (angleContext->GetData(done, nullptr, 0, 0) == S_FALSE) SwitchToThread();
                    done->Release();
                }
                if (otherMutex) otherMutex->ReleaseSync(0);
                check(h->gl_frame(h->user, 0, otherHandle, sw, sh) && readWindow(shown) && shown.size() == memory.size() &&
                          (shown[10 * w + 20] & 0x00FFFFFFu) == 0x00FF00FFu && (shown[30 * w + 20] & 0x00FFFFFFu) == 0x00FF00FFu &&
                          (shown[2 * w + 2] | 0xFF000000u) == 0xFFFFFFFFu,
                      "a frame of a surface made again at another size is not shown in the layer's place");
                draw();
                check(h->gl_frame(h->user, 0, handle, fw, fh) && readWindow(shown) && shown.size() == memory.size() &&
                          (shown[10 * w + 20] & 0x00FFFFFFu) == 0x0000FF00u,
                      "the first surface's frame is not shown again after one of another size");
            }
            if (otherMutex) otherMutex->Release();
            if (otherResource) otherResource->Release();
            if (other) other->Release();
        }
        // Frames of one surface from three textures in turn, shared plainly, as the core's ring hands Mesa's (mg_java_gl.c,
        // ring_frame): each shown as it comes; and the copy out of a texture that came again before (in turn), not waited for
        // as it was made, is waited for at the next frame -- the core gives the GL thread the texture it came out of to draw
        // into as gl_frame returns. Not with a keyed mutex, which no ring has.
        if (!keyed) {
            const uint32_t colours[2] = {0xFFFF0000u, 0xFF0000FFu};
            ID3D11Texture2D* turn[2] = {};
            HANDLE turnHandle[2] = {};
            bool made = true;
            for (int i = 0; i < 2 && made; i++) {
                IDXGIResource* r = nullptr;
                std::vector<uint32_t> fill(size_t(fw) * fh, colours[i]);
                D3D11_SUBRESOURCE_DATA data = {fill.data(), UINT(fw * 4), 0};
                made = SUCCEEDED(angle->CreateTexture2D(&td, &data, &turn[i])) && SUCCEEDED(turn[i]->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&r))) &&
                       SUCCEEDED(r->GetSharedHandle(&turnHandle[i]));
                if (r) r->Release();
            }
            check(made, "no textures for frames in turn");
            if (made) {
                angleContext->Flush();
                // The surface's own texture (green now), then the two others: each new to the layer, its copy waited for as made.
                const HANDLE order[5] = {turnHandle[0], turnHandle[1], handle, turnHandle[0], turnHandle[1]};
                const uint32_t seen[5] = {0x00FF0000u, 0x000000FFu, 0x0000FF00u, 0x00FF0000u, 0x000000FFu};
                const uint64_t waitedBefore = gfx.counts().glTurnWaited;
                bool all = true;
                for (int i = 0; i < 5; i++)
                    all = all && h->gl_frame(h->user, 0, order[i], fw, fh) && readWindow(shown) && shown.size() == memory.size() &&
                          (shown[10 * w + 20] & 0x00FFFFFFu) == seen[i];
                check(all, "frames from three textures in turn are not each shown as they come (red, blue, green, red, blue)");
                // Waited for at the frames after the first two that came again: the copies out of the surface's own texture and
                // the red one, each a frame after it was made.
                check(gfx.counts().glTurnWaited == waitedBefore + 2, "the copies out of textures in turn were not waited for at the next frame");
            }
            for (ID3D11Texture2D* t : turn)
                if (t) t->Release();
        }
        // The layer taken away: the views alone there again, at the next showing.
        h->gl_place(h->user, 0, 0, 0, 0, 0, 0);
        check(h->present(h->user, cv, 16, 8, 32, 24) && readWindow(shown) && shown[10 * w + 20] == 0u, "the views' hole does not show nothing once the layer is gone");
        // The layer over the views (MEGLER_GL_ABOVE: a SurfaceView on top of the window, Flutter's view over HERE WeGo's map),
        // the views white all over now, no hole, the half transparent red still: the frame's left half clear, its right half
        // blue at half alpha, premultiplied. Translucent (MEGLER_GL_TRANSLUCENT), the views are seen through its left half and
        // under its right half, the red too; opaque, the frame covers them, whatever its alpha.
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        p.blend = MEGLER_GFX_BLEND_SRC_OVER;
        p.color = 0x80FF0000u;
        h->draw_rect(h->user, cv, 40, 20, 48, 32, &p, nullptr);
        for (int y = 0; y < fh; y++)
            for (int x = 0; x < fw; x++) frame[size_t(y) * fw + x] = x < fw / 2 ? 0u : 0x80000080u;
        draw();
        h->gl_place(h->user, 0, 16, 8, 32, 24, MEGLER_GL_ABOVE | MEGLER_GL_TRANSLUCENT);
        check(h->gl_frame(h->user, 0, handle, fw, fh) && h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown), "a frame over the views was not shown");
        check(shown.size() == memory.size() && (shown[10 * w + 20] | 0xFF000000u) == 0xFFFFFFFFu, "the views are not seen where a translucent frame over them is clear");
        check(shown.size() == memory.size() && alike(shown[10 * w + 40] | 0xFF000000u, 0xFF7F7FFFu), "a translucent frame's half blue over the white views is not their mix");
        check(shown.size() == memory.size() && alike(shown[30 * w + 44] | 0xFF000000u, 0xFF7F3FBFu), "a translucent frame is not over the views' half transparent red");
        check(shown.size() == memory.size() && (shown[2 * w + 2] | 0xFF000000u) == 0xFFFFFFFFu, "the views beside a frame over them changed");
        h->gl_place(h->user, 0, 16, 8, 32, 24, MEGLER_GL_ABOVE);
        check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown), "an opaque frame over the views was not shown");
        check(shown.size() == memory.size() && (shown[10 * w + 20] & 0x00FFFFFFu) == 0u && (shown[10 * w + 40] & 0x00FFFFFFu) == 0x80u,
              "an opaque frame over the views is not over them whatever its alpha");
        h->gl_place(h->user, 0, 0, 0, 0, 0, 0);
        check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown) && (shown[10 * w + 20] | 0xFF000000u) == 0xFFFFFFFFu, "the views are not alone again once the layer over them is gone");
        const megler::app::GfxHost::Counts after = gfx.counts();
        check(after.readBacks == before.readBacks, "something was read back");
        snprintf(text, sizeof(text), "    %s: %d pictures shown, %llu read-backs", keyed ? "shared with a keyed mutex" : "shared plainly", g_window.shown,
                 static_cast<unsigned long long>(after.readBacks - before.readBacks));
        line(text, nullptr);
        h->canvas_free(h->user, cv);
        gfx.setWindow(megler::app::GfxHost::Window());
        if (g_window.texture) g_window.texture->Release();
        g_window = TestWindow();
        if (mutex) mutex->Release();
        resource->Release();
        surface->Release();
    }
    angleContext->Release();
    angle->Release();
    return failed;
}

/// The window's picture shown from its canvas without the memory
/// (megler_gfx_host.present), into a window of the test's own: shown with no
/// read-back and the memory left alone; of a part, that part alone; and,
/// after a flush, the memory exactly the picture shown, as the core's later
/// reader gets it. Lines to `line`; how many checks failed.
int mg_gfx_windows_check_canvas(const megler_gfx_host* h, void (*line)(const char* text, void* user), int* checks) {
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        ++*checks;
        if (!ok) { ++failed; line(what, nullptr); }
    };
    line("  bitmap canvases composed without CPU readbacks, compared with bitmap drawing", nullptr);
    auto& gfx = megler::app::GfxHost::shared();
    std::vector<uint32_t> source(16 * 16, 0), actual(32 * 32, 0), expected(32 * 32, 0);
    void* sc = h->canvas_new(h->user, source.data(), 16, 16, 64);
    void* ac = h->canvas_new(h->user, actual.data(), 32, 32, 128);
    void* ec = h->canvas_new(h->user, expected.data(), 32, 32, 128);
    check(sc && ac && ec && h->draw_canvas && h->canvas_discard, "  FAIL canvas composition callbacks or canvases missing");
    if (!sc || !ac || !ec) return failed;
    megler_gfx_paint paint = {};
    paint.color = 0xFFFFFFFFu; paint.miter_limit = 4; paint.text_size = 12; paint.text_scale_x = 1;
    paint.blend = MEGLER_GFX_BLEND_SRC_OVER; paint.filter_mode = -1;
    const float src[] = {0, 0, 16, 16}, dst[] = {4, 4, 28, 28};
    unsigned version = 0;
    for (int filter = -1; filter < 18; ++filter) {
        for (int blend = 0; blend < 18; ++blend) {
            h->draw_color(h->user, sc, 0xA04080C0u, MEGLER_GFX_BLEND_SRC);
            paint.color = 0xC0F02040u; paint.blend = MEGLER_GFX_BLEND_SRC_OVER; paint.filter_mode = -1;
            h->draw_rect(h->user, sc, 2, 3, 10, 14, &paint, nullptr);
            const auto before = source;
            h->draw_color(h->user, ac, 0xE030A050u, MEGLER_GFX_BLEND_SRC);
            h->draw_color(h->user, ec, 0xE030A050u, MEGLER_GFX_BLEND_SRC);
            h->save(h->user, ac); h->save(h->user, ec);
            h->clip_rect(h->user, ac, 6, 5, 25, 27, MEGLER_GFX_CLIP_INTERSECT);
            h->clip_rect(h->user, ec, 6, 5, 25, 27, MEGLER_GFX_CLIP_INTERSECT);
            paint.color = 0xA0FFFFFFu; paint.blend = blend; paint.filter_mode = filter; paint.filter_color = 0x806030E0u;
            const auto counts = gfx.counts();
            check(h->draw_canvas(h->user, ac, sc, src, dst, &paint), "  FAIL a supported canvas composition was rejected");
            check(gfx.counts().readBacks == counts.readBacks && source == before, "  FAIL canvas composition read its source back");
            h->restore(h->user, ac); h->restore(h->user, ec);
            h->flush(h->user, sc);
            megler_gfx_image image = {source.data(), 16, 16, 64, 0x7F000001u, ++version};
            // Apply the same clip to the bitmap reference.
            h->save(h->user, ec);
            h->clip_rect(h->user, ec, 6, 5, 25, 27, MEGLER_GFX_CLIP_INTERSECT);
            h->draw_bitmap(h->user, ec, &image, src, dst, &paint);
            h->restore(h->user, ec);
            h->flush(h->user, ac); h->flush(h->user, ec);
            bool same = true;
            for (size_t i = 0; i < actual.size(); ++i)
                for (int shift = 0; shift < 32; shift += 8)
                    if (std::abs(int((actual[i] >> shift) & 255) - int((expected[i] >> shift) & 255)) > 3) same = false;
            if (!same) {
                char text[120]; snprintf(text, sizeof(text), "  FAIL canvas pixels differ: filter %d, blend %d", filter, blend);
                check(false, text);
            } else check(true, "");
        }
    }
    const float part[] = {1, 1, 15, 15};
    const auto before = gfx.counts();
    check(!h->draw_canvas(h->user, ac, sc, part, dst, &paint), "  FAIL a subrectangle did not request the bitmap fallback");
    check(!h->draw_canvas(h->user, sc, sc, src, dst, &paint), "  FAIL self-copy did not request the bitmap fallback");
    h->save_layer(h->user, sc, src, 255, MEGLER_GFX_BLEND_SRC_OVER);
    check(!h->draw_canvas(h->user, ac, sc, src, dst, &paint), "  FAIL an open source layer did not request fallback");
    h->restore(h->user, sc);
    const auto memory = source;
    h->canvas_discard(h->user, sc);
    check(source == memory && gfx.counts().readBacks == before.readBacks, "  FAIL discarding a temporary read it back");
    h->canvas_free(h->user, ac); h->canvas_free(h->user, ec);
    h->bitmap_gone(h->user, 0x7F000001u);
    // A changing upload must preserve earlier unflushed drawings, other
    // canvases and a shader made from the original immutable image.
    {
        std::vector<uint32_t> pixels(256 * 256, 0xFF102030u), a(32 * 32), b(32 * 32);
        void* ca = h->canvas_new(h->user, a.data(), 32, 32, 128);
        void* cb = h->canvas_new(h->user, b.data(), 32, 32, 128);
        megler_gfx_image image = {pixels.data(), 256, 256, 1024, 0x7F000002u, 1};
        const auto counts = gfx.counts();
        void* shader = h->shader_bitmap(h->user, &image, 0);
        check(ca && cb && shader, "  FAIL changing image fixture could not be created");
        paint.color = 0xFFFFFFFFu; paint.blend = MEGLER_GFX_BLEND_SRC_OVER; paint.filter_mode = -1;
        const float whole[] = {0, 0, 256, 256};
        for (unsigned i = 0; i < 12; ++i) {
            std::fill(pixels.begin(), pixels.end(), 0xFF102030u + i * 0x00080704u);
            image.version = i + 1;
            const float stripe[] = {float(i * 2), 0, float(i * 2 + 2), 16};
            h->draw_bitmap(h->user, ca, &image, whole, stripe, &paint);
            h->draw_bitmap(h->user, cb, &image, whole, stripe, &paint);
        }
        h->draw_rect(h->user, ca, 0, 20, 32, 32, &paint, shader);
        h->flush(h->user, ca); h->flush(h->user, cb);
        for (unsigned i = 0; i < 12; ++i)
            check(a[8 * 32 + i * 2 + 1] == 0xFF102030u + i * 0x00080704u && b[8 * 32 + i * 2 + 1] == a[8 * 32 + i * 2 + 1],
                "  FAIL changing image overwrote an earlier frame or another canvas");
        check(a[24 * 32 + 8] == 0xFF102030u, "  FAIL changing upload mutated an immutable shader snapshot");
        check(gfx.counts().keptMade == counts.keptMade + 1, "  FAIL changing upload allocated a global bitmap for every version");
        check(gfx.counts().uploads >= counts.uploads + 22, "  FAIL changing image did not reuse private upload textures");
        h->shader_free(h->user, shader); h->canvas_free(h->user, ca); h->canvas_free(h->user, cb);
        h->bitmap_gone(h->user, image.id);
    }
    return failed;
}

/// Big glyphs on the graphics processor, filled as their outlines (drawGlyphs: Direct2D on an Adreno 530 left 105 px
/// glyph runs out of a batch, Sberbank Online's PIN pad): a key of that pad -- a translucent rounded rectangle, the clip
/// of its rounding, a 105 px digit and small letters -- drawn so and drawn with glyph runs (gfx-text-glyph-runs, which
/// Direct2D on a PC draws) have the digit's light pixels in the same place, about as many. Lines to `line`; how many
/// checks failed.
int mg_gfx_windows_check_big_text(const megler_gfx_host* h, void (*line)(const char* text, void* user), int* checks) {
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        ++*checks;
        if (!ok) {
            ++failed;
            line(what, nullptr);
        }
    };
    line("  big glyphs on the graphics processor filled as outlines, compared with glyph runs", nullptr);
    auto& gfx = megler::app::GfxHost::shared();
    constexpr int w = 200, h2 = 140;
    auto key = [&](std::vector<uint32_t>& px, int outlines) {
        gfx.setTextOutlines(outlines);
        void* cv = h->canvas_new(h->user, px.data(), w, h2, w * 4);
        if (!cv) return false;
        h->draw_color(h->user, cv, 0xFF206080u, MEGLER_GFX_BLEND_SRC);
        megler_gfx_paint paint = {};
        paint.color = 0x40FFFFFFu; paint.miter_limit = 4; paint.text_size = 105; paint.text_scale_x = 1;
        paint.blend = MEGLER_GFX_BLEND_SRC_OVER; paint.filter_mode = -1; paint.flags = MEGLER_GFX_ANTI_ALIAS;
        h->draw_round_rect(h->user, cv, 10, 10, 190, 130, 24, 24, &paint, nullptr);
        h->save(h->user, cv);
        // The key's rounding as Compose clips to it: a path of one rounded rectangle.
        const float r = 24;
        const float path[] = {MEGLER_GFX_PATH_MOVE, 10 + r, 10, MEGLER_GFX_PATH_LINE, 190 - r, 10, MEGLER_GFX_PATH_QUAD, 190, 10, 190, 10 + r,
                              MEGLER_GFX_PATH_LINE, 190, 130 - r, MEGLER_GFX_PATH_QUAD, 190, 130, 190 - r, 130, MEGLER_GFX_PATH_LINE, 10 + r, 130,
                              MEGLER_GFX_PATH_QUAD, 10, 130, 10, 130 - r, MEGLER_GFX_PATH_LINE, 10, 10 + r, MEGLER_GFX_PATH_QUAD, 10, 10, 10 + r, 10,
                              MEGLER_GFX_PATH_CLOSE};
        h->clip_path(h->user, cv, path, int(sizeof(path) / sizeof(path[0])), MEGLER_GFX_WINDING, MEGLER_GFX_CLIP_INTERSECT);
        h->save(h->user, cv);
        h->clip_rect(h->user, cv, 20, 14, 180, 110, MEGLER_GFX_CLIP_INTERSECT);
        paint.color = 0xFFFFFFFFu;
        const uint16_t digit[] = {'2'};
        h->draw_text(h->user, cv, digit, 1, 70, 96, &paint, nullptr, nullptr);
        h->restore(h->user, cv);
        paint.text_size = 30;
        paint.color = 0x78FFFFFFu;
        const uint16_t letters[] = {'a', ' ', 'b', ' ', 'c'};
        h->draw_text(h->user, cv, letters, 5, 70, 124, &paint, nullptr, nullptr);
        h->restore(h->user, cv);
        h->flush(h->user, cv);
        h->canvas_free(h->user, cv);
        return true;
    };
    std::vector<uint32_t> outlined(size_t(w) * h2, 0), runs(size_t(w) * h2, 0);
    const bool made = key(outlined, 0) && key(runs, 2);
    gfx.setTextOutlines(0);
    check(made, "  FAIL the key's canvases could not be made");
    if (!made) return failed;
    // The digit's light pixels (each colour above 200) over the letters' row, and where the two pictures differ by much.
    int lightOutlined = 0, lightRuns = 0, apart = 0;
    for (int y = 0; y < 100; y++)
        for (int x = 0; x < w; x++) {
            const uint32_t a = outlined[size_t(y) * w + x], b = runs[size_t(y) * w + x];
            auto light = [](uint32_t p) { return (p & 255) > 200 && ((p >> 8) & 255) > 200 && ((p >> 16) & 255) > 200; };
            lightOutlined += light(a);
            lightRuns += light(b);
            for (int shift = 0; shift < 24; shift += 8)
                if (std::abs(int((a >> shift) & 255) - int((b >> shift) & 255)) > 96) {
                    apart++;
                    break;
                }
        }
    char text[200];
    snprintf(text, sizeof(text), "  FAIL the 105 px digit: %d light pixels filled as outlines, %d as glyph runs, %d pixels far apart", lightOutlined, lightRuns,
             apart);
    check(lightRuns > 1000 && lightOutlined > lightRuns * 9 / 10 && lightOutlined < lightRuns * 11 / 10 && apart < lightRuns / 20, text);
    return failed;
}

int mg_gfx_windows_check_present(const megler_gfx_host* h, void (*line)(const char* text, void* user), int* checks) {
    megler::app::GfxHost& gfx = megler::app::GfxHost::shared();
    int failed = 0;
    char text[300];
    auto check = [&](bool ok, const char* what) {
        ++*checks;
        if (ok) return;
        ++failed;
        snprintf(text, sizeof(text), "  FAIL the window shown from its canvas: %s", what);
        line(text, nullptr);
    };
    line("  the window's picture shown from its canvas on the graphics processor, without the memory (megler_gfx_host.present)", nullptr);
    megler::app::GfxHost::Window window;
    window.target = windowTarget;
    window.show = windowShow;
    gfx.setWindow(window);
    const int w = 64, hgt = 48;
    std::vector<uint32_t> memory(size_t(w) * hgt, 0), shown, before;
    void* cv = h->canvas_new(h->user, memory.data(), w, hgt, w * 4);
    check(cv != nullptr, "no canvas");
    if (!cv) return failed;
    megler_gfx_paint p = {};
    p.miter_limit = 4;
    p.text_size = 12;
    p.text_scale_x = 1;
    p.blend = MEGLER_GFX_BLEND_SRC_OVER;
    p.filter_mode = -1;
    p.flags = MEGLER_GFX_ANTI_ALIAS;
    h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
    p.color = 0xFFFF0000u;
    h->draw_rect(h->user, cv, 8, 8, 24, 24, &p, nullptr);
    p.color = 0x802040C0u;
    h->draw_oval(h->user, cv, 20, 20, 50, 44, &p, nullptr);
    const megler::app::GfxHost::Counts first = gfx.counts();
    const bool whole = h->present(h->user, cv, 0, 0, w, hgt);
    const megler::app::GfxHost::Counts second = gfx.counts();
    check(whole && g_window.shown == 1, "the whole picture was not shown");
    check(second.readBacks == first.readBacks, "showing it read the picture back");
    check(memory[10 * w + 10] == 0, "showing it wrote the memory");
    check(readWindow(shown) && shown[10 * w + 10] == 0xFFFF0000u && shown[2 * w + 60] == 0xFFFFFFFFu && shown[32 * w + 35] != 0xFFFFFFFFu,
          "the window does not show the picture (red at 10,10, white at 60,2, the oval at 35,32)");
    // A part: what changed inside it is shown, what changed outside it is not (the core says what changed; it said this).
    before = shown;
    p.color = 0xFF00A000u;
    h->draw_rect(h->user, cv, 40, 4, 56, 12, &p, nullptr);
    p.color = 0xFF000000u;
    h->draw_rect(h->user, cv, 0, 40, 8, 48, &p, nullptr);
    check(h->present(h->user, cv, 40, 4, 16, 8) && g_window.shown == 2, "a part was not shown");
    bool partRight = readWindow(shown) && shown[6 * w + 45] == 0xFF00A000u && shown[44 * w + 2] == before[44 * w + 2];
    for (int y = 0; y < hgt && partRight; y++)
        for (int x = 0; x < w; x++)
            if ((x < 40 || x >= 56 || y < 4 || y >= 12) && shown[size_t(y) * w + x] != before[size_t(y) * w + x]) {
                partRight = false;
                break;
            }
    check(partRight, "a part shown changed the window outside the part, or not inside it");
    // The whole again, and then the memory brought up to date as the core does before it reads it: exactly the picture shown.
    check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown), "the whole picture was not shown again");
    const megler::app::GfxHost::Counts third = gfx.counts();
    h->flush(h->user, cv);
    const megler::app::GfxHost::Counts fourth = gfx.counts();
    check(fourth.readBacks == third.readBacks + 1 && fourth.windowReadBacks == third.windowReadBacks + 1, "the flush did not read the window's canvas back, once");
    check(shown.size() == memory.size() && !memcmp(shown.data(), memory.data(), memory.size() * 4), "after a flush the memory is not the picture shown");
    // The memory written behind the canvas's back (touched), and shown with nothing drawn since: the memory's picture.
    for (int y = 30; y < 40; y++)
        for (int x = 4; x < 60; x++) memory[size_t(y) * w + x] = 0xFF00FFFFu;
    h->touched(h->user, cv);
    check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown) && !memcmp(shown.data(), memory.data(), memory.size() * 4),
          "the memory written behind the canvas was not what was shown next");
    h->canvas_free(h->user, cv);
    snprintf(text, sizeof(text), "    %d pictures shown, %llu read-backs of the window's canvas (the one flush)", g_window.shown,
             static_cast<unsigned long long>(gfx.counts().windowReadBacks));
    line(text, nullptr);
    // Frames with a layer, shown so: each layer's bitmap goes back to be kept for the next layers once its frame is handed
    // over, whether the picture goes into the window's texture or straight into the swap chain's buffer. A layer of the
    // same size each frame takes the one kept; layers of ever other sizes leave no more there than giveBitmap keeps for use
    // again (12 MB). Left in the context, every layer of every frame shown held a bitmap of its own for good: Top Reader's
    // page turns, a few dozen layers each 5 s, came to 647 MB of them on a Lumia 550 in seven minutes (0.1.0.734).
    for (int straight = 0; straight < 2; straight++) {
        megler::app::GfxHost::Window frames = window;
        if (straight) {
            frames.back = windowBack;
#if MG_MOBILE_GRAPHICS
            frames.showBack = windowShow;
#else
            frames.showBack = [](void* user) { windowShow(user, g_window.texture); };
#endif
        }
        gfx.setWindow(frames);
        const int fw = 512, fh = 512;
        std::vector<uint32_t> page(size_t(fw) * fh, 0);
        void* pc = h->canvas_new(h->user, page.data(), fw, fh, fw * 4);
        check(pc != nullptr, "no canvas for the frames with layers");
        if (!pc) break;
        char why[300];
        // White, and over it a layer of the canvas's width and `layerH` rows, at half its alpha, with a blue rectangle in it.
        auto frame = [&](int layerH) {
            const float bounds[] = {0, 0, float(fw), float(layerH)};
            h->draw_color(h->user, pc, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
            h->save_layer(h->user, pc, bounds, 128, MEGLER_GFX_BLEND_SRC_OVER);
            p.color = 0xFF2060C0u;
            h->draw_rect(h->user, pc, 16, 16, 200, float(layerH - 16), &p, nullptr);
            h->restore(h->user, pc);
            return h->present(h->user, pc, 0, 0, fw, fh);
        };
        bool all = frame(300);
        const megler::app::GfxHost::Counts begun = gfx.counts();
        for (int i = 0; i < 100; i++) all = frame(300) && all;
        const megler::app::GfxHost::Counts same = gfx.counts();
        for (int i = 0; i < 200; i++) all = frame(100 + (i % 64) * 4) && all;
        const megler::app::GfxHost::Counts others = gfx.counts();
        const char* how = straight ? "straight into the swap chain's buffer" : "into the window's texture";
        snprintf(why, sizeof(why), "frames with a layer shown %s were not, or not as drawn (the layer at half its alpha at 100,50, white at 300,50)", how);
        check(all && readWindow(shown) && shown.size() == page.size() && shown[50 * fw + 100] != 0xFFFFFFFFu && shown[50 * fw + 100] != 0xFF2060C0u &&
                  shown[50 * fw + 300] == 0xFFFFFFFFu,
              why);
        snprintf(why, sizeof(why), "a layer of the same size in each frame shown %s made a bitmap of its own each time (%lld there, then %lld)", how,
                 static_cast<long long>(begun.bitmapsLive), static_cast<long long>(same.bitmapsLive));
        check(same.bitmapsLive <= begun.bitmapsLive, why);
        snprintf(why, sizeof(why), "layers of other sizes in frames shown %s kept their bitmaps, beyond what is kept for use again (%.1f MB, then %.1f MB)", how,
                 double(same.bitmapBytesLive) / 1048576.0, double(others.bitmapBytesLive) / 1048576.0);
        check(others.bitmapBytesLive - same.bitmapBytesLive < (int64_t(16) << 20), why);
        snprintf(text, sizeof(text), "    301 frames with a layer each shown %s: the bitmaps there %lld in %.1f MB after the first, %lld in %.1f MB after 100 more of its "
                 "size, %lld in %.1f MB after 200 of others", how, static_cast<long long>(begun.bitmapsLive), double(begun.bitmapBytesLive) / 1048576.0,
                 static_cast<long long>(same.bitmapsLive), double(same.bitmapBytesLive) / 1048576.0, static_cast<long long>(others.bitmapsLive),
                 double(others.bitmapBytesLive) / 1048576.0);
        line(text, nullptr);
        h->canvas_free(h->user, pc);
    }
    gfx.setWindow(window);
    // An animation of mattes, as Lottie draws one: a layer, cleared by a rectangle larger than it is, a shape in it, and a second layer put on by DST_IN, cleared
    // the same way, whose shape says how much of the first stays. The clearing is Direct2D's own Clear; only the DST_IN takes an effect.
    {
        const int aw = 480, ah = 480;
        std::vector<uint32_t> art(size_t(aw) * ah, 0);
        void* ac = h->canvas_new(h->user, art.data(), aw, ah, aw * 4);
        LARGE_INTEGER frequency, t0, t1;
        QueryPerformanceFrequency(&frequency);
        if (ac) {
            const float bounds[] = {40, 40, 440, 440};
            megler_gfx_paint clear = p, red = p, mask = p;
            clear.blend = MEGLER_GFX_BLEND_CLEAR;
            clear.color = 0xFF000000u;
            red.color = 0xFFC02020u;
            red.flags = mask.flags = MEGLER_GFX_ANTI_ALIAS;
            mask.color = 0xFF000000u;
            auto frame = [&] {
                h->draw_color(h->user, ac, 0xFF204060u, MEGLER_GFX_BLEND_SRC);
                for (int k = 0; k < 3; k++) {
                    h->save_layer(h->user, ac, bounds, 255, MEGLER_GFX_BLEND_SRC_OVER);
                    h->draw_rect(h->user, ac, 39, 39, 441, 441, &clear, nullptr);
                    h->draw_oval(h->user, ac, 60, 60, 420, 420, &red, nullptr);
                    h->save_layer(h->user, ac, bounds, 255, MEGLER_GFX_BLEND_DST_IN);
                    h->draw_rect(h->user, ac, 39, 39, 441, 441, &clear, nullptr);
                    h->draw_round_rect(h->user, ac, 100.0f + 60 * float(k), 100, 150.0f + 60 * float(k), 380, 20, 20, &mask, nullptr);
                    h->restore(h->user, ac);
                    h->restore(h->user, ac);
                }
                return h->present(h->user, ac, 0, 0, aw, ah);
            };
            bool all = frame();
            const megler::app::GfxHost::Counts begun = gfx.counts();
            QueryPerformanceCounter(&t0);
            for (int i = 0; i < 100; i++) all = frame() && all;
            readWindow(shown);
            QueryPerformanceCounter(&t1);
            const uint64_t effects = gfx.counts().byEffects - begun.byEffects;
            check(all && shown.size() == art.size() && shown[240 * aw + 125] == 0xFFC02020u && shown[240 * aw + 245] == 0xFFC02020u && shown[240 * aw + 155] == 0xFF204060u &&
                      shown[240 * aw + 90] == 0xFF204060u && shown[20 * aw + 20] == 0xFF204060u,
                  "an animation of mattes is not drawn as it is to be (red in the three strips, the ground beside them)");
            check(effects == 300, "clearing a layer by a rectangle took an effect");
            snprintf(text, sizeof(text), "    100 frames of three mattes each: %llu calls put on by effects, %.0f us a frame", static_cast<unsigned long long>(effects),
                     double(t1.QuadPart - t0.QuadPart) * 1e6 / double(frequency.QuadPart) / 100.0);
            line(text, nullptr);
            h->canvas_free(h->user, ac);
        }
    }
    // What it costs here: a frame of a 720x1280 window that redraws a strip of 720x64, shown so, against the same frame
    // flushed (read back) as before. The processor is waited for once, at the end of each hundred, by reading the window.
    {
        const int ww = 720, wh = 1280;
        std::vector<uint32_t> screen(size_t(ww) * wh, 0);
        void* sc = h->canvas_new(h->user, screen.data(), ww, wh, ww * 4);
        LARGE_INTEGER frequency, t0, t1;
        QueryPerformanceFrequency(&frequency);
        double ways[2] = {0, 0};
        if (sc) {
            h->draw_color(h->user, sc, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
            h->present(h->user, sc, 0, 0, ww, wh);
            for (int way = 0; way < 2; way++) {
                QueryPerformanceCounter(&t0);
                for (int i = 0; i < 100; i++) {
                    h->save(h->user, sc);
                    h->clip_rect(h->user, sc, 0, 600, float(ww), 664, MEGLER_GFX_CLIP_INTERSECT);
                    h->draw_color(h->user, sc, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
                    p.color = 0xFFE0E0E0u;
                    for (int k = 0; k < 7; k++) h->draw_rect(h->user, sc, float(k * 100 + 10), 610, float(k * 100 + 90), 612, &p, nullptr);
                    p.color = 0xFF2060C0u;
                    if (i & 1) h->draw_rect(h->user, sc, 300, 614, 302, 650, &p, nullptr);
                    h->restore(h->user, sc);
                    if (way == 0) h->present(h->user, sc, 0, 600, ww, 64);
                    else h->flush(h->user, sc);
                }
                readWindow(shown);
                QueryPerformanceCounter(&t1);
                ways[way] = double(t1.QuadPart - t0.QuadPart) * 1e6 / double(frequency.QuadPart) / 100.0;
            }
            h->canvas_free(h->user, sc);
            snprintf(text, sizeof(text),
                     "    a frame that redraws a strip of 720x64 of a 720x1280 window and shows it so %.0f us; flushed and read back instead %.0f us", ways[0],
                     ways[1]);
            line(text, nullptr);
        }
    }
    gfx.setWindow(megler::app::GfxHost::Window());
    if (g_window.texture) g_window.texture->Release();
    g_window = TestWindow();
    return failed;
}

/// The graphics processor's device lost under the window and made again (GfxHost.h, "A lost device"): while it is lost the
/// window is not shown from the canvas (present says no; the core then shows the memory); the next call of a canvas makes a
/// new device -- at once, the first loss of a run -- and the canvas comes back to it, its memory going up before its next
/// drawing; the window is shown from there again, on a texture of the new device as the window host makes its swap chain
/// again, composed with an OpenGL ES view's frame opened anew on the new device by the same handle; and a decoder's picture
/// made on the lost device is not shown from there (read back instead), one made on the new device is, under the views.
/// The device made again is a new one, the lost one never freed. Lines to `line`; checks that failed. Run before the test
/// of losses in a row, which gives the device up.
int mg_gfx_windows_check_recovery(const megler_gfx_host* h, void (*line)(const char* text, void* user), int* checks) {
    megler::app::GfxHost& gfx = megler::app::GfxHost::shared();
    int failed = 0;
    char text[300];
    auto check = [&](bool ok, const char* what) {
        ++*checks;
        if (ok) return;
        ++failed;
        snprintf(text, sizeof(text), "  FAIL the device lost under the window and made again: %s", what);
        line(text, nullptr);
    };
    line("  the graphics processor's device lost under the window and made again: the canvas, the window, an OpenGL ES view's frame and a "
         "video's picture back on the new device", nullptr);
    ID3D11Device* old = gfx.device();
    check(old != nullptr, "no device");
    if (!old) return failed;
    old->AddRef();
    // "ANGLE's" device on the adapter GfxHost's is on, and its surface's texture, shared: 32 x 24 of yellow.
    ID3D11Device* angle = nullptr;
    ID3D11DeviceContext* angleContext = nullptr;
    IDXGIDevice* drawing = nullptr;
    IDXGIAdapter* adapter = nullptr;
    old->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&drawing));
    if (drawing) drawing->GetAdapter(&adapter);
    D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                      D3D11_SDK_VERSION, &angle, nullptr, &angleContext);
    if (adapter) adapter->Release();
    if (drawing) drawing->Release();
    const int fw = 32, fh = 24;
    std::vector<uint32_t> frame(size_t(fw) * fh, 0xFFFFFF00u);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = UINT(fw);
    td.Height = UINT(fh);
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    D3D11_SUBRESOURCE_DATA frameData = {frame.data(), UINT(fw * 4), 0};
    ID3D11Texture2D* surface = nullptr;
    IDXGIResource* resource = nullptr;
    HANDLE handle = nullptr;
    const bool shared = angle && SUCCEEDED(angle->CreateTexture2D(&td, &frameData, &surface)) &&
                        SUCCEEDED(surface->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&resource))) &&
                        SUCCEEDED(resource->GetSharedHandle(&handle));
    if (shared) {
        // (The frame finished on "ANGLE's" device before it is handed over, as glFinish leaves it.)
        D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
        ID3D11Query* done = nullptr;
        if (SUCCEEDED(angle->CreateQuery(&qd, &done))) {
            angleContext->End(done);
            angleContext->Flush();
            while (angleContext->GetData(done, nullptr, 0, 0) == S_FALSE) SwitchToThread();
            done->Release();
        }
    }
    check(shared, "no shared texture on a second device");
    // A decoder's picture, 16 x 16 of one colour, on a device.
    auto picture = [&](ID3D11Device* on, uint32_t colour) {
        std::vector<uint32_t> px(16 * 16, colour);
        D3D11_TEXTURE2D_DESC pd = {};
        pd.Width = pd.Height = 16;
        pd.MipLevels = pd.ArraySize = 1;
        pd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        pd.SampleDesc.Count = 1;
        pd.Usage = D3D11_USAGE_DEFAULT;
        pd.BindFlags = D3D11_BIND_RENDER_TARGET;
        D3D11_SUBRESOURCE_DATA data = {px.data(), 16 * 4, 0};
        ID3D11Texture2D* t = nullptr;
        if (!on || FAILED(on->CreateTexture2D(&pd, &data, &t))) t = nullptr;
        return t;
    };
    ID3D11Texture2D* oldPicture = picture(old, 0xFF00C000u);
    megler::app::GfxHost::Window window;
    window.target = windowTarget;
    window.show = windowShow;
    gfx.setWindow(window);
    const int w = 64, hgt = 48, id = 13;
    std::vector<uint32_t> memory(size_t(w) * hgt, 0), shown;
    void* cv = h->canvas_new(h->user, memory.data(), w, hgt, w * 4);
    check(cv != nullptr, "no canvas");
    megler_gfx_paint p = {};
    p.miter_limit = 4;
    p.text_size = 12;
    p.text_scale_x = 1;
    p.blend = MEGLER_GFX_BLEND_SRC_OVER;
    p.filter_mode = -1;
    // The views: white, a hole for the GL view at 8,8 (32 x 24), a red square at 48,4.
    const auto views = [&]() {
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        p.blend = MEGLER_GFX_BLEND_CLEAR;
        h->draw_rect(h->user, cv, 8, 8, 40, 32, &p, nullptr);
        p.blend = MEGLER_GFX_BLEND_SRC_OVER;
        p.color = 0xFFFF0000u;
        h->draw_rect(h->user, cv, 48, 4, 56, 12, &p, nullptr);
    };
    const unsigned before = gfx.deviceGeneration();
    if (cv && shared) {
        views();
        h->gl_place(h->user, 0, 8, 8, fw, fh, 0);
        check(h->gl_frame(h->user, 0, handle, fw, fh), "the frame was not taken before the loss");
        check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown) && (shown[20 * w + 20] & 0x00FFFFFFu) == 0x00FFFF00u && shown[6 * w + 50] == 0xFFFF0000u,
              "the window was not shown composed of the views and the frame before the loss");
        gfx.loseDevice();
        const megler::app::GfxHost::Counts lost = gfx.counts();
        check(lost.gpuLost && !gfx.device(), "the device was not taken as lost");
        check(!h->gl_frame(h->user, 1, nullptr, fw, fh), "a frame with no texture was taken");
        check(h->gl_frame(h->user, 0, handle, fw, fh), "a frame while the device is lost was refused (the core would compose the window itself for good)");
        // The next call of a canvas: a new device, and the canvas back on it.
        views();
        ID3D11Device* now = gfx.device();
        const megler::app::GfxHost::Counts after = gfx.counts();
        check(now && now != old && gfx.deviceGeneration() == before + 1 && !after.gpuLost && after.generation == before + 1,
              "no new device was made at the canvas's next call");
        snprintf(text, sizeof(text), "    devices %u then %u (%s), %s", before, gfx.deviceGeneration(), after.device, now != old ? "another device" : "the same device");
        line(text, nullptr);
        // The window shown from the canvas again, the views on the new device, the frame opened there again by its handle.
        check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown), "the window was not shown from the canvas on the new device");
        check(shown.size() == memory.size() && shown[6 * w + 50] == 0xFFFF0000u && shown[2 * w + 2] == 0xFFFFFFFFu,
              "the views are not what the window shows on the new device (red at 50,6, white at 2,2)");
        check(h->gl_frame(h->user, 0, handle, fw, fh) && readWindow(shown) && shown.size() == memory.size() && (shown[20 * w + 20] & 0x00FFFFFFu) == 0x00FFFF00u,
              "the OpenGL ES view's frame is not under the views' hole on the new device (yellow at 20,20)");
        // A decoder's picture on the lost device: not shown from there (0, read back); one on the new device: kept, and shown
        // where its view draws it.
        ID3D11Texture2D* newPicture = picture(now, 0xFF0000C0u);
        check(oldPicture && gfx.showVideoFrame(id, oldPicture, 16, 16) == 0, "a picture made on the lost device was taken on the new one");
        check(newPicture && gfx.showVideoFrame(id, newPicture, 16, 16) >= 1, "a picture made on the new device was not taken");
        h->gl_place(h->user, 0, 0, 0, 0, 0, 0);
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        h->draw_texture(h->user, cv, id, 16, 8, 48, 40, 255);
        check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown) && shown.size() == memory.size() && shown[20 * w + 30] == 0xFF0000C0u,
              "the video's picture on the new device is not where its view drew it (blue at 30,20)");
        // And the memory, brought up to date as the core does before it reads it, is the picture shown.
        h->flush(h->user, cv);
        check(memory[20 * w + 30] == 0 && memory[2 * w + 2] == 0xFFFFFFFFu,
              "the memory after a flush is not the views' picture on the new device (the video's hole at 30,20, white at 2,2)");
        h->texture_frame(h->user, id, nullptr, 0, 0);
        if (newPicture) newPicture->Release();
    }
    if (cv) h->canvas_free(h->user, cv);
    if (oldPicture) oldPicture->Release();
    if (resource) resource->Release();
    if (surface) surface->Release();
    if (angleContext) angleContext->Release();
    if (angle) angle->Release();
    old->Release();
    if (g_window.texture) g_window.texture->Release();
    g_window = TestWindow();
    return failed;
}

/// A TextureView's video under the views (GfxHost::showVideoFrame, draw_texture on the window's own canvas), as a decoder on
/// the graphics processor shows its pictures: the window has the video's picture where the view drew it, scaled up, the
/// views over it there and their own picture elsewhere; a new picture is shown composed with the views as they were last
/// shown, nothing of them drawn (showVideoFrame says 2); drawn at half its alpha it is among the views again, and no longer
/// under them (1). Moved by a drawing of the views not shown yet, a new picture is composed where the views as last shown
/// have its hole, and the drawing shown has it where it moved to; drawn on another canvas too, it stays under the window's
/// views. The pictures are textures of the device as a decoder's are, top row first. Lines to `line`; checks that failed.
int mg_gfx_windows_check_video(const megler_gfx_host* h, void (*line)(const char* text, void* user), int* checks) {
    megler::app::GfxHost& gfx = megler::app::GfxHost::shared();
    int failed = 0;
    char text[300];
    auto check = [&](bool ok, const char* what) {
        ++*checks;
        if (ok) return;
        ++failed;
        snprintf(text, sizeof(text), "  FAIL a video under the views: %s", what);
        line(text, nullptr);
    };
    line("  a TextureView's video under the views: composed with them, a new picture shown with nothing of the views drawn", nullptr);
    ID3D11Device* device = gfx.device();
    check(device != nullptr, "no device");
    if (!device) return failed;
    megler::app::GfxHost::Window window;
    window.target = windowTarget;
    window.show = windowShow;
    gfx.setWindow(window);
    // A picture of 16 x 16, one colour above and another below (to see it the right way up), as a decoder's is made.
    auto picture = [&](uint32_t top, uint32_t bottom) {
        std::vector<uint32_t> px(16 * 16);
        for (int y = 0; y < 16; y++)
            for (int x = 0; x < 16; x++) px[size_t(y) * 16 + x] = y < 8 ? top : bottom;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = 16;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        D3D11_SUBRESOURCE_DATA data = {px.data(), 16 * 4, 0};
        ID3D11Texture2D* t = nullptr;
        if (FAILED(device->CreateTexture2D(&td, &data, &t))) t = nullptr;
        return t;
    };
    ID3D11Texture2D* green = picture(0xFF00C000u, 0xFF00C0C0u);
    ID3D11Texture2D* blue = picture(0xFF0000C0u, 0xFFC0C000u);
    const int w = 64, hgt = 48, id = 9;
    std::vector<uint32_t> memory(size_t(w) * hgt, 0), shown;
    void* cv = h->canvas_new(h->user, memory.data(), w, hgt, w * 4);
    check(cv && green && blue, "no canvas or no pictures");
    if (cv && green && blue) {
        megler_gfx_paint p = {};
        p.miter_limit = 4;
        p.text_size = 12;
        p.text_scale_x = 1;
        p.blend = MEGLER_GFX_BLEND_SRC_OVER;
        p.filter_mode = -1;
        p.color = 0xFFFF0000u;
        // The window shown once from the canvas, which makes it the window's; then the first picture, which no view has drawn
        // yet: kept for its view.
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        h->present(h->user, cv, 0, 0, w, hgt);
        check(gfx.showVideoFrame(id, green, 16, 16) == 1, "a picture of a video that is under no views was not kept for its view (1)");
        // The view draws it into 16,8 - 48,40 (twice its size), and the views draw a red square over part of it.
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        h->draw_texture(h->user, cv, id, 16, 8, 48, 40, 255);
        h->draw_rect(h->user, cv, 20, 10, 28, 18, &p, nullptr);
        check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown), "the window was not shown");
        check(shown.size() == size_t(w) * hgt && shown[14 * w + 40] == 0xFF00C000u && shown[34 * w + 40] == 0xFF00C0C0u,
              "the video's picture is not where its view drew it, the right way up (green at 40,14, cyan at 40,34)");
        check(shown.size() == size_t(w) * hgt && shown[14 * w + 24] == 0xFFFF0000u, "the views are not over the video (red at 24,14)");
        check(shown.size() == size_t(w) * hgt && shown[4 * w + 4] == 0xFFFFFFFFu && shown[24 * w + 56] == 0xFFFFFFFFu,
              "the views are not the window's picture outside the video (white at 4,4 and 56,24)");
        // A new picture: shown at once, composed with the views as they were, nothing of them drawn.
        const int was = g_window.shown;
        check(gfx.showVideoFrame(id, blue, 16, 16) == 2, "a new picture of a video under the views was not shown composed (2)");
        check(g_window.shown == was + 1 && readWindow(shown) && shown[14 * w + 40] == 0xFF0000C0u && shown[34 * w + 40] == 0xFFC0C000u &&
                  shown[14 * w + 24] == 0xFFFF0000u && shown[4 * w + 4] == 0xFFFFFFFFu,
              "the new picture is not what the window shows, under the views as they were");
        // A drawing of a part of the window (a small view's animation over the video) clips the list to that part: the video is
        // still under the whole of its view, and its next picture is shown there whole.
        h->save(h->user, cv);
        h->clip_rect(h->user, cv, 20, 10, 28, 18, MEGLER_GFX_CLIP_INTERSECT);
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        h->draw_texture(h->user, cv, id, 16, 8, 48, 40, 255);
        h->draw_rect(h->user, cv, 20, 10, 28, 18, &p, nullptr);
        h->restore(h->user, cv);
        h->present(h->user, cv, 20, 10, 8, 8);
        check(gfx.showVideoFrame(id, green, 16, 16) == 2 && readWindow(shown) && shown[14 * w + 40] == 0xFF00C000u && shown[34 * w + 40] == 0xFF00C0C0u &&
                  shown[14 * w + 24] == 0xFFFF0000u,
              "after the views were drawn in a part over the video, its next picture is not shown whole under them");
        // The views drawn again without it (its view scrolled away): the video is no longer under them, and its window is the views'.
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown) && shown[14 * w + 40] == 0xFFFFFFFFu && shown[34 * w + 40] == 0xFFFFFFFFu,
              "the views drawn again without the video still show it");
        check(gfx.showVideoFrame(id, blue, 16, 16) == 1 && readWindow(shown) && shown[34 * w + 40] == 0xFFFFFFFFu,
              "a video the views no longer draw was still put under them");
        // Its view drawing it again puts it back; drawn at half its alpha it is among the views, and no longer under them.
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        h->draw_texture(h->user, cv, id, 16, 8, 48, 40, 255);
        check(h->present(h->user, cv, 0, 0, w, hgt) && gfx.showVideoFrame(id, green, 16, 16) == 2, "a video drawn again by its view was not under the views");
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        h->draw_texture(h->user, cv, id, 16, 8, 48, 40, 128);
        h->present(h->user, cv, 0, 0, w, hgt);
        check(gfx.showVideoFrame(id, green, 16, 16) == 1, "a video its view draws among the views was still taken as under them");
        // Its view moved (a pager swiped: the views drawn again with the video 4 pixels higher), and a picture comes before that
        // drawing is shown: composed where the views as last shown have its hole, not at the new place, where they have none
        // yet, leaving the old hole empty. Shown, the drawing puts it where it moved to.
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        h->draw_texture(h->user, cv, id, 16, 8, 48, 40, 255);
        check(h->present(h->user, cv, 0, 0, w, hgt) && gfx.showVideoFrame(id, green, 16, 16) == 2, "a video drawn again by its view was not under the views");
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        h->draw_texture(h->user, cv, id, 16, 4, 48, 36, 255);
        check(gfx.showVideoFrame(id, blue, 16, 16) == 2 && readWindow(shown) && shown[37 * w + 40] == 0xFFC0C000u && shown[6 * w + 40] == 0xFFFFFFFFu,
              "a picture that came while the views were drawn with the video moved is not where they were last shown with it (yellow at 40,37, white at 40,6)");
        check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown) && shown[37 * w + 40] == 0xFFFFFFFFu && shown[6 * w + 40] == 0xFF0000C0u &&
                  shown[34 * w + 40] == 0xFFC0C000u,
              "the views shown with the video moved do not have it where it moved to (blue at 40,6, yellow at 40,34, white at 40,37)");
        // Drawn on another canvas too (a bitmap an app draws the view into, as TextureView.getBitmap draws its frame): it is
        // still under the window's views, and its next picture is shown composed there.
        std::vector<uint32_t> bitmap(16 * 16, 0);
        void* snapshot = h->canvas_new(h->user, bitmap.data(), 16, 16, 16 * 4);
        if (snapshot) {
            h->draw_texture(h->user, snapshot, id, 0, 0, 16, 16, 255);
            h->flush(h->user, snapshot);
            check(bitmap[2 * 16 + 8] == 0xFF0000C0u, "the video's picture was not drawn on another canvas (blue at 8,2)");
            check(gfx.showVideoFrame(id, green, 16, 16) == 2 && readWindow(shown) && shown[6 * w + 40] == 0xFF00C000u,
                  "a video drawn on another canvas too was taken from under the window's views");
            h->canvas_free(h->user, snapshot);
        }
        h->texture_frame(h->user, id, nullptr, 0, 0);
        h->canvas_free(h->user, cv);
    }
    if (green) green->Release();
    if (blue) blue->Release();
    gfx.setWindow(megler::app::GfxHost::Window());
    if (g_window.texture) g_window.texture->Release();
    g_window = TestWindow();
    return failed;
}

/// Windows' fonts for Android's font list (GfxHost::hostFonts, megler_run_config.host_fonts): what this machine has is
/// said, and checked for what the core needs of each -- a file that opens as the core opens one and begins as a font
/// does, a face's number only in a collection, langs that fonts.xml carries (the core takes no others), no font twice --
/// and that nothing is copied where the files open. Which fonts a Windows has is its own matter: only that it has some
/// (every Windows has Segoe UI). Lines to `line`; checks that failed.
int mg_gfx_windows_check_host_fonts(void (*line)(const char* text, void* user), int* checks) {
    using megler::app::GfxHost;
    int failed = 0;
    char text[400];
    auto check = [&](bool ok, const char* what, const std::string& of) {
        ++*checks;
        if (ok) return;
        ++failed;
        snprintf(text, sizeof(text), "  FAIL Windows' fonts for Android's font list: %s (%s)", what, of.c_str());
        line(text, nullptr);
    };
    std::string said;
    const std::vector<GfxHost::HostFont> fonts = GfxHost::hostFonts(L"", false, &said);
    line(("  " + said).c_str(), nullptr);
    check(!fonts.empty(), "none found", "every Windows has Segoe UI");
    for (size_t i = 0; i < fonts.size(); i++) {
        const GfxHost::HostFont& f = fonts[i];
        std::string name;
        for (wchar_t c : f.family) name += c < 128 ? char(c) : '?';
        unsigned char magic[4] = {};
        DWORD got = 0;
        const HANDLE h = CreateFile2(f.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, nullptr);
        check(h != INVALID_HANDLE_VALUE, "a font's file does not open", name);
        if (h != INVALID_HANDLE_VALUE) {
            const bool read = ReadFile(h, magic, 4, &got, nullptr) && got == 4;
            CloseHandle(h);
            const bool collection = !memcmp(magic, "ttcf", 4);
            check(read && (collection || !memcmp(magic, "\0\1\0\0", 4) || !memcmp(magic, "OTTO", 4) || !memcmp(magic, "true", 4)),
                  "a font's file does not begin as a font does", name);
            check(collection ? f.index >= 0 : f.index == 0, "a face's number in a file that is no collection", name);
        }
        check(!f.copied, "a copy where none was asked for", name);
        bool plain = !f.langs.empty() && f.langs.size() <= 120 && f.langs.front() != ' ' && f.langs.back() != ' ';
        for (size_t k = 0; plain && k < f.langs.size(); k++) {
            const char c = f.langs[k];
            plain = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || (c == ' ' && f.langs[k + 1] != ' ');
        }
        check(plain, "langs that fonts.xml does not carry", f.langs);
        for (size_t k = 0; k < i; k++)
            check(fonts[k].index != f.index || _wcsicmp(fonts[k].path.c_str(), f.path.c_str()) != 0 || fonts[k].langs.size() + 1 + f.langs.size() > 120,
                  "a font twice", name);
    }
    return failed;
}

/// A picture kept on the graphics processor (megler_gfx_host.texture_frame and draw_texture: the WebView's draw functor, a
/// TextureView's frames) made by a device of Direct3D feature level 9_3, as ANGLE's is on a Lumia 650's Adreno 304: there
/// Direct3D shares a texture in B8G8R8A8_UNORM alone -- one in R8G8B8A8_UNORM it refuses to make shared at all, which is why
/// Megler's ANGLE shares only its BGRA8 pbuffers there (angle/0005-share-handles-feature-level-9.patch) -- with a keyed
/// mutex, as gecko-w10m's ANGLE shares them, and plainly. The shell takes each frame by its handle into a copy of its own
/// and draws it in a view's place the right way up (its rows bottom first, as OpenGL's), a new frame replacing it; nothing
/// is read back. Lines to `line`; checks that failed.
int mg_gfx_windows_check_texture_9_3(const megler_gfx_host* h, void (*line)(const char* text, void* user), int* checks) {
    megler::app::GfxHost& gfx = megler::app::GfxHost::shared();
    int failed = 0;
    char text[300];
    bool keyedRun = false;
    auto check = [&](bool ok, const char* what) {
        ++*checks;
        if (ok) return;
        ++failed;
        snprintf(text, sizeof(text), "  FAIL a picture of a device of feature level 9_3%s: %s", keyedRun ? " (a keyed mutex)" : "", what);
        line(text, nullptr);
    };
    line("  a picture kept on the graphics processor, made by a device of feature level 9_3 (megler_gfx_host.texture_frame, draw_texture)", nullptr);
    // "ANGLE's" device at 9_3, on the adapter GfxHost's is on (a texture is shared on one adapter only).
    ID3D11Device* angle = nullptr;
    ID3D11DeviceContext* angleContext = nullptr;
    IDXGIDevice* drawing = nullptr;
    IDXGIAdapter* adapter = nullptr;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_9_3;
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_9_1;
    if (gfx.device()) gfx.device()->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&drawing));
    if (drawing) drawing->GetAdapter(&adapter);
    const HRESULT made = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                           &level, 1, D3D11_SDK_VERSION, &angle, &got, &angleContext);
    if (adapter) adapter->Release();
    if (drawing) drawing->Release();
    if (FAILED(made)) {
        check(false, "no second Direct3D device at feature level 9_3");
        return failed;
    }
    check(got == D3D_FEATURE_LEVEL_9_3, "the second device is not of feature level 9_3");
    const int fw = 32, fh = 24, id = 0x40000007;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = UINT(fw);
    td.Height = UINT(fh);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    {
        // The rule the patch goes by: RGBA8 is not made shared at 9_3, with a keyed mutex or without.
        ID3D11Texture2D* rgba = nullptr;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        const HRESULT plain = angle->CreateTexture2D(&td, nullptr, &rgba);
        if (rgba) rgba->Release();
        rgba = nullptr;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        const HRESULT keyed = angle->CreateTexture2D(&td, nullptr, &rgba);
        if (rgba) rgba->Release();
        check(FAILED(plain) && FAILED(keyed), "a shared texture of R8G8B8A8 was made at 9_3 (Direct3D's rule has changed: ANGLE's patch could share more)");
    }
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    megler::app::GfxHost::Window window;
    window.target = windowTarget;
    window.show = windowShow;
    gfx.setWindow(window);
    const int w = 64, hgt = 48;
    std::vector<uint32_t> memory(size_t(w) * hgt, 0), shown, frame(size_t(fw) * fh);
    void* cv = h->canvas_new(h->user, memory.data(), w, hgt, w * 4);
    check(cv != nullptr, "no canvas");
    for (int keyed = 0; keyed < 2 && cv; keyed++) {
        keyedRun = keyed != 0;
        td.MiscFlags = keyed ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : D3D11_RESOURCE_MISC_SHARED;
        ID3D11Texture2D* surface = nullptr;
        IDXGIResource* resource = nullptr;
        IDXGIKeyedMutex* mutex = nullptr;
        HANDLE handle = nullptr;
        if (FAILED(angle->CreateTexture2D(&td, nullptr, &surface)) || FAILED(surface->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&resource))) ||
            FAILED(resource->GetSharedHandle(&handle)) || (keyed && FAILED(surface->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&mutex))))) {
            check(false, "no shared texture of B8G8R8A8 at 9_3");
            if (mutex) mutex->Release();
            if (resource) resource->Release();
            if (surface) surface->Release();
            continue;
        }
        // "ANGLE" draws holding the mutex and lets go of it for the shell, as the core does around texture_frame; what glFinish
        // does on ANGLE's side is done here with an event query.
        const auto draw = [&]() {
            if (mutex) mutex->AcquireSync(0, INFINITE);
            angleContext->UpdateSubresource(surface, 0, nullptr, frame.data(), UINT(fw * 4), 0);
            D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
            ID3D11Query* done = nullptr;
            if (SUCCEEDED(angle->CreateQuery(&qd, &done))) {
                angleContext->End(done);
                angleContext->Flush();
                while (angleContext->GetData(done, nullptr, 0, 0) == S_FALSE) SwitchToThread();
                done->Release();
            }
            if (mutex) mutex->ReleaseSync(0);
        };
        // OpenGL's rows: the first 12 are the picture's bottom, blue; the top yellow.
        for (int y = 0; y < fh; y++)
            for (int x = 0; x < fw; x++) frame[size_t(y) * fw + x] = y < fh / 2 ? 0xFF0000FFu : 0xFFFFFF00u;
        draw();
        check(h->texture_frame(h->user, id, handle, fw, fh), "the frame was not taken by its handle");
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        h->draw_texture(h->user, cv, id, 16, 8, 48, 32, 255);
        check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown), "the window was not shown");
        check(shown.size() == memory.size() && (shown[10 * w + 20] & 0x00FFFFFFu) == 0x00FFFF00u, "the picture's top (yellow) is not at its view's top");
        check(shown.size() == memory.size() && (shown[30 * w + 20] & 0x00FFFFFFu) == 0x000000FFu, "the picture's bottom (blue) is not at its view's bottom");
        check(shown.size() == memory.size() && (shown[2 * w + 2] | 0xFF000000u) == 0xFFFFFFFFu, "the views are not white beside the picture");
        if (mutex) {
            // The shell gave the mutex back after its copy: "ANGLE" may draw the next frame at once.
            check(mutex->AcquireSync(0, 0) == S_OK, "the shell kept the texture's keyed mutex");
            mutex->ReleaseSync(0);
        }
        // A new frame, green all over: the picture the view draws is the new one.
        for (uint32_t& px : frame) px = 0xFF00FF00u;
        draw();
        check(h->texture_frame(h->user, id, handle, fw, fh), "the new frame was not taken");
        h->draw_color(h->user, cv, 0xFFFFFFFFu, MEGLER_GFX_BLEND_SRC);
        h->draw_texture(h->user, cv, id, 16, 8, 48, 32, 255);
        check(h->present(h->user, cv, 0, 0, w, hgt) && readWindow(shown) && shown.size() == memory.size() && (shown[10 * w + 20] & 0x00FFFFFFu) == 0x0000FF00u &&
                  (shown[30 * w + 20] & 0x00FFFFFFu) == 0x0000FF00u,
              "the new frame (green) is not what the view draws");
        h->texture_frame(h->user, id, nullptr, 0, 0);
        if (mutex) mutex->Release();
        resource->Release();
        surface->Release();
    }
    if (cv) h->canvas_free(h->user, cv);
    angleContext->Release();
    angle->Release();
    gfx.setWindow(megler::app::GfxHost::Window());
    if (g_window.texture) g_window.texture->Release();
    g_window = TestWindow();
    return failed;
}

} // extern "C"
