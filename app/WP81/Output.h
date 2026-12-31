#pragma once

#include <windows.h>
#include <windows.ui.core.h>
#include <wrl.h>
#include <d3d11.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_3.h>
#include <xaudio2.h>
#include <string>
#include <map>
#include <memory>
#include <vector>
#include "megler.h"
#include "PhoneDisplay.h"

struct ISwapChainPanelNative;

namespace phone {
using Microsoft::WRL::ComPtr;
using ABI::Windows::UI::Core::ICoreWindow;
using std::wstring;

// Layout, hit testing and presentation share a 360-unit portrait canvas.
struct Output {
    ComPtr<ID3D11Device> device;
    ComPtr<IDXGISwapChain1> chain;
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> fonts;
    std::map<std::pair<float, bool>, ComPtr<IDWriteTextFormat>> formats;
    ComPtr<ID2D1RenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11DeviceContext> context;
    int frameWidth = 0, frameHeight = 0;
    unsigned frames = 0;
    ComPtr<ID3D11Texture2D> gpuFront;
    ComPtr<ID2D1Multithread> deviceLock;
    bool nonblocking = true;
    unsigned char gpuStreak = 0;
    unsigned retries = 0;
    unsigned canvasGeneration = 0;
    bool needsRebuild() const;
    HRESULT submit(bool worker = false);
    HRESULT displayStats(DXGI_FRAME_STATISTICS& stats);
    void uploadFrame();
    static bool frameReady();
    static void signalFrames(HANDLE);
    static unsigned producedCount();
    static void connect(megler_gfx_host& gfx, unsigned (*trim)(unsigned));
    HRESULT createDevice(ICoreWindow*, ISwapChainPanelNative*, bool shared, bool waitable, unsigned count = 2);
    static void turnTo(int rotation);
    float height = 600;
    int widthPx = 480, heightPx = 800;
    bool dirty = true;
    HRESULT create(ICoreWindow*, ISwapChainPanelNative*, bool safeStart, bool triple);
    HRESULT sizePanel(float width, float height);
    void trim();
    void label(const wstring&, float x, float y, float size, UINT32 rgb, float width = 320, float lines = 1.5f);
    bool night = true;
    UINT32 accent = 0x008a9c;
    UINT32 paper() const { return night ? 0 : 0xffffff; }
    UINT32 ink() const { return night ? 0xffffff : 0; }
    UINT32 muted() const { return night ? 0xbcbcbc : 0x555555; }
    UINT32 bar() const { return night ? 0x1f1f1f : 0xeeeeee; }
    int brightness(UINT32 rgb) const { return 299*(rgb>>16) + 587*((rgb>>8)&255) + 114*(rgb&255); }
    UINT32 onAccent() const { return brightness(accent)>145000 ? 0 : 0xffffff; }
    UINT32 highlight() const { return (night ? brightness(accent)<105000 : brightness(accent)>140000) ? ink() : accent; }
    void readTheme();
    bool takeFrame(bool upload);
    static bool reclaimBack();
    static unsigned directCount();
    bool awaitSlot(unsigned ms);
    unsigned frameSerial = 0;
    struct CloseLatency { void operator()(HANDLE h) const { CloseHandle(h); } };
    std::unique_ptr<void, CloseLatency> latency;
    bool slotReady = false;
    unsigned timeouts = 0;
    unsigned buffers = 2, queueLimit = 1;
    LONGLONG slotTicks = 0, lockTicks = 0;
    bool directTaken = false;
    HRESULT present(bool drawing = true);
    static void pixelsPart(void*, const void*, int, int, int, int, int, int, int);
    static void pixels(void*, const void*, int, int, int);
};
megler_audio_host audio();
}
