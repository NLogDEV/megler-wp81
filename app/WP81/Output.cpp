#include "Output.h"
#include <windows.ui.xaml.media.dxinterop.h>
#include "../../core/include/megler_wp81_graphics.h"
#include "player/GfxHost.h"
#include "PhoneDisplay.h"
#include <cstring>
#include <windows.ui.viewmanagement.h>
#include <wrl/wrappers/corewrappers.h>

namespace phone {
// Producers share a single latest picture with the current swap chain owner.
static SRWLOCK lock = SRWLOCK_INIT;
static std::vector<unsigned char> pending, front, scaled;
static std::vector<int> from;
static int pw, ph, turn;
static FrameChanges changes;
static volatile LONG ready;
static ComPtr<ID3D11Texture2D> picture;
static int screenW, screenH;
static bool gpuPending, refresh = true;
// The worker lends the current back buffer to one GL producer at a time.
// The frame lock seals a complete drawing before the worker takes it back.
// A busy flip, keyboard, resize or parked worker keeps the lease closed.
static ID3D11Texture2D* gameBack;
static volatile LONG offered, directFrames;
static bool inLayer, directPending, directLast;
unsigned Output::directCount() { return InterlockedCompareExchange(&directFrames, 0, 0); }

bool Output::reclaimBack() {
    InterlockedExchange(&offered, 0);
    if (!gameBack) return true;
    if (!TryAcquireSRWLockExclusive(&lock)) return false;
    ReleaseSRWLockExclusive(&lock);
    return true;
}
static decltype(megler_gfx_host::present) drawCanvas;
static decltype(megler_gfx_host::gl_frame) drawLayer;
using megler::app::GfxHost;

// D2D already serializes its calls on the shared factory. Cover external
// uses of the immediate context and DXGI with that same recursive lock.
struct DeviceGuard {
    ID2D1Multithread* guard;
    explicit DeviceGuard(ID2D1Multithread* g) : guard(g) { if (guard) guard->Enter(); }
    ~DeviceGuard() { if (guard) guard->Leave(); }
};

// Signal only the empty-to-ready transition. Detaching under the same
// lock as publication prevents SetEvent racing the handle's destruction.
static HANDLE frameEvent;
static volatile LONG produced;
void Output::signalFrames(HANDLE event) {
    AcquireSRWLockExclusive(&lock);
    frameEvent = event;
    ReleaseSRWLockExclusive(&lock);
}

static void publish() {
    InterlockedIncrement(&produced);
    if (!InterlockedExchange(&ready, 1) && frameEvent) SetEvent(frameEvent);
}

unsigned Output::producedCount() { return InterlockedCompareExchange(&produced, 0, 0); }
bool Output::frameReady() { return InterlockedCompareExchange(&ready, 0, 0) != 0; }

// Called by both canvas and GL producers while the frame lock is held.
// Preserve the complete picture between updates, including across skipped
// frames. Only the GL callback may borrow the current back buffer.
static ID3D11Texture2D* canvasTarget(void*, int w, int h) {
    if ((turn & 1 ? h : w) != screenW || (turn & 1 ? w : h) != screenH) return nullptr;
    return picture.Get();
}

// GfxHost can accept a layer before it has the views to compose over it.
// Publish only when EndDraw has actually produced a complete picture.
static void pictureReady(void*) {
    directPending = directLast = false;
    refresh = false;
    changes = {};
    gpuPending = true;
    pw = 0;
    publish();
}

static bool canvas(void* user, void* source, int x, int y, int w, int h) {
    AcquireSRWLockExclusive(&lock);
    bool shown = picture && (refresh ? drawCanvas(user,source,0,0,0,0) : drawCanvas(user,source,x,y,w,h));
    if (!shown) refresh = true;
    ReleaseSRWLockExclusive(&lock);
    return shown;
}

static bool layer(void* user, int index, void* handle, int w, int h) {
    // Only the presenter flips the chain. Returning
    // false asks the core to read back this very swap and keep composing.
    AcquireSRWLockExclusive(&lock);
    inLayer = true;
    bool taken = picture && drawLayer(user, index, handle, w, h);
    inLayer = false;
    if (!taken) refresh = true;
    ReleaseSRWLockExclusive(&lock);
    return taken;
}

static bool uploadLayer(int index, const void* pixels, int w, int h, bool bgra) {
    AcquireSRWLockExclusive(&lock);
    bool taken = picture && GfxHost::shared().phoneLayer(index, pixels, w, h, bgra);
    if (!taken) refresh = true;
    ReleaseSRWLockExclusive(&lock);
    return taken;
}

static bool snapshotViews(void* pixels, int w, int h) {
    AcquireSRWLockExclusive(&lock);
    bool copied = picture && !refresh && GfxHost::shared().phoneViews(pixels, w, h);
    ReleaseSRWLockExclusive(&lock);
    return copied;
}

void Output::connect(megler_gfx_host& gfx, unsigned (*trim)(unsigned)) {
    mg_wp81_set_gl_upload(gfx.present && gfx.gl_place && gfx.gl_frame ? uploadLayer : nullptr, snapshotViews);
    if (!gfx.present) {
        gfx.gl_frame = nullptr;
        return;
    }
    GfxHost::Window sink{};
    sink.target = canvasTarget;
    sink.phoneBack = [](int w, int h) -> ID3D11Texture2D* {
        if (!inLayer || !canvasTarget(nullptr, w, h) || !InterlockedCompareExchange(&offered, 0, 0)) return nullptr;
        return gameBack;
    };
    sink.phoneFlipped = [] {
        pictureReady(nullptr);
        directPending = directLast = true;
        InterlockedIncrement(&directFrames);
    };
    sink.phoneTurn = [] { return turn; };
    sink.phoneRefresh = [] { return refresh; };
    sink.phoneTrim = trim;
    sink.show = pictureReady;
    GfxHost::shared().setWindow(sink);
    drawCanvas = gfx.present;
    gfx.present = canvas;
    drawLayer = gfx.gl_frame;
    if (drawLayer) gfx.gl_frame = layer;
}

// Called with lock held. Keep the displayed image until its replacement.
static void resetFrames() {
    changes = {};
    directPending = directLast = false;
    gpuPending = false;
    refresh = true;
    InterlockedExchange(&ready, 0);
    pw = 0;
}

void Output::turnTo(int rotation) {
    AcquireSRWLockExclusive(&lock);
    turn = rotation;
    resetFrames();
    ReleaseSRWLockExclusive(&lock);
}

void Output::pixels(void*, const void* src, int w, int h, int stride) {
    pixelsPart(nullptr, src, w, h, stride, 0, 0, w, h);
}

void Output::pixelsPart(void*, const void* src, int w, int h, int stride, int x, int y, int dx, int dy) {
    if (!src || w <= 0 || h <= 0 || w > 4096 || h > 4096 || stride < w * 4) return;
    AcquireSRWLockExclusive(&lock);
    pending.resize(size_t(w) * h * 4);
    // A queued portrait frame can still arrive after a resize.
    int rotation = ((turn & 1) != 0) == (w > h) ? turn : 0;
    changes.copy(pending.data(), static_cast<const BYTE*>(src), w, h, stride, {x,y,dx,dy}, rotation);
    pw = rotation & 1 ? h : w;
    ph = rotation & 1 ? w : h;
    directPending = directLast = false;
    gpuPending = false;
    refresh = true;
    publish();
    ReleaseSRWLockExclusive(&lock);
}

#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) return hr_; } while (0)
HRESULT Output::create(ICoreWindow* window, ISwapChainPanelNative* panel, bool safeStart, bool triple) {
    // Some Phone drivers can render offscreen but cannot create a
    // composition chain on the video device. Retain the dedicated path.
    AcquireSRWLockExclusive(&lock);
    gameBack = nullptr;
    InterlockedExchange(&offered, 0);
    InterlockedExchange(&directFrames, 0);
    picture.Reset();
    InterlockedExchange(&produced, 0);
    resetFrames();
    ReleaseSRWLockExclusive(&lock);
    // A driver may have recovered on the render thread before Present
    // reported a loss. Never bind a new picture to the previous chain.
    GfxHost::shared().releaseWindowBack();
    if (triple && !safeStart && SUCCEEDED(createDevice(window, panel, true, true, 3))) return S_OK;
    if (!safeStart && SUCCEEDED(createDevice(window, panel, true, true))) return S_OK;
    HRESULT result = createDevice(window, panel, true, false);
    return SUCCEEDED(result) ? result : createDevice(window, panel, false, false);
}

bool Output::needsRebuild() const {
    auto& gfx = GfxHost::shared();
    if (deviceLock) return gfx.device() != device.Get();
    // A separate presentation device can stay alive during GPU recovery.
    // Retry sharing only once for each new canvas device.
    return gfx.device() && canvasGeneration != gfx.deviceGeneration();
}

HRESULT Output::createDevice(ICoreWindow* window, ISwapChainPanelNative* panel, bool shared, bool waitable, unsigned count) {
    const bool previousNight = night;
    const UINT32 previousAccent = accent;
    const int renderWidth = widthPx;
    *this = Output();
    widthPx = renderWidth;
    night = previousNight;
    accent = previousAccent;
    ABI::Windows::Foundation::Rect bounds{};
    CHECK(window->get_Bounds(&bounds));
    if (bounds.Width <= 0 || bounds.Height <= 0) return E_FAIL;
    height = 360 * bounds.Height / bounds.Width;
    heightPx = int(widthPx * height / 360 + 0.5f);
    auto& gfx = GfxHost::shared();
    canvasGeneration = gfx.deviceGeneration();
    if (shared) {
        gfx.setDrawing(GfxHost::Drawing::graphicsProcessor);
        device = gfx.phoneDevice(&factory);
        if (!device) return E_FAIL;
        CHECK(factory.As(&deviceLock));
    } else {
        auto make = [&](D3D_DRIVER_TYPE type) {
            return D3D11CreateDevice(nullptr, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     nullptr, 0, D3D11_SDK_VERSION, device.ReleaseAndGetAddressOf(), nullptr, nullptr);
        };
        if (FAILED(make(D3D_DRIVER_TYPE_HARDWARE))) CHECK(make(D3D_DRIVER_TYPE_WARP));
    }
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> dx;
    CHECK(device.As(&dxgi));
    CHECK(dxgi->GetAdapter(&adapter));
    CHECK(adapter->GetParent(IID_PPV_ARGS(&dx)));
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = widthPx;
    desc.Height = heightPx;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = buffers = count;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    if (waitable) desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    CHECK(dx->CreateSwapChainForComposition(device.Get(), &desc, nullptr, &chain));
    // Bound queued frames so a swipe is not replayed several refreshes late.
    if (waitable) {
        ComPtr<IDXGISwapChain2> pacing;
        CHECK(chain.As(&pacing));
        CHECK(pacing->SetMaximumFrameLatency(1));
        latency.reset(pacing->GetFrameLatencyWaitableObject());
        if (!latency) return E_FAIL;
    } else {
        ComPtr<IDXGIDevice1> pacing;
        if (SUCCEEDED(device.As(&pacing))) pacing->SetMaximumFrameLatency(1);
    }
    device->GetImmediateContext(&context);
    CHECK(chain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)));
    ComPtr<IDXGISurface> surface;
    CHECK(chain->GetBuffer(0, IID_PPV_ARGS(&surface)));
    if (!factory) CHECK(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf()));
    CHECK(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                              reinterpret_cast<IUnknown**>(fonts.GetAddressOf())));
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_IGNORE), widthPx * 96.f / 360, widthPx * 96.f / 360);
    CHECK(factory->CreateDxgiSurfaceRenderTarget(surface.Get(), &props, &target));
    CHECK(target->CreateSolidColorBrush(D2D1::ColorF(0xffffff), &brush));
    CHECK(panel->SetSwapChain(chain.Get()));
    CHECK(sizePanel(bounds.Width, bounds.Height));
    if (shared) {
        if (device.Get() != gfx.device()) return DXGI_ERROR_DEVICE_REMOVED;
        D3D11_TEXTURE2D_DESC image{};
        image.Width = widthPx;
        image.Height = heightPx;
        image.MipLevels = image.ArraySize = image.SampleDesc.Count = 1;
        image.Format = desc.Format;
        image.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> texture;
        HRESULT made = device->CreateTexture2D(&image, nullptr, &texture);
        if (FAILED(made)) gfx.deviceFailed("phone picture", made, device.Get());
        else {
            AcquireSRWLockExclusive(&lock);
            screenW = widthPx;
            screenH = heightPx;
            picture = texture;
            gameBack = backBuffer.Get();
            ReleaseSRWLockExclusive(&lock);
        }
    }
    return S_OK;
}

// A composition chain uses XAML layout units. Its buffer is either 480 px
// wide or the phone's raw pixel width. The same normalized coordinates are
// used by View::input, including after rotating the Android surface.
HRESULT Output::sizePanel(float width, float height) {
    if (!chain || width <= 0 || height <= 0) return S_FALSE;
    ComPtr<IDXGISwapChain2> transform;
    CHECK(chain.As(&transform));
    DXGI_MATRIX_3X2_F scale{};
    scale._11 = width / widthPx;
    scale._22 = height / heightPx;
    return transform->SetMatrixTransform(&scale);
}

void Output::trim() {
    retries = 0;
    // Keep the displayed picture and any queued upload for resume. If an
    // idle back buffer goes away, the next partial update needs a full copy.
    AcquireSRWLockExclusive(&lock);
    if (!pw) {
        std::vector<BYTE>().swap(pending);
        changes = {};
    }
    ReleaseSRWLockExclusive(&lock);
    if (gpuFront || !frames) std::vector<BYTE>().swap(front);
    std::vector<BYTE>().swap(scaled);
    std::vector<int>().swap(from);
    DeviceGuard guard(deviceLock.Get());
    ComPtr<IDXGIDevice3> dx;
    if (device && SUCCEEDED(device.As(&dx))) dx->Trim();
}

void Output::label(const wstring& s, float x, float y, float size, UINT32 rgb, float width, float lines) {
    // Rows reuse a small set of immutable sizes while scrolling.
    const bool single = lines < 2;
    auto& format = formats[{size, single}];
    if (!format && FAILED(fonts->CreateTextFormat(L"Segoe UI", nullptr, size >= 28 ? DWRITE_FONT_WEIGHT_LIGHT : DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-US", &format))) return;
    if (single && format->GetWordWrapping() != DWRITE_WORD_WRAPPING_NO_WRAP) format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    brush->SetColor(D2D1::ColorF(rgb));
    target->DrawText(s.c_str(), UINT32(s.size()), format.Get(),
        D2D1::RectF(x, y, x + width, y + lines * size), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void Output::readTheme() {
    namespace VM = ABI::Windows::UI::ViewManagement;
    ComPtr<IInspectable> object;
    ComPtr<VM::IUISettings> settings;
    Microsoft::WRL::Wrappers::HStringReference name(L"Windows.UI.ViewManagement.UISettings");
    if (SUCCEEDED(RoActivateInstance(name.Get(), &object)) && SUCCEEDED(object.As(&settings))) {
        ABI::Windows::UI::Color color{};
        auto rgb = [&]() -> UINT32 { return (color.R<<16) | (color.G<<8) | color.B; };
        // Phone 8.1 exposes these through UIElementColor. GetColorValue is Windows 10 only.
        if (SUCCEEDED(settings->UIElementColor(VM::UIElementType_PageBackground, &color)) && color.A)
            night = brightness(rgb()) < 128000;
        else if (SUCCEEDED(settings->UIElementColor(VM::UIElementType_TextHigh, &color)) && color.A)
            night = brightness(rgb()) >= 128000;
        if (SUCCEEDED(settings->UIElementColor(VM::UIElementType_AccentColor, &color)) && color.A)
            accent = rgb();
    }
    megler_set_theme(0xff000000u | accent, night);
    dirty = true;
}

bool Output::takeFrame(bool upload) {
    if (!frameReady()) return false;
    LARGE_INTEGER start{}, end{};
    if (upload) QueryPerformanceCounter(&start);
    AcquireSRWLockExclusive(&lock);
    if (upload) {
        QueryPerformanceCounter(&end);
        lockTicks += end.QuadPart - start.QuadPart;
    }
    InterlockedExchange(&offered, 0);
    InterlockedExchange(&ready, 0);
    std::vector<BYTE> retired;
    frameSerial = produced;
    directTaken = upload && directPending;
    int w = pw, h = ph;
    if (gpuPending) {
        gpuPending = false;
        gpuFront = picture;
        if (directPending) {
            // The UI may have to redraw the keyboard over this picture.
            if (!upload) {
                DeviceGuard guard(deviceLock.Get());
                context->CopyResource(gpuFront.Get(), backBuffer.Get());
                directLast = false;
            }
            directPending = false;
        } else if (upload) {
            DeviceGuard guard(deviceLock.Get());
            context->CopyResource(backBuffer.Get(), gpuFront.Get());
        }
        w = screenW;
        h = screenH;
        // Avoid churning buffers on short transitions. After a sustained
        // run on the GPU we can give both CPU pictures back. Invalidate
        // damage history before accepting another partial CPU update.
        if (gpuStreak < 60 && ++gpuStreak == 60) {
            retired.swap(pending);
            changes = {};
        }
    } else if (w) {
        gpuStreak = 0;
        gpuFront.Reset();
        front.swap(pending);
        changes.swapped();
        pw = 0;
    }
    ReleaseSRWLockExclusive(&lock);
    if (gpuStreak == 60 && (front.capacity() || scaled.capacity())) {
        std::vector<BYTE>().swap(front);
        std::vector<BYTE>().swap(scaled);
        std::vector<int>().swap(from);
    }
    if (w) {
        frameWidth = w;
        frameHeight = h;
        if (upload && !gpuFront) uploadFrame();
    }
    return w != 0;
}

void Output::uploadFrame() {
    if (gpuFront) {
        // Only our retained picture has known contents. DXGI can supply a
        // different buffer after a flip, visibility change or composition.
        // Copy the complete picture while the producer cannot update it.
        AcquireSRWLockExclusive(&lock);
        if (directLast && !pw && !gpuPending && !GfxHost::shared().phoneRestore())
            mg_wp81_redraw();
        if (gpuPending) {
            frameSerial = produced;
            gpuPending = false;
            InterlockedExchange(&ready, 0);
        }
        {
            DeviceGuard guard(deviceLock.Get());
            context->CopyResource(backBuffer.Get(), gpuFront.Get());
        }
        ReleaseSRWLockExclusive(&lock);
        return;
    }
    // BGRA, top row first. Transfer straight to the swap chain, avoiding
    // a second bitmap, its alpha conversion and its DPI-dependent draw.
    const BYTE* src = front.data();
    if (frameWidth != widthPx || frameHeight != heightPx) {
        scaled.resize(size_t(widthPx) * heightPx * 4);
        // Divide once per column instead of once per pixel.
        from.resize(widthPx);
        for (int x=0;x<widthPx;++x) from[x]=(x*frameWidth/widthPx)*4;
        for (int y = 0; y < heightPx; ++y) {
            auto row = src + size_t(y * frameHeight / heightPx) * frameWidth * 4;
            for (int x = 0; x < widthPx; ++x)
                memcpy(scaled.data() + (size_t(y) * widthPx + x) * 4, row + from[x], 4);
        }
        src = scaled.data();
    }
    DeviceGuard guard(deviceLock.Get());
    context->UpdateSubresource(backBuffer.Get(), 0, nullptr, src, widthPx * 4, 0);
}

HRESULT Output::present(bool drawing) {
    if (drawing) {
        CHECK(target->EndDraw());
    }
    dirty = false;
    return submit();
}

// A latency slot is permission to submit, not proof of scanout. Wait
// without holding the frame or device lock, before sampling the picture.
// Some Phone drivers expose the interface but never signal the event.
bool Output::awaitSlot(unsigned ms) {
    if (!latency || slotReady) return true;
    LARGE_INTEGER start{}, end{};
    if (ms) QueryPerformanceCounter(&start);
    DWORD result = WaitForSingleObjectEx(latency.get(), ms, FALSE);
    if (ms) {
        QueryPerformanceCounter(&end);
        slotTicks += end.QuadPart - start.QuadPart;
    }
    if (result == WAIT_OBJECT_0) {
        timeouts = 0;
        slotReady = true;
    } else if (result == WAIT_TIMEOUT && ++timeouts < 6) {
        return false;
    } else {
        latency.reset();
    }
    return true;
}

HRESULT Output::displayStats(DXGI_FRAME_STATISTICS& stats) {
    DeviceGuard guard(deviceLock.Get());
    return chain->GetFrameStatistics(&stats);
}

HRESULT Output::submit(bool worker) {
    if (!awaitSlot(0)) {
        ++retries;
        return S_FALSE;
    }
    // A busy swap chain must not hold the render thread's D2D lock for
    // the whole refresh. Retry the prepared buffer after pumping input.
    DeviceGuard guard(deviceLock.Get());
    // Allow two outstanding flips only for a sustained fullscreen GL
    // stream. Restore low latency on returning to overlays or app views.
    if (buffers == 3 && latency) {
        const unsigned desired = worker && directTaken ? 2 : 1;
        if (queueLimit != desired) {
            ComPtr<IDXGISwapChain2> pacing;
            if (SUCCEEDED(chain.As(&pacing)) && SUCCEEDED(pacing->SetMaximumFrameLatency(desired)))
                queueLimit = desired;
        }
    }
    HRESULT hr = chain->Present(1, nonblocking ? DXGI_PRESENT_DO_NOT_WAIT : 0);
    if (nonblocking && (hr == DXGI_ERROR_INVALID_CALL || hr == DXGI_ERROR_UNSUPPORTED || hr == E_INVALIDARG)) {
        nonblocking = false;
        // A driver can stop accepting nonblocking flips after startup.
        // Hand the prepared buffer back to XAML before a blocking retry.
        if (worker) {
            ++retries;
            return S_FALSE;
        }
        hr = chain->Present(1, 0);
    }
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING && nonblocking) {
        // Never turn back-pressure into a blocking Present while the
        // device lock is held. Rebuild a persistently stuck chain.
        if (++retries < 500) return S_FALSE;
        hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    if (worker && hr == S_OK && gameBack) InterlockedExchange(&offered, 1);
    slotReady = false;
    retries = 0;
    return hr;
}

// The mixer calls these serially. XAudio borrows each buffer until it is consumed.
struct Sound {
    ComPtr<IXAudio2> engine;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* voice = nullptr;
    std::vector<short> slots[5];
    int next = 0;
    static bool open(void* context, int rate) {
        auto& s = *static_cast<Sound*>(context);
        WAVEFORMATEX fmt = {WAVE_FORMAT_PCM, 2, DWORD(rate), DWORD(rate * 4), 4, 16, 0};
        return SUCCEEDED(XAudio2Create(&s.engine, 0, XAUDIO2_DEFAULT_PROCESSOR)) &&
               SUCCEEDED(s.engine->CreateMasteringVoice(&s.master)) &&
               SUCCEEDED(s.engine->CreateSourceVoice(&s.voice, &fmt)) && SUCCEEDED(s.voice->Start());
    }
    static void write(void* context, const int16_t* samples, int n) {
        auto& s = *static_cast<Sound*>(context);
        XAUDIO2_VOICE_STATE state{};
        for (int i = 0; ; ++i) {
            s.voice->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
            if (state.BuffersQueued < 5) break;
            if (i >= 100) return;
            Sleep(2);
        }
        auto& slot = s.slots[s.next];
        slot.assign(samples, samples + n * 2);
        XAUDIO2_BUFFER b{};
        b.AudioBytes = n * 4;
        b.pAudioData = reinterpret_cast<const BYTE*>(slot.data());
        if (SUCCEEDED(s.voice->SubmitSourceBuffer(&b))) s.next = (s.next + 1) % 5;
    }
};

megler_audio_host audio() {
    static Sound* sound = new Sound;
    return {sound, Sound::open, Sound::write, nullptr, nullptr};
}
}
