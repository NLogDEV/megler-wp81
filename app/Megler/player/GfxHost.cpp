// megler_gfx_host over Direct2D, DirectWrite and WIC (GfxHost.h says how, and
// on which threads). Plain COM: no WinRT, no precompiled header, so that the
// same file builds into the shell and into the core's test program.
//
// WHAT IS NOT AS megler.h SAYS, each of which says so once in the log when an
// app first asks for it:
//
//   - A colour glyph (an emoji) is drawn in its own colours only when it is
//     filled in the paint's colour and laid over the picture (SRC_OVER, no
//     shader, no stroke, no fake bold). Drawn any other way it is the
//     glyph's shape in the paint's colour or the shader's. Its colours are
//     those of the font's first palette at the paint's alpha; a colour
//     filter does not reach them.
//   - A shadow under a bitmap is the shadow of the rectangle it is drawn
//     into, not of the picture's own shape.
//   - A hairline, where Direct2D has no ID2D1Factory1 (it has on every
//     Windows 10): as wide as a pixel is under the matrix's mean scale,
//     which is not one pixel under a matrix that stretches one way.
//   - A transfer mode or a colour filter's mode whose number is not one of
//     the nineteen: drawn as SRC_OVER, the filter left out. A coordinate
//     that is no number, or beyond a thousand million: the call draws
//     nothing.
//
// And what megler.h leaves open, decided here:
//
//   - A rectangle clip under a matrix that keeps rectangles upright is whole
//     pixels: those whose centres are in it (Android's clipRect is not
//     smoothed). A clip by a turned rectangle or by a path is smoothed.
//   - save_layer's bounds are taken as their box in pixels, under any matrix.
//   - What is drawn into a layer is in the layer's own picture until its
//     restore: a flush while a layer is open puts into the memory what was
//     drawn outside it.
//   - A line feed, a carriage return and the other control characters of a
//     run take no room; a tab takes a space's.
//   - A "character" for letter spacing is DirectWrite's cluster: half the
//     spacing before it and half after, once for a surrogate pair.
//   - Fake bold is a stroke of a twenty-fourth of the text's size round the
//     glyphs' outlines, as the original has it; it and a paint's stroke
//     widen text_bounds and leave the advances as they are.
//   - text_bounds of a slanted run is the box of each glyph's own box
//     slanted: never smaller than the ink, and wider than it by at most the
//     slant times a glyph's height.
//   - A shadow's blur under a matrix that stretches one way grows by the
//     matrix's mean scale both ways, and stops at the widest blur an
//     unscaled canvas can ask for.
//   - A bitmap's rectangle has smoothed edges when the paint asks for
//     smoothing, whatever the sampling.
//   - A partly covered pixel of a smoothed edge, for the transfer modes that
//     can take colour away (CLEAR, SRC, SRC_IN, DST_IN, SRC_OUT, DST_ATOP,
//     MODULATE), is mixed by its coverage as megler.h says; for the others the
//     source is weighted by the coverage, which is the same thing for every
//     one of them but PLUS, where it differs by less than a step.
//
// ON THE GRAPHICS PROCESSOR (GfxHost.h says how the memory and the
// processor's picture are kept one). Every drawing call is put onto the
// picture in one of three ways:
//
//   - By Direct2D, as in memory: shapes, text and bitmaps laid over the
//     picture (SRC_OVER) in a colour or through a linear, radial or bitmap
//     brush, clipped by a rectangle or a geometric layer.
//   - By Direct2D on the processor where memory needed this file's
//     arithmetic, as the same formula ("Putting a drawing together on the
//     graphics processor" below):
//       drawColor           SRC and CLEAR within a rectangle clip, and an
//                           opaque SRC_OVER: Clear under an axis-aligned clip.
//                           SRC_OVER: a filled rectangle under the clip.
//       a layer's restore   SRC_OVER: DrawBitmap at the layer's alpha under
//                           the clip at the save.
//       transfer modes      the call's colours times its coverage (the
//                           shape's smoothed edge and the clip's) drawn into
//                           a work bitmap of the canvas's own, A; then
//                           DST_OVER, DST_OUT, SRC_ATOP, XOR, PLUS:
//                             DrawImage of A with that composite mode, which
//                             leaves the picture as it is where A is nothing,
//                             as megler.h's table does;
//                           SCREEN, OVERLAY, DARKEN, LIGHTEN: Direct2D's
//                             Blend effect over a copy of the box, whose
//                             formula is megler.h's for these four;
//                           CLEAR, SRC, SRC_IN, DST_IN, SRC_OUT, DST_ATOP,
//                             MODULATE, which take colour away where a pixel
//                             is partly covered: D * (1 - coverage) + the
//                             mode of A and D (Composite and
//                             ArithmeticComposite effects over a copy of the
//                             box), copied into the box. Every one of these
//                             is linear in the source, so the mode of A is
//                             the mode of the colour times the coverage.
//                           A layer by such a mode is its box at its alpha
//                           (ColorMatrix) as A, cut by a clip that is a path.
//       colour filters      on a shader's colours: the shader drawn over the
//                           box at the paint's alpha, then fifteen of the
//                           modes as a ColorMatrix (with the filter's colour
//                           fixed, each is a sum of the colour, its alpha
//                           and a constant), OVERLAY, DARKEN and LIGHTEN as
//                           the Blend effect with a Flood; then cut by the
//                           shape's coverage. On a bitmap's pixels: a copy of
//                           the bitmap made in memory, as in memory, and kept
//                           on the processor under the bitmap's id and
//                           version and the tint (a tinted icon is tinted and
//                           uploaded once).
//       sweep gradients     their colours over the box worked out in memory
//                           (Direct2D has no such brush) and uploaded, then
//                           as a shader's colours.
//       fill and stroke     that overlap, not opaque: the colours cut once by
//                           the coverage of both.
//       shadows             the call's coverage through the GaussianBlur
//                           effect, moved, cut by the clip, in the shadow's
//                           colour.
//   - Through memory, for what is left: where a work bitmap cannot be made
//     (a box larger than the device's bitmaps) or an effect fails, the box
//     the call can change is read back, the call is put on by this file's
//     arithmetic as in memory, and the box is uploaded again. Nothing in the
//     scenes or the test apps' drawing comes this way.
//
// What differs from drawing in memory, all of it seen in the scenes'
// pictures against those drawn in memory (tools/build-tests.sh win):
//   - The edges of smoothed shapes, strokes and glyph outlines (text drawn as
//     glyph runs is the same pixel for pixel): the processor's rasterizer
//     covers an edge pixel a little differently from the software one, by
//     up to a few dozen steps on a pixel, and only on the edge.
//   - Bitmaps scaled with smooth sampling: the processor's bilinear
//     filtering weighs neighbours in coarser steps, which shows where the
//     picture itself has a sharp edge.
//   - Blending and effects work in floating point and round to whole 255ths
//     at the end of each step, where this file's arithmetic rounds every
//     product: the nineteen modes, as drawing calls, layers, drawColor and
//     colour filters, are within a step of megler.h's table (the scenes' check
//     allows two). OVERLAY's choice between its two formulas can fall the
//     other way on a pixel where 2*D is Da to within rounding.
//   - A shadow's blur is Direct2D's Gaussian at its quality setting: within a
//     few steps of this file's.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <objbase.h>

#include <d2d1_1.h>
#include <d2d1_1helper.h>
#include <d3d11.h>
#include <dwrite_2.h>
#include <wincodec.h>

#include "player/GfxHost.h"
#ifdef MG_WP81
#include "megler_wp81_graphics.h"
#include "../../WP81/PhoneDisplay.h"
#endif
#include "player/TextRunCache.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace megler::app {

namespace {

using D2D1::Matrix3x2F;

// MARK: COM, in the small

/// A reference to a COM object.
template <class T> class Ref {
public:
    Ref() = default;
    Ref(const Ref& other) : p_(other.p_) {
        if (p_) p_->AddRef();
    }
    Ref(Ref&& other) noexcept : p_(other.p_) { other.p_ = nullptr; }
    /// A reference to the same object as one of a class derived from T.
    template <class U> Ref(const Ref<U>& other) : p_(other.get()) {
        if (p_) p_->AddRef();
    }
    ~Ref() {
        if (p_) p_->Release();
    }
    Ref& operator=(const Ref& other) {
        if (other.p_) other.p_->AddRef();
        if (p_) p_->Release();
        p_ = other.p_;
        return *this;
    }
    Ref& operator=(Ref&& other) noexcept {
        if (this != &other) {
            if (p_) p_->Release();
            p_ = other.p_;
            other.p_ = nullptr;
        }
        return *this;
    }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    void reset() {
        if (p_) p_->Release();
        p_ = nullptr;
    }
    /// For a function that returns an object through a T**.
    T** put() {
        reset();
        return &p_;
    }
    /// Takes over a reference the caller holds.
    void attach(T* p) {
        reset();
        p_ = p;
    }
    template <class U> Ref<U> as() const {
        Ref<U> out;
        if (p_ && FAILED(p_->QueryInterface(__uuidof(U), reinterpret_cast<void**>(out.put())))) out.reset();
        return out;
    }

private:
    T* p_ = nullptr;
};

/// The reference count of an object of this file's that is handed to COM.
class Counted {
public:
    virtual ~Counted() = default;
    ULONG addRef() { return ULONG(InterlockedIncrement(&refs_)); }
    ULONG release() {
        const LONG left = InterlockedDecrement(&refs_);
        if (!left) delete this;
        return ULONG(left);
    }

private:
    LONG refs_ = 1;
};

// WIC's identifiers, written out: they live in libraries the shell does not
// link (uuid.lib, windowscodecs.lib). The values are wincodec.h's.
const GUID wicFactory1 = {0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
const GUID wicFactory2 = {0x317d06e8, 0x5f24, 0x433d, {0xbd, 0xf7, 0x79, 0xce, 0x68, 0xd8, 0xab, 0xc2}};
const GUID wic24bppBGR = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0c}};
const GUID wic32bppBGRA = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f}};
const GUID wic32bppPBGRA = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x10}};
const GUID wicPng = {0x1b7cfaf4, 0x713f, 0x473c, {0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf}};
const GUID wicJpeg = {0x19e4a5aa, 0x5662, 0x4fc5, {0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57}};

// Direct2D's built-in effects, likewise (d2d1effects.h's values; dxguid.lib is not linked).
const GUID effectArithmetic = {0xfc151437, 0x049a, 0x4784, {0xa2, 0x4a, 0xf1, 0xc4, 0xda, 0xf2, 0x09, 0x87}};
const GUID effectBlend = {0x81c5b77b, 0x13f8, 0x4cdd, {0xad, 0x20, 0xc8, 0x90, 0x54, 0x7a, 0xc6, 0x5d}};
const GUID effectColorMatrix = {0x921f03d6, 0x641c, 0x47df, {0x85, 0x2d, 0xb4, 0xbb, 0x61, 0x53, 0xae, 0x11}};
const GUID effectComposite = {0x48fc9f51, 0xf6ac, 0x48f1, {0x8b, 0x58, 0x3b, 0x28, 0xac, 0x46, 0xf7, 0x6d}};
const GUID effectFlood = {0x61c23c20, 0xae69, 0x4d8e, {0x94, 0xcf, 0x50, 0x07, 0x8d, 0xf6, 0x38, 0xf2}};
const GUID effectGaussianBlur = {0x1feb6d69, 0x2fe6, 0x4ac9, {0x8c, 0x58, 0x1d, 0x7f, 0x93, 0xe7, 0xa6, 0xa5}};
const GUID effectCrop = {0xe23f7110, 0x0e9a, 0x4324, {0xaf, 0x47, 0x6a, 0x2c, 0x0c, 0x46, 0xf3, 0x5b}};

// MARK: The log

struct Typeface;
struct Surface;
struct GpuContext;

/// A Direct3D 11 device of the graphics processor's and Direct2D's device on it: what canvases on the graphics processor
/// are drawn with, and what everything made for them there belongs to. One is the current one (State::dev). A lost one is
/// replaced by a new one (recoverGpu) and kept, everything this file kept of it let go of, for whatever still holds an
/// object of it: a thread may be in a call with it, and the device is not for another to free under that thread.
struct GpuDevice {
    uint32_t generation = 0;          // 1 for the first device, one more for each made after a loss
    Ref<ID3D11Device> d3d;
    Ref<ID2D1Device> d2dDevice;
    Ref<ID2D1DeviceContext> resource; // makes what several canvases share: a shader's brush, kept bitmaps
    UINT32 maxSize = 4096;            // the largest bitmap the device takes, each way
    std::string name;                 // the adapter's, for the log
    bool videoSupport = false;        // made with D3D11_CREATE_DEVICE_VIDEO_SUPPORT (decoders and the video processor on it)
    uint64_t madeAt = 0;              // ticksNow() as it was made
};

/// A bitmap of the core's kept on the graphics processor (draw_bitmap,
/// shader_bitmap), under its megler_gfx_image id.
struct Kept {
    uint32_t version = 0;
    Ref<ID2D1Bitmap1> bitmap;
    uint64_t bytes = 0;
    uint64_t used = 0; // when it was last drawn, by keptClock
    const GpuDevice* dev = nullptr; // the device it is on
};

/// Everything of the host's that outlives a call.
struct State {
    // The log.
    std::mutex logMutex;
    GfxHost::LineFn line = nullptr;
    void* lineUser = nullptr;
    std::set<std::string> said;

    // Direct2D and DirectWrite: made at the first call, under startMutex.
    std::mutex startMutex;
    std::atomic<int> started{0}; // 0 not tried, 1 there, -1 cannot be
    bool copyingAsked = false;
    bool copying = false;

    // The graphics processor (GfxHost.h): made at the first call too. `gpu`
    // is set once, before any canvas is made: canvases are drawn there. `dev`
    // is the device they are drawn with; `gpuLost` is set by whichever thread
    // finds it gone, and cleared once a new one is made ("A lost device").
    GfxHost::Drawing drawingAsked = GfxHost::Drawing::graphicsProcessor;
    bool gpu = false;
    std::atomic<bool> gpuLost{false};
    std::atomic<GpuDevice*> dev{nullptr};
    // A lost device made again (recoverGpu), under recoverMutex; the losses counted under lossMutex.
    std::mutex recoverMutex, lossMutex;
    std::vector<GpuDevice*> retired;     // devices lost and replaced, kept for whatever still holds their objects (recoverMutex)
    std::atomic<uint64_t> recoverAt{0};  // ticksNow() before which no new device is tried
    std::atomic<bool> gaveUp{false};     // lost too often: everything is drawn in memory for the rest of the process
    int lostInRow = 0;                   // losses and failed tries in a row, each soon after the device before was made (lossMutex)
    int recoveries = 0;                  // devices made after a loss, in the process (lossMutex)
    uint64_t lostAtTicks = 0;            // when the device last was found lost (lossMutex)
    uint32_t recoveryUnitMs = 1000;      // the unit the waits between tries are in (GfxHost::setRecoveryDelays)
    bool videoUnder = true;              // a TextureView's video drawn on the window's canvas goes under the views (setVideoUnder)
#if !MG_MOBILE_GRAPHICS
    std::atomic<bool> xboxSharedFrames{false};      // require a confirmed handoff for shared textures on Xbox
#endif
    bool copyFrames = false;             // every OpenGL ES frame copied, none drawn from its texture as it is (setCopyFrames)
    // The videos under the views, for the line about them every 5 s (sayStats), each counted as it happens and said as the
    // last line had it (videoSaid, statsMutex): what a flicker of a video comes from shows there, without a line a picture.
    enum VideoCount {
        videoPlaced,      // places taken as the views were drawn (drawTexture)
        videoComposed,    // pictures composed with the views as last shown, nothing of them drawn (showVideoFrame)
        videoAhead,       // ... of them while a drawing of the views under way had the video elsewhere (composed where the views shown have it)
        videoMoved,       // places moved or grown when the drawing that took them was shown (takePlaces)
        videoGone,        // videos given up when a drawing was shown: the views drawn where they were, without them
        videoForgotten,   // videos let go with their textures (texture_frame's NULL: the view's surface gone)
        videoLeft,        // pictures of a video not under the views: left to its view to draw (showVideoFrame's 1)
        videoEmpty,       // holes composed with no picture of the video in them (composeWindow): shown empty
        videoAmongOther,  // a decoder's pictures drawn among the views (drawTexture): on another canvas than the window's,
        videoAmongLayer,  // ... into a layer of the window's,
        videoAmongAlpha,  // ... translucent,
        videoAmongShape,  // ... through a clip of a shape,
        videoAmongTurned, // ... turned or mirrored,
        videoAmongFlag,   // ... as the flag that keeps videos among the views asks (setVideoUnder)
        videoCounts
    };
    std::atomic<uint64_t> videoCount[videoCounts] = {};
    uint64_t videoSaid[videoCounts] = {};
    // Contexts and target bitmaps of canvases that are gone, for the next ones (gpuMutex), all of them of the device
    // `freeDev`: those of another are let go of.
    std::mutex gpuMutex;
    std::vector<GpuContext*> freeContexts;
    std::vector<Ref<ID2D1Bitmap1>> freeTargets, freeReadables;
    uint64_t freeBytes = 0;
    const GpuDevice* freeDev = nullptr;
    // Bitmaps of the core's kept on the processor (keptMutex), and how many bytes of them there are; and the same through
    // a colour filter at a paint's alpha (a tinted icon), under the bitmap's id and what tinted it.
    std::mutex keptMutex;
    std::unordered_map<uint32_t, Kept> kept;
    struct TintKey {
        uint32_t id, colour;
        int mode;
        uint32_t alpha;
        bool operator==(const TintKey& o) const { return id == o.id && colour == o.colour && mode == o.mode && alpha == o.alpha; }
    };
    struct TintHash {
        size_t operator()(const TintKey& k) const {
            uint64_t h = (uint64_t(k.id) << 32 | k.colour) * 0x9E3779B97F4A7C15ull;
            return size_t(h ^ (h >> 29) ^ (uint64_t(k.mode) << 8 | k.alpha));
        }
    };
    std::unordered_map<TintKey, Kept, TintHash> tinted;
    uint64_t keptBytes = 0, keptClock = 0;
    // Shadows laid, kept for the next time the same ink throws the same one (gpuShadowKept), under shadowMutex.
    std::mutex shadowMutex;
    struct KeptShadow {
        std::vector<uint8_t> key;
        Ref<ID2D1Bitmap1> bitmap;
        int ox = 0, oy = 0, w = 0, h = 0; // where its pixels lie from the ink's whole-pixel origin
        uint64_t used = 0;
        const GpuDevice* dev = nullptr;   // the device its bitmap is on
    };
    std::unordered_map<uint64_t, KeptShadow> shadows;
    uint64_t shadowBytes = 0, shadowClock = 0;
    std::atomic<uint64_t> shadowsMade{0}, shadowsReused{0};
    // Where a window's picture is shown without the memory (GfxHost::setWindow, present), and the target bitmap over
    // its texture, made for the texture it last gave (windowMutex).
    std::mutex windowMutex;
    GfxHost::Window window;
    ID3D11Texture2D* windowTexture = nullptr;
    Ref<ID2D1Bitmap1> windowBitmap;
    const GpuDevice* windowDev = nullptr; // the device windowBitmap was made by
    uint64_t windowCanvas = 0; // the serial of the canvas whose picture was shown last
    // ... and the one over the swap chain's back buffer, where the picture is drawn straight in (GfxHost::Window::back).
    ID3D11Texture2D* backTexture = nullptr;
    Ref<ID2D1Bitmap1> backBitmap;
    const GpuDevice* backDev = nullptr;
    /// The last picture went straight into the back buffer: the target texture does not have it (any thread).
    std::atomic<bool> windowDirect{false};
    /// The flag gfx-profile (GfxHost::setProfiling, "The calls profiled"), and the thread that shows the window's pictures.
    std::atomic<bool> profiling{false};
    /// The flag trace-text (GfxHost::setTraceText): short runs of text drawn, each the first time, as drawText found them.
    std::atomic<bool> traceText{false};
    std::atomic<int> textTraced{0};
    /// The flag trace-text-gpu (GfxHost::setTraceTextGpu): each short run of big text drawn on the graphics processor and
    /// what became of its pixels ("The flag trace-text-gpu").
    std::atomic<bool> traceTextGpu{false};
    std::atomic<int> textGpuLines{0};
    /// Which glyphs on the graphics processor are filled as their outlines (GfxHost::setTextOutlines, drawGlyphs): 0 the
    /// big ones, 1 all (the flag gfx-text-outline), 2 none (gfx-text-glyph-runs).
    std::atomic<int> textOutlines{0};
    // Addresses short (trimGraphicsCaches): whether to cut what is kept, and whether it is cut now.
    std::atomic<bool> addressTrim{true};
    std::atomic<unsigned> trimmed{0};
    uint32_t largestMb = 0; // statsMutex, refreshed only with the full address scan
#ifdef MG_WP81
    uint64_t nextBudgetCheck = 0; // statsMutex
    std::atomic<uint64_t> oomUntil{0};
    bool releasedLostCaches = false; // recoverMutex
#endif
    std::atomic<DWORD> presentThread{0};
    /// Clips found to be one rounded rectangle (clipPath), and the drawings under such clips: with the box alone, filled
    /// through the rectangle (fillThroughRound), with a layer.
    std::atomic<uint64_t> roundClips{0}, roundUses[3] = {};
    std::atomic<uint64_t> canvasSerial{1};
    std::atomic<uint64_t> glFrames{0}, glWaitTicks{0}; // OpenGL ES frames taken (gl_frame), and the waits for their copies
    // ... of them, frames in turn from a surface's textures (Mesa's ring) whose copy of the frame before was waited for, and of
    // those, the copies not done by then: the texture would have been drawn into while it was being copied.
    std::atomic<uint64_t> glTurnWaited{0}, glTurnLate{0};
    Ref<ID2D1Factory> d2d;
    Ref<ID2D1Factory1> d2d1;
    Ref<IDWriteFactory> dwrite;
    Ref<IDWriteFactory2> dwrite2;
    Ref<IDWriteFontCollection> systemFonts;
    std::wstring locale;
    Typeface* defaultFace = nullptr;
    /// A render target of one pixel: brushes and bitmaps that several
    /// canvases use (a shader's) are made by it. Software render targets of
    /// one factory share what they make.
    Surface* resource = nullptr;
    uint32_t resourcePixel = 0;

    // WIC: made at the first image.
    std::mutex wicMutex;
    int wicState = 0;
    Ref<IWICImagingFactory> wic;

    // Stroke styles, by what they are.
    std::mutex strokeMutex;
    std::unordered_map<uint64_t, Ref<ID2D1StrokeStyle>> strokes;
    // Gradients' collections of stops, by what made them, their extend mode and their stops (gradientStops).
    std::mutex gradientMutex;
    std::unordered_map<std::string, Ref<ID2D1GradientStopCollection>> gradients;

    // Fonts out of an app's bytes.
    std::mutex fontMutex;
    bool fontLoadersRegistered = false;
    uint64_t nextFontKey = 1;
    std::unordered_map<uint64_t, std::shared_ptr<std::vector<uint8_t>>> fontData;

    // Android's own fonts (GfxHost::setFontFolder): a collection for each of Android's families, made when first asked for.
    struct AndroidFamily {
        bool tried = false;
        Ref<IDWriteFontCollection> collection; // null: its files are not there, and the system's fonts stand in
        std::wstring family;                   // as DirectWrite calls it
        DWRITE_FONT_STRETCH stretch = DWRITE_FONT_STRETCH_NORMAL;
    };
    std::wstring fontFolder; // set before the first drawing, read without a lock after
    std::mutex androidMutex; // what follows
    int folderLoaderState = 0; // 0 not registered, 1 registered, -1 DirectWrite would not
    AndroidFamily androidFamilies[8];

    std::atomic<uint64_t> clipSerial{1};
    std::atomic<uint64_t> canvases{0}, sessions{0}, direct{0}, composed{0}, layers{0}, runsShaped{0}, runsReused{0}, notes{0}, partTargets{0};
    std::atomic<uint64_t> layerBlurs{0}; // layers put onto the picture blurred (save_layer_blur)
    std::atomic<uint64_t> layerPixels{0}; // the layers' extents, each cleared, drawn into and laid onto the picture
    // Where the drawing's time goes, in performance-counter ticks, and how much it moved: a line in the log every 5 s
    // while an app draws (noteDrawing).
    std::atomic<uint64_t> targetsMade{0}, makeTicks{0}, endTicks{0}, composeTicks{0}, composedPixels{0}, sessionPixels{0};
    // On the graphics processor: the memory uploaded, read back (the wait for the processor counted in), the calls
    // put on by Direct2D's effects and through memory, and the kept bitmaps made and drawn again.
    std::atomic<uint64_t> uploads{0}, uploadPixels{0}, uploadTicks{0}, readBacks{0}, readBackPixels{0}, readBackTicks{0}, byEffects{0},
        throughMemory{0}, keptMade{0}, keptReused{0};
    // ... and the window's pictures shown without the memory, and the read-backs of such a window's canvas, which come only
    // when something reads its memory.
    std::atomic<uint64_t> shown{0}, showTicks{0}, windowReadBacks{0}, windowReadBackPixels{0}, windowReadBackTicks{0};
    // The bitmaps on the graphics processor that canvases draw in and read back through (gpuBitmap) and live now, and their
    // bytes: told by each one's surface as it goes (GpuTracker), for what of the graphics memory the drawing holds.
    std::atomic<int64_t> targetsLive{0}, targetBytesLive{0};
    // The drawings on the graphics processor ended (EndDraw), by what ended them, and the time in each: Yandex Maps' frames
    // ended some 21 a frame, 2 ms each (package 531), and the line says which.
    enum EndWhy { endPresent, endFlush, endEffects, endBackdrop, endUpload, endReadBack, endLayerMode, endLayerBlur, endSweep, endCompose, endOther, endWhys };
    std::atomic<uint64_t> endsBy[endWhys] = {}, endTicksBy[endWhys] = {};
    // The calls put on by the effects (gpuPut), each a drawing ended, by what sent them there and by transfer mode: which of
    // an app's calls they are (TikTok Lite's feed, four a frame while a video plays, a third of the frame's time).
    enum EffectsWhy { whyInkMode, whyInkShaderFilter, whyInkSweep, whyInkFillStroke, whyBitmapMode, whyColour, whyShadowPath,
                      whyShadowText, whyShadowShape, whyShadowLarge, whyShadowMode, whyRestore, whyBlurRestore, whyCanvas, whyOther,
                      effectsWhys };
    enum { blendModes = 19 };
    std::atomic<uint64_t> effectsBy[effectsWhys] = {}, effectsMode[blendModes] = {};
    std::mutex statsMutex;
    uint64_t statsAt = 0; // when the last line was written (ticks); 0: never
    struct Totals {
        uint64_t sessions = 0, direct = 0, composed = 0, layers = 0, layerBlurs = 0, layerPixels = 0, partTargets = 0, targetsMade = 0, makeTicks = 0, endTicks = 0, composeTicks = 0,
                 composedPixels = 0, sessionPixels = 0, uploads = 0, uploadPixels = 0, uploadTicks = 0, readBacks = 0, readBackPixels = 0,
                 readBackTicks = 0, byEffects = 0, throughMemory = 0, keptMade = 0, keptReused = 0, shown = 0, showTicks = 0, windowReadBacks = 0,
                 windowReadBackPixels = 0, windowReadBackTicks = 0, glFrames = 0, glWaitTicks = 0, glTurnWaited = 0, glTurnLate = 0;
        uint64_t endsBy[endWhys] = {}, endTicksBy[endWhys] = {};
        uint64_t effectsBy[effectsWhys] = {}, effectsMode[blendModes] = {};
    } statsLast;
};

State& G() {
    // Never destroyed: an app's threads may still be in a call when the process ends.
    static State* const state = new State();
    return *state;
}

/// What a bitmap on the graphics processor holds, counted in State's targetsLive and targetBytesLive while its surface
/// lives: the surface keeps this as its private data and lets it go when it is destroyed.
class GpuTracker final : public IUnknown {
public:
    explicit GpuTracker(int64_t bytes) : bytes_(bytes) {
        ++G().targetsLive;
        G().targetBytesLive += bytes;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(++refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const long left = --refs_;
        if (!left) delete this;
        return ULONG(left);
    }

private:
    ~GpuTracker() {
        --G().targetsLive;
        G().targetBytesLive -= bytes_;
    }
    std::atomic<long> refs_{1};
    int64_t bytes_;
};

// {9adf8240-8a63-460a-98aa-76f656b7fee8}: GpuTracker's place among a surface's private data.
constexpr GUID gpuTrackerGuid = {0x9adf8240, 0x8a63, 0x460a, {0x98, 0xaa, 0x76, 0xf6, 0x56, 0xb7, 0xfe, 0xe8}};

/// The bitmap counted as live until its surface goes (GpuTracker).
void trackGpu(ID2D1Bitmap1* bitmap, int64_t bytes) {
    Ref<IDXGISurface> surface;
    if (!bitmap || FAILED(bitmap->GetSurface(surface.put())) || !surface) return;
    GpuTracker* tracker = new GpuTracker(bytes);
    surface->SetPrivateDataInterface(gpuTrackerGuid, tracker);
    tracker->Release();
}

void emit(const char* text) {
    State& s = G();
    GfxHost::LineFn fn;
    void* user;
    {
        std::lock_guard<std::mutex> lock(s.logMutex);
        fn = s.line;
        user = s.lineUser;
    }
    if (fn) fn(text, user);
}

/// A line in the log.
void say(const char* fmt, ...) {
    // (The line of the graphics processor's numbers every five seconds, noteDrawing's, is longer than 600.)
    char text[1800] = "gfx: ";
    va_list args;
    va_start(args, fmt);
    vsnprintf(text + 5, sizeof(text) - 5, fmt, args);
    va_end(args);
    emit(text);
}

inline uint64_t ticksNow() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return uint64_t(t.QuadPart);
}

inline uint64_t msToTicks(uint64_t ms) {
    static const uint64_t perSecond = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return uint64_t(f.QuadPart);
    }();
    return ms * perSecond / 1000;
}

inline double ticksToMs(uint64_t ticks) {
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart) / 1000.0;
    }();
    return double(ticks) / perMs;
}

/// A line in the log the first time something of this `kind` happens, and
/// never again: what could not be drawn as asked, or failed.
void note(const char* kind, const char* fmt, ...) {
    State& s = G();
    {
        std::lock_guard<std::mutex> lock(s.logMutex);
        if (!s.said.insert(kind).second) return;
    }
    ++s.notes;
    char text[600] = "gfx: ";
    va_list args;
    va_start(args, fmt);
    vsnprintf(text + 5, sizeof(text) - 5, fmt, args);
    va_end(args);
    emit(text);
}

/// The same for a call that failed: once for each call and result.
void failed(const char* what, HRESULT hr) {
    char kind[96];
    snprintf(kind, sizeof(kind), "%s/%08lx", what, static_cast<unsigned long>(hr));
    note(kind, "%s failed, 0x%08lX (said once)", what, static_cast<unsigned long>(hr));
}

// MARK: Pixels

/// A pixel is the word 0xAARRGGBB, premultiplied; a colour argument is the
/// same word not premultiplied. These are megler.h's table in 255ths rounded
/// to the nearest, the arithmetic the core itself uses for single pixels.
inline uint32_t mul255(uint32_t a, uint32_t b) { return (a * b + 127) / 255; }

inline uint32_t premultiplied(uint32_t c) {
    const uint32_t a = c >> 24;
    if (a == 255) return c;
    return a << 24 | mul255((c >> 16) & 255, a) << 16 | mul255((c >> 8) & 255, a) << 8 | mul255(c & 255, a);
}

inline uint32_t unpremultiplied(uint32_t p) {
    const uint32_t a = p >> 24;
    if (!a) return 0;
    if (a == 255) return p;
    const uint32_t r = std::min<uint32_t>(255, (((p >> 16) & 255) * 255 + a / 2) / a);
    const uint32_t g = std::min<uint32_t>(255, (((p >> 8) & 255) * 255 + a / 2) / a);
    const uint32_t b = std::min<uint32_t>(255, ((p & 255) * 255 + a / 2) / a);
    return a << 24 | r << 16 | g << 8 | b;
}

/// Every channel of a premultiplied pixel by an alpha of 0..255.
inline uint32_t faded(uint32_t p, uint32_t alpha) {
    if (alpha >= 255 || !p) return p;
    return mul255(p >> 24, alpha) << 24 | mul255((p >> 16) & 255, alpha) << 16 | mul255((p >> 8) & 255, alpha) << 8 | mul255(p & 255, alpha);
}

inline uint32_t blendChannel(int mode, uint32_t s, uint32_t d, uint32_t sa, uint32_t da) {
    uint32_t v;
    switch (mode) {
    case MEGLER_GFX_BLEND_CLEAR: v = 0; break;
    case MEGLER_GFX_BLEND_SRC: v = s; break;
    case MEGLER_GFX_BLEND_DST: v = d; break;
    case MEGLER_GFX_BLEND_DST_OVER: v = d + mul255(s, 255 - da); break;
    case MEGLER_GFX_BLEND_SRC_IN: v = mul255(s, da); break;
    case MEGLER_GFX_BLEND_DST_IN: v = mul255(d, sa); break;
    case MEGLER_GFX_BLEND_SRC_OUT: v = mul255(s, 255 - da); break;
    case MEGLER_GFX_BLEND_DST_OUT: v = mul255(d, 255 - sa); break;
    case MEGLER_GFX_BLEND_SRC_ATOP: v = mul255(s, da) + mul255(d, 255 - sa); break;
    case MEGLER_GFX_BLEND_DST_ATOP: v = mul255(d, sa) + mul255(s, 255 - da); break;
    case MEGLER_GFX_BLEND_XOR: v = mul255(s, 255 - da) + mul255(d, 255 - sa); break;
    case MEGLER_GFX_BLEND_PLUS: v = s + d; break;
    case MEGLER_GFX_BLEND_MODULATE: v = mul255(s, d); break;
    case MEGLER_GFX_BLEND_SCREEN: v = s + d - mul255(s, d); break;
    case MEGLER_GFX_BLEND_OVERLAY: {
        // S*(1-Da) + D*(1-Sa) + (2*D <= Da ? 2*S*D : Sa*Da - 2*(Da-D)*(Sa-S)), every product a 255th.
        const int extra = 2 * d <= da ? int((2 * s * d + 127) / 255) : int(mul255(sa, da)) - int((2 * (da - d) * (sa - s) + 127) / 255);
        const int sum = int(mul255(s, 255 - da) + mul255(d, 255 - sa)) + extra;
        v = uint32_t(sum < 0 ? 0 : sum);
        break;
    }
    case MEGLER_GFX_BLEND_DARKEN: v = mul255(s, 255 - da) + mul255(d, 255 - sa) + std::min(mul255(s, da), mul255(d, sa)); break;
    case MEGLER_GFX_BLEND_LIGHTEN: v = mul255(s, 255 - da) + mul255(d, 255 - sa) + std::max(mul255(s, da), mul255(d, sa)); break;
    case MEGLER_GFX_BLEND_MULTIPLY: v = mul255(s, 255 - da) + mul255(d, 255 - sa) + mul255(s, d); break;
    default: v = s + mul255(d, 255 - sa); break;
    }
    return v > 255 ? 255 : v;
}

/// S put on D by one of megler.h's nineteen numbers; both premultiplied.
inline uint32_t blended(int mode, uint32_t s, uint32_t d) {
    const uint32_t sa = s >> 24, da = d >> 24;
    if (mode == MEGLER_GFX_BLEND_SRC_OVER) {
        // By far the commonest: S + D*(1-Sa), and nothing to work out for a source that is all there or not there at all.
        if (sa == 255) return s;
        if (s == 0) return d;
        const uint32_t k = 255 - sa;
        const uint32_t a = sa + mul255(da, k), r = ((s >> 16) & 255) + mul255((d >> 16) & 255, k), g = ((s >> 8) & 255) + mul255((d >> 8) & 255, k),
                       b = (s & 255) + mul255(d & 255, k);
        return std::min<uint32_t>(a, 255) << 24 | std::min<uint32_t>(r, 255) << 16 | std::min<uint32_t>(g, 255) << 8 | std::min<uint32_t>(b, 255);
    }
    // A colour channel is never above its alpha in a pixel; a source that is
    // (arithmetic on a smoothed edge can make one) is brought back first.
    return blendChannel(mode, sa, da, sa, da) << 24 | blendChannel(mode, std::min((s >> 16) & 255, sa), (d >> 16) & 255, sa, da) << 16 |
           blendChannel(mode, std::min((s >> 8) & 255, sa), (d >> 8) & 255, sa, da) << 8 | blendChannel(mode, std::min(s & 255, sa), d & 255, sa, da);
}

/// Whether a source with no alpha leaves the picture as it is under this
/// mode. For the modes where it does not, a partly covered pixel has to be
/// mixed with what was there by its coverage (megler.h, "DRAWING").
inline bool keepsUncovered(int mode) {
    switch (mode) {
    case MEGLER_GFX_BLEND_CLEAR:
    case MEGLER_GFX_BLEND_SRC:
    case MEGLER_GFX_BLEND_SRC_IN:
    case MEGLER_GFX_BLEND_DST_IN:
    case MEGLER_GFX_BLEND_SRC_OUT:
    case MEGLER_GFX_BLEND_DST_ATOP:
    case MEGLER_GFX_BLEND_MODULATE: return false;
    default: return true;
    }
}

inline uint32_t addPixels(uint32_t a, uint32_t b) {
    const uint32_t aa = std::min<uint32_t>(255, (a >> 24) + (b >> 24)), r = std::min<uint32_t>(255, ((a >> 16) & 255) + ((b >> 16) & 255));
    const uint32_t g = std::min<uint32_t>(255, ((a >> 8) & 255) + ((b >> 8) & 255)), bl = std::min<uint32_t>(255, (a & 255) + (b & 255));
    return aa << 24 | r << 16 | g << 8 | bl;
}

inline D2D1_COLOR_F colorOf(uint32_t argb, uint32_t alpha = 255) {
    D2D1_COLOR_F c;
    c.r = float((argb >> 16) & 255) / 255.0f;
    c.g = float((argb >> 8) & 255) / 255.0f;
    c.b = float(argb & 255) / 255.0f;
    c.a = float(argb >> 24) / 255.0f * (float(alpha) / 255.0f);
    return c;
}

/// A coordinate as the first pixel whose centre is not before it: the edge
/// of a shape that is whole pixels, by megler.h's rule (a centre on a left or
/// top edge is inside, on a right or bottom edge outside).
inline int pixelEdge(double v) {
    if (!(v == v)) return 0;
    v = std::ceil(v - 0.5);
    if (v > 1000000000.0) return 1000000000;
    if (v < -1000000000.0) return -1000000000;
    return int(v);
}

inline int floorPixel(double v) {
    if (!(v == v)) return 0;
    v = std::floor(v);
    return v > 1000000000.0 ? 1000000000 : v < -1000000000.0 ? -1000000000 : int(v);
}

inline int ceilPixel(double v) {
    if (!(v == v)) return 0;
    v = std::ceil(v);
    return v > 1000000000.0 ? 1000000000 : v < -1000000000.0 ? -1000000000 : int(v);
}

/// A rectangle of whole pixels of a canvas.
struct Box {
    int l = 0, t = 0, r = 0, b = 0;
    bool empty() const { return l >= r || t >= b; }
    int width() const { return r - l; }
    int height() const { return b - t; }
    void intersect(const Box& o) {
        l = std::max(l, o.l);
        t = std::max(t, o.t);
        r = std::min(r, o.r);
        b = std::min(b, o.b);
        if (r < l) r = l;
        if (b < t) b = t;
    }
    void inflate(int by) {
        l -= by;
        t -= by;
        r += by;
        b += by;
    }
    void move(int dx, int dy) {
        l += dx;
        r += dx;
        t += dy;
        b += dy;
    }
    /// The box round this and `o`.
    void include(const Box& o) {
        if (o.empty()) return;
        if (empty()) {
            *this = o;
            return;
        }
        l = std::min(l, o.l);
        t = std::min(t, o.t);
        r = std::max(r, o.r);
        b = std::max(b, o.b);
    }
    bool covers(const Box& o) const { return o.empty() || (!empty() && l <= o.l && t <= o.t && r >= o.r && b >= o.b); }
};

/// The box of a rectangle through a matrix: where its four corners land.
void mappedBounds(const Matrix3x2F& m, float l, float t, float r, float b, double* x0, double* y0, double* x1, double* y1) {
    const D2D1_POINT_2F corner[4] = {m.TransformPoint(D2D1::Point2F(l, t)), m.TransformPoint(D2D1::Point2F(r, t)), m.TransformPoint(D2D1::Point2F(r, b)),
                                     m.TransformPoint(D2D1::Point2F(l, b))};
    *x0 = *x1 = corner[0].x;
    *y0 = *y1 = corner[0].y;
    for (int i = 1; i < 4; i++) {
        *x0 = std::min<double>(*x0, corner[i].x);
        *x1 = std::max<double>(*x1, corner[i].x);
        *y0 = std::min<double>(*y0, corner[i].y);
        *y1 = std::max<double>(*y1, corner[i].y);
    }
}

/// The pixels a rectangle through a matrix can touch, and `margin` more.
Box coverOf(const Matrix3x2F& m, float l, float t, float r, float b, int margin) {
    double x0, y0, x1, y1;
    mappedBounds(m, l, t, r, b, &x0, &y0, &x1, &y1);
    Box box;
    box.l = floorPixel(x0) - margin;
    box.t = floorPixel(y0) - margin;
    box.r = ceilPixel(x1) + margin;
    box.b = ceilPixel(y1) + margin;
    return box;
}

/// Whether a matrix takes upright rectangles to upright rectangles.
inline bool keepsUpright(const Matrix3x2F& m) { return (m._12 == 0 && m._21 == 0) || (m._11 == 0 && m._22 == 0); }
/// Whether a matrix only scales (perhaps flipping) and moves: an axis-aligned rectangle stays one, its sides where they were.
inline bool scalesOnly(const Matrix3x2F& m) { return m._12 == 0 && m._21 == 0 && m._11 != 0 && m._22 != 0; }

/// How much longer a matrix makes a length, about: 1 for one that only moves and turns.
inline float meanScale(const Matrix3x2F& m) {
    const float det = std::fabs(m._11 * m._22 - m._12 * m._21);
    return det > 0 ? std::sqrt(det) : 1.0f;
}

// MARK: Memory as a WIC bitmap

/// A lock on memory that is not WIC's: what Direct2D draws into, or reads a
/// picture from.
class MemoryLock final : public IWICBitmapLock, public Counted {
public:
    MemoryLock(uint8_t* data, UINT width, UINT height, UINT stride) : data_(data), width_(width), height_(height), stride_(stride) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IWICBitmapLock)) {
            *out = static_cast<IWICBitmapLock*>(this);
            addRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return addRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return release(); }
    HRESULT STDMETHODCALLTYPE GetSize(UINT* width, UINT* height) override {
        if (!width || !height) return E_INVALIDARG;
        *width = width_;
        *height = height_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStride(UINT* stride) override {
        if (!stride) return E_INVALIDARG;
        *stride = stride_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDataPointer(UINT* size, WICInProcPointer* data) override {
        if (!size || !data) return E_INVALIDARG;
        // (The last row may be shorter than a stride.)
        *size = height_ ? stride_ * (height_ - 1) + width_ * 4 : 0;
        *data = data_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelFormat(WICPixelFormatGUID* format) override {
        if (!format) return E_INVALIDARG;
        *format = wic32bppPBGRA;
        return S_OK;
    }

private:
    uint8_t* data_;
    UINT width_, height_, stride_;
};

/// Memory as an IWICBitmap: 32bppPBGRA, which is the core's bitmaps as they
/// are. Nothing is copied and nothing is owned; whoever makes one answers
/// for the memory outliving it.
class MemoryBitmap final : public IWICBitmap, public Counted {
public:
    MemoryBitmap(uint8_t* data, UINT width, UINT height, UINT stride) : data_(data), width_(width), height_(height), stride_(stride) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IWICBitmapSource) || iid == __uuidof(IWICBitmap)) {
            *out = static_cast<IWICBitmap*>(this);
            addRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return addRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return release(); }
    HRESULT STDMETHODCALLTYPE GetSize(UINT* width, UINT* height) override {
        if (!width || !height) return E_INVALIDARG;
        *width = width_;
        *height = height_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelFormat(WICPixelFormatGUID* format) override {
        if (!format) return E_INVALIDARG;
        *format = wic32bppPBGRA;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetResolution(double* x, double* y) override {
        if (!x || !y) return E_INVALIDARG;
        *x = *y = 96;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CopyPalette(IWICPalette*) override { return WINCODEC_ERR_PALETTEUNAVAILABLE; }
    HRESULT STDMETHODCALLTYPE CopyPixels(const WICRect* rect, UINT stride, UINT size, BYTE* out) override {
        WICRect all = {0, 0, INT(width_), INT(height_)};
        if (!rect) rect = &all;
        if (!out || rect->X < 0 || rect->Y < 0 || rect->Width < 0 || rect->Height < 0 || UINT(rect->X + rect->Width) > width_ ||
            UINT(rect->Y + rect->Height) > height_)
            return E_INVALIDARG;
        if (!rect->Width || !rect->Height) return S_OK;
        const UINT row = UINT(rect->Width) * 4;
        if (stride < row || size < stride * UINT(rect->Height - 1) + row) return E_INVALIDARG;
        for (INT y = 0; y < rect->Height; y++) memcpy(out + size_t(y) * stride, data_ + size_t(rect->Y + y) * stride_ + size_t(rect->X) * 4, row);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Lock(const WICRect* rect, DWORD, IWICBitmapLock** out) override {
        WICRect all = {0, 0, INT(width_), INT(height_)};
        if (!rect) rect = &all;
        if (!out || rect->X < 0 || rect->Y < 0 || rect->Width <= 0 || rect->Height <= 0 || UINT(rect->X + rect->Width) > width_ ||
            UINT(rect->Y + rect->Height) > height_)
            return E_INVALIDARG;
        *out = new (std::nothrow) MemoryLock(data_ + size_t(rect->Y) * stride_ + size_t(rect->X) * 4, UINT(rect->Width), UINT(rect->Height), stride_);
        return *out ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE SetPalette(IWICPalette*) override { return WINCODEC_ERR_PALETTEUNAVAILABLE; }
    HRESULT STDMETHODCALLTYPE SetResolution(double, double) override { return S_OK; }

private:
    uint8_t* data_;
    UINT width_, height_, stride_;
};

// Clang cannot emit ARM32 Windows exception handlers. The WP8.1 target
// links D2D and DWrite directly and uses the no-exceptions static CRT.
// As elsewhere in the C core, allocator exhaustion can end the process.
#if defined(MG_WP81) && defined(__clang__)
#define GFX_TRY if (true)
#define GFX_CATCH(...) else if (false)
#define GFX_SEH_TRY if (true)
#define GFX_EXCEPT(...) else if (false)
#else
#define GFX_TRY try
#define GFX_CATCH(...) catch (__VA_ARGS__)
#define GFX_SEH_TRY __try
#define GFX_EXCEPT(...) __except (__VA_ARGS__)
#endif

// MARK: Starting

/// A delay-loaded DLL that is not there raises VcppException(
/// ERROR_SEVERITY_ERROR, ERROR_MOD_NOT_FOUND or ERROR_PROC_NOT_FOUND) at the
/// first call into it. (No C++ objects in these frames, for __try.)
bool missingDll(DWORD code) { return code == 0xC06D007E || code == 0xC06D007F; }

HRESULT createDirect2D(ID2D1Factory** out) {
    GFX_SEH_TRY {
        D2D1_FACTORY_OPTIONS options = {};
        return D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory), &options, reinterpret_cast<void**>(out));
    } GFX_EXCEPT(missingDll(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }
}

HRESULT createDirectWrite(IDWriteFactory** out) {
    GFX_SEH_TRY {
        return DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(out));
    } GFX_EXCEPT(missingDll(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }
}

/// WIC's factory, made at the first call that needs one. WIC is COM, and the
/// threads that ask are the app's, which have not initialised COM: once the
/// process's multithreaded apartment is held alive they are in it.
IWICImagingFactory* wic() {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.wicMutex);
    if (s.wicState) return s.wic.get();
    s.wicState = -1;
    CO_MTA_USAGE_COOKIE cookie = nullptr;
    HRESULT hr = CoIncrementMTAUsage(&cookie);
    if (FAILED(hr)) failed("CoIncrementMTAUsage", hr);
    hr = CoCreateInstance(wicFactory2, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), reinterpret_cast<void**>(s.wic.put()));
    if (FAILED(hr)) hr = CoCreateInstance(wicFactory1, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), reinterpret_cast<void**>(s.wic.put()));
    if (FAILED(hr)) {
        s.wic.reset();
        say("the Windows Imaging Component is not to be had (0x%08lX): image files cannot be read or written", static_cast<unsigned long>(hr));
        return nullptr;
    }
    s.wicState = 1;
    return s.wic.get();
}

// MARK: The graphics processor's device, and what is kept on it

/// The device canvases are drawn with now; null before the first and while there is none.
inline GpuDevice* gpuDev() { return G().dev.load(std::memory_order_acquire); }

inline bool gpuGone() { return G().gpuLost.load(std::memory_order_relaxed); }

/// Whether `d` is the device to draw with now: the current one, and not lost.
inline bool gpuCurrent(const GpuDevice* d) { return d && d == gpuDev() && !gpuGone(); }

/// Whether an HRESULT is one Direct3D or Direct2D gives for a device that has gone.
inline bool lossResult(HRESULT hr) {
    return hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG;
}

/// 1st, 2nd, 3rd, 4th...
std::string ordinal(int n) {
    const int tens = n % 100;
    return std::to_string(n) + (tens >= 11 && tens <= 13 ? "th" : n % 10 == 1 ? "st" : n % 10 == 2 ? "nd" : n % 10 == 3 ? "rd" : "th");
}

/*
 * A lost device ("A lost device" in GfxHost.h). A Direct3D device the driver gave up on -- the graphics processor hung
 * (DXGI_ERROR_DEVICE_HUNG), was reset or removed -- is replaced by a new one, as Android's apps get their surfaces and
 * contexts back after a GPU reset: everything is drawn in memory meanwhile, and then on the new device again. The HP Elite
 * x3 lost its device under TikTok Lite (0.1.0.933, reason DXGI_ERROR_DEVICE_HUNG), and the app was drawn in memory and its
 * videos decoded in software for the 30 minutes it ran after, every frame late.
 *
 * A device lost soon after it was made (within lostSoonMs) is not made again at once: a device that hangs the graphics
 * processor again and again would have the app make devices without end (Chrome's contexts, reset 30 times a second on
 * 0.1.0.793, were such an end). So the losses and failed tries in a row, each within lostSoonMs of the device before, wait
 * longer and longer before the next try (recoveryWaits, in units of recoveryUnitMs), and after the last of them everything
 * is drawn in memory for the rest of the process; so it is after recoveriesMost devices made again, however far apart.
 */
constexpr uint64_t lostSoonMs = 30000;
constexpr uint32_t recoveryWaits[] = {0, 1, 4, 16}; // before the first try after a loss, the second in a row, ...
constexpr int recoveriesMost = 8;

/// The device `d` found lost (`what` said `hr`, the device `reason`), said in the log once for it, with what is done now.
void deviceLost(GpuDevice* d, const char* what, HRESULT hr, HRESULT reason, bool asked = false) {
    State& s = G();
    if (!d || d != gpuDev()) return;
    std::lock_guard<std::mutex> lock(s.lossMutex);
    if (d != gpuDev() || s.gpuLost.load()) return;
    const uint64_t now = ticksNow();
    const double lived = ticksToMs(now - d->madeAt);
    if (lived >= double(lostSoonMs)) s.lostInRow = 0;
    s.lostInRow++;
    s.lostAtTicks = now;
    char found[200];
    if (asked) snprintf(found, sizeof(found), "taken as lost (a test asks)");
    else snprintf(found, sizeof(found), "lost (%s: 0x%08lX, the device's reason 0x%08lX)", what, static_cast<unsigned long>(hr), static_cast<unsigned long>(reason));
    const int tries = int(sizeof(recoveryWaits) / sizeof(recoveryWaits[0]));
    if (s.lostInRow > tries || s.recoveries >= recoveriesMost) {
        s.gaveUp = true;
        s.gpuLost = true;
        if (s.recoveries >= recoveriesMost)
            say("the graphics processor's device is %s, after %d devices made again since the app started: from now on everything is drawn in memory, for "
                "the rest of the app's run",
                found, s.recoveries);
        else
            say("the graphics processor's device is %s, the %s time in a row within %llu s of being made: from now on everything is drawn in memory, for the "
                "rest of the app's run",
                found, ordinal(s.lostInRow).c_str(), static_cast<unsigned long long>(lostSoonMs / 1000));
        return;
    }
    const uint64_t waitMs = uint64_t(recoveryWaits[s.lostInRow - 1]) * s.recoveryUnitMs;
    s.recoverAt = now + msToTicks(waitMs);
    s.gpuLost = true;
    if (!waitMs)
        say("the graphics processor's device (its %s) is %s, %.1f s after it was made: everything is drawn in memory until a new device is made, which "
            "is tried at once",
            ordinal(int(d->generation)).c_str(), found, lived / 1000.0);
    else
        say("the graphics processor's device (its %s) is %s, %.1f s after it was made, the %s time in a row within %llu s: everything is drawn in "
            "memory until a new device is made, which is tried in %.1f s",
            ordinal(int(d->generation)).c_str(), found, lived / 1000.0, ordinal(s.lostInRow).c_str(), static_cast<unsigned long long>(lostSoonMs / 1000), double(waitMs) / 1000.0);
}

/// Whether a failure of Direct2D or Direct3D on the graphics processor is
/// the device going away (`on`: the device what failed belongs to, where
/// the caller knows it). Lost, it is said once and a new one made
/// ("A lost device"); a call on a device lost and replaced before (a canvas
/// not yet moved to the new one) is no news, and says nothing. Any other
/// failure is said once for its call.
bool gpuFailed(const char* what, HRESULT hr, const GpuDevice* on = nullptr) {
    GpuDevice* d = gpuDev();
    if (on && on != d) {
        if (lossResult(hr)) return true;
        failed(what, hr);
        return false;
    }
#ifdef MG_WP81
    // A bitmap allocation may be inside keptMutex. Evict at the next
    // frame boundary, never recursively from the failing allocation.
    if (hr == E_OUTOFMEMORY || hr == HRESULT_FROM_WIN32(ERROR_COMMITMENT_LIMIT))
        G().oomUntil = ticksNow() + msToTicks(3000);
#endif
    const HRESULT reason = d && d->d3d ? d->d3d->GetDeviceRemovedReason() : S_OK;
    // (Without `on` a result that says a device is gone may be of one lost before: only the device itself says it of itself.)
    if (FAILED(reason) || (on && lossResult(hr))) {
        deviceLost(d, what, hr, reason);
        return true;
    }
    if (lossResult(hr)) return true;
    failed(what, hr);
    return false;
}

/// How many bytes of target bitmaps (and the bitmaps read-backs go through)
/// of canvases that are gone are kept for the next ones: a few windows'
/// worth, which is what an app makes again and again.
#ifdef MG_WP81
constexpr bool phone81 = true;
#else
constexpr bool phone81 = false;
#endif
constexpr uint64_t freeBitmapBytes = (phone81 ? 6ull : 12ull) << 20;

/// A bitmap on the graphics processor of this size, B, G, R, A premultiplied,
/// with these options, on the device `d`: a target, one the processor's
/// bitmaps are copied into for reading, or one to draw from. Its pixels are
/// not set.
Ref<ID2D1Bitmap1> gpuBitmap(const GpuDevice* d, int w, int h, D2D1_BITMAP_OPTIONS options) {
    Ref<ID2D1Bitmap1> made;
    if (!d || !d->resource || (d == gpuDev() && gpuGone()) || w <= 0 || h <= 0 || UINT32(w) > d->maxSize || UINT32(h) > d->maxSize) return made;
    const HRESULT hr = d->resource->CreateBitmap(
        D2D1::SizeU(UINT32(w), UINT32(h)), nullptr, 0,
        D2D1::BitmapProperties1(options, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f), made.put());
    if (FAILED(hr)) {
        gpuFailed("ID2D1DeviceContext::CreateBitmap", hr, d);
        made.reset();
    } else {
        trackGpu(made.get(), int64_t(w) * int64_t(h) * 4);
    }
    return made;
}

constexpr D2D1_BITMAP_OPTIONS targetOptions = D2D1_BITMAP_OPTIONS_TARGET;
constexpr D2D1_BITMAP_OPTIONS readableOptions = D2D1_BITMAP_OPTIONS(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW);

/// A bitmap of that size on `d` from those kept (`readable`: one to read
/// through, else a target), or a new one.
Ref<ID2D1Bitmap1> takeBitmap(const GpuDevice* d, int w, int h, bool readable) {
    State& s = G();
    {
        std::lock_guard<std::mutex> lock(s.gpuMutex);
        std::vector<Ref<ID2D1Bitmap1>>& kept = readable ? s.freeReadables : s.freeTargets;
        for (size_t i = kept.size(); s.freeDev == d && i-- > 0;) {
            const D2D1_SIZE_U size = kept[i]->GetPixelSize();
            if (size.width != UINT32(w) || size.height != UINT32(h)) continue;
            Ref<ID2D1Bitmap1> found = std::move(kept[i]);
            kept.erase(kept.begin() + std::ptrdiff_t(i));
            s.freeBytes -= uint64_t(w) * uint64_t(h) * 4;
            return found;
        }
    }
    return gpuBitmap(d, w, h, readable ? readableOptions : targetOptions);
}

/// A bitmap of `d` a canvas is done with, kept for the next one of its size
/// while the kept ones are few; the oldest go first. One of a device lost
/// since is let go of.
void giveBitmap(Ref<ID2D1Bitmap1>&& bitmap, bool readable, const GpuDevice* d) {
    State& s = G();
    if (!bitmap || !gpuCurrent(d)) return;
    const D2D1_SIZE_U size = bitmap->GetPixelSize();
    const uint64_t bytes = uint64_t(size.width) * size.height * 4;
    if (bytes > freeBitmapBytes / 2) return;
    std::lock_guard<std::mutex> lock(s.gpuMutex);
    // (None kept while the addresses run short: trimGraphicsCaches.)
    if (s.freeDev != d || s.trimmed) return;
    (readable ? s.freeReadables : s.freeTargets).push_back(std::move(bitmap));
    s.freeBytes += bytes;
    while (s.freeBytes > freeBitmapBytes) {
        std::vector<Ref<ID2D1Bitmap1>>& from = s.freeTargets.empty() ? s.freeReadables : s.freeReadables.empty() ? s.freeTargets
                                                : s.freeTargets.size() >= s.freeReadables.size() ? s.freeTargets : s.freeReadables;
        const D2D1_SIZE_U gone = from.front()->GetPixelSize();
        s.freeBytes -= uint64_t(gone.width) * gone.height * 4;
        from.erase(from.begin());
    }
}

/// What a canvas draws with on the graphics processor: a device context of
/// its own, with two brushes. One surface of the canvas -- its picture, a
/// layer -- is the context's target at a time, the `owner`; the context
/// stays between BeginDraw and EndDraw while drawing goes from one to
/// another, and ends it (handing what was drawn to the processor) before
/// memory is uploaded or read back.
struct GpuContext {
    const GpuDevice* dev = nullptr; // the device it is of, and everything drawn through it
    Ref<ID2D1DeviceContext> dc;
    Ref<ID2D1SolidColorBrush> brush, second;
    Ref<ID2D1ImageBrush> imageBrush; // a part of a kept bitmap, for draw_bitmap; made at the first
    ID2D1Image* target = nullptr; // dc's target now (the surface holds the reference)
    Surface* owner = nullptr;     // the surface drawing through it now
    bool inDraw = false;          // between BeginDraw and EndDraw

    // Direct2D's effects, which belong to the context that made them: one for each place an effect can have in one
    // call's graph (GfxHost.cpp, "Putting a drawing together on the graphics processor"), made when first needed.
    enum Role {
        coverIn,        // Composite: colours times the coverage
        filterMatrix,   // ColorMatrix: a colour filter that is a sum of products
        filterFlood,    // Flood: the filter's colour, for ...
        filterBlend,    // Blend: ... the three filters that are not
        opacity,        // ColorMatrix: a layer at its alpha
        shadowBlur,     // GaussianBlur: a shadow's coverage blurred
        layerCrop,      // Crop: a blurred layer's part, nothing of the work surface beyond it
        layerBlur,      // GaussianBlur: a layer blurred as it is put onto the picture (save_layer_blur)
        held,           // Composite DESTINATION_OUT: what is left of the picture where the coverage takes it away
        modeComposite,  // Composite: a transfer mode of Porter and Duff's
        modeArithmetic, // ArithmeticComposite: MODULATE
        modeBlend,      // Blend: SCREEN, OVERLAY, DARKEN, LIGHTEN
        sum,            // Composite PLUS: the two added
        roles
    };
    Ref<ID2D1Effect> effects[roles];
    ID2D1Effect* effect(Role role);

    // Layers' bitmaps laid from in what is drawing now: kept for another layer (giveBitmap) once that is handed over --
    // another canvas's context could draw into them before it is (Surface::giveBackGpu).
    std::vector<Ref<ID2D1Bitmap1>> givenAfter;

    /// Nothing drawing through it, and what was drawn handed over; `why` (State::EndWhy) for the log's count.
    void finish(int why);
    /// What was drawn has been handed over (an EndDraw, finish's or present's own): the layers' bitmaps laid from in it
    /// are kept for others now, or let go of.
    void handedOver();
};

/// With the flag gfx-profile ("The calls profiled"): the context the call on this thread drew with (Surface::beginGpu), to be
/// flushed after it, and how much it drew in its own unit.
thread_local GpuContext* tlProfileContext = nullptr;
thread_local uint64_t tlProfileAmount = 0;

ID2D1Effect* GpuContext::effect(Role role) {
    Ref<ID2D1Effect>& e = effects[role];
    if (e) return e.get();
    const GUID* id = &effectComposite;
    switch (role) {
    case filterMatrix:
    case opacity: id = &effectColorMatrix; break;
    case filterFlood: id = &effectFlood; break;
    case filterBlend:
    case modeBlend: id = &effectBlend; break;
    case shadowBlur:
    case layerBlur: id = &effectGaussianBlur; break;
    case layerCrop: id = &effectCrop; break;
    case modeArithmetic: id = &effectArithmetic; break;
    default: break;
    }
    const HRESULT hr = dc->CreateEffect(*id, e.put());
    if (FAILED(hr)) {
        gpuFailed("ID2D1DeviceContext::CreateEffect", hr, dev);
        e.reset();
    }
    return e.get();
}

/// A context of `d`: one of those kept, or a new one (`fresh`: never one kept, as a new device's try wants it).
GpuContext* takeContext(const GpuDevice* d, bool fresh = false) {
    State& s = G();
    if (!d || !d->d2dDevice) return nullptr;
    if (!fresh) {
        std::lock_guard<std::mutex> lock(s.gpuMutex);
        if (s.freeDev == d && !s.freeContexts.empty()) {
            GpuContext* c = s.freeContexts.back();
            s.freeContexts.pop_back();
            return c;
        }
    }
    if (!fresh && gpuGone()) return nullptr;
    std::unique_ptr<GpuContext> c(new GpuContext());
    c->dev = d;
    HRESULT hr = d->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, c->dc.put());
    if (SUCCEEDED(hr)) hr = c->dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), c->brush.put());
    if (SUCCEEDED(hr)) hr = c->dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), c->second.put());
    if (FAILED(hr)) {
        gpuFailed("ID2D1Device::CreateDeviceContext", hr, d);
        return nullptr;
    }
    // Text in grey levels, never ClearType (megler.h): the bitmap may be scaled or blended afterwards.
    c->dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return c.release();
}

/// A context a canvas is done with: kept, a few of them, while its device is the one drawn with.
void giveContext(GpuContext* c) {
    if (!c) return;
    State& s = G();
    if (gpuCurrent(c->dev)) {
        c->finish(State::endOther);
        c->dc->SetTarget(nullptr);
        c->target = nullptr;
        // (The effects let go of the canvas's bitmaps they were last given.)
        for (Ref<ID2D1Effect>& e : c->effects)
            if (e)
                for (UINT32 i = 0, n = e->GetInputCount(); i < n; i++) e->SetInput(i, nullptr);
        std::lock_guard<std::mutex> lock(s.gpuMutex);
        if (s.freeDev == c->dev && s.freeContexts.size() < (phone81 && s.trimmed >= 2 ? 1u : 8u)) {
            s.freeContexts.push_back(c);
            return;
        }
    }
    delete c;
}

// MARK: A surface: memory and the render target that draws into it

struct Clip {
    Box box;               // whole pixels of the canvas; nothing outside it can be drawn on
    Ref<ID2D1Geometry> g;  // in the canvas's pixels: what of the box is the clip. Null: all of it
    bool smooth = false;   // g's edge is smoothed
    uint64_t serial = 0;   // another number whenever the clip is another
    /*
     * When g is one rounded rectangle with the same radii at its corners, under no rotation (clipPath, roundRectOf: a
     * view's outline, Compose's clip to a RoundedCornerShape): that rectangle, in the canvas's pixels. A drawing that keeps
     * off its corners is clipped by the box alone (offCorners), and a rectangle of a colour or a bitmap is filled through it
     * (fillThroughRound): no layer, which costs Direct2D a flush at each end -- about 1 ms each on a Lumia 650, where
     * Spotify's frames had seventeen such clips (gfx-profile, 660).
     */
    bool round = false;
    D2D1_ROUNDED_RECT rr = {};

    /// Whether `drawn` (the canvas's pixels) keeps off the rounded rectangle's corners and its edges' part pixels, as far
    /// as the box lets it be drawn at all: there the box alone is the clip.
    bool offCorners(const Box& drawn) const {
        if (!round) return false;
        Box d = drawn;
        d.intersect(box);
        if (d.empty()) return true;
        // The pixels wholly inside the rounded rectangle's box, and the corners' squares, a pixel more for the smoothing.
        const int il = int(std::ceil(rr.rect.left)), it = int(std::ceil(rr.rect.top));
        const int ir = int(std::floor(rr.rect.right)), ib = int(std::floor(rr.rect.bottom));
        const int cx = int(std::ceil(rr.radiusX)) + 1, cy = int(std::ceil(rr.radiusY)) + 1;
        if (d.l < il || d.t < it || d.r > ir || d.b > ib) return false;
        auto hits = [&d](int x0, int y0, int x1, int y1) { return d.l < x1 && d.r > x0 && d.t < y1 && d.b > y0; };
        return !hits(il, it, il + cx, it + cy) && !hits(ir - cx, it, ir, it + cy) && !hits(il, ib - cy, il + cx, ib) &&
               !hits(ir - cx, ib - cy, ir, ib);
    }
};

struct Surface;
struct Canvas;
/// The flag trace-text-gpu ("The flag trace-text-gpu"): `box` of the surface's picture on the processor was just made the
/// memory's (an upload); the canvas is presented now; whether another line may be said.
void watchedUpload(Surface& s, const Box& box);
void watchedPresent(Canvas& cv);
bool textGpuLine();

struct Surface {
    uint8_t* px = nullptr; // B, G, R, A premultiplied, top row first
    int w = 0, h = 0, stride = 0;
    int ox = 0, oy = 0;    // which pixel of the canvas its first one is
    std::vector<uint32_t> own; // the memory, when it is this file's (a layer, a scratch)
    Ref<ID2D1RenderTarget> rt;
    Ref<ID2D1SolidColorBrush> brush, second;
    Ref<IWICBitmap> mirror; // when canvases are copied in and out: what Direct2D draws into
    bool drawing = false;   // between BeginDraw and EndDraw
    int pushed = 0;         // on the render target now: 0 nothing, 1 a rectangle clip, 2 that and a layer with a mask
    uint64_t pushedSerial = 0;
    bool clipApplied = false;
    bool pushedLayer = false; // the clip pushed for pushedSerial has its layer (useClip: a rounded one may go without)
    // On the graphics processor (GfxHost.h) the picture is `gpu`, drawn through the canvas's context, and rt is that
    // context. The memory above -- the core's for a canvas's picture, this file's for a layer, made when first needed
    // -- is kept one picture with it by two boxes of the canvas's pixels, of which one at most is ever not empty:
    GpuContext* gc = nullptr;   // null: a surface in memory
    Ref<ID2D1Bitmap1> gpu;
    Ref<ID2D1Bitmap1> readable; // what read-backs go through, taken at the first
    Box gpuAhead;               // drawn on the processor and not yet read back into the memory
    Box memAhead;               // in the memory and not yet uploaded
    bool window = false;        // a window's picture, shown without the memory (present): its read-backs are counted apart

    Box bounds() const {
        Box b;
        b.l = ox;
        b.t = oy;
        b.r = ox + w;
        b.b = oy + h;
        return b;
    }
    uint32_t* row(int canvasY) const { return reinterpret_cast<uint32_t*>(px + size_t(canvasY - oy) * size_t(stride)); }

    /// Its own memory given back, and the render target with it.
    void release() {
        end();
        rt.reset();
        brush.reset();
        second.reset();
        mirror.reset();
        std::vector<uint32_t>().swap(own);
        px = nullptr;
        w = h = stride = 0;
    }

    /// A surface on the graphics processor covering `box` of the canvas,
    /// drawn through `context`, cleared to nothing: a layer. Its memory is
    /// made when something has to be put on in memory.
    bool allocateGpu(const Box& box, GpuContext* context) {
        if (box.empty() || !context) return false;
        gpu = takeBitmap(context->dev, box.width(), box.height(), false);
        if (!gpu) return false;
        gc = context;
        rt = Ref<ID2D1RenderTarget>(context->dc);
        brush = context->brush;
        second = context->second;
        px = nullptr;
        std::vector<uint32_t>().swap(own);
        w = box.width();
        h = box.height();
        stride = w * 4;
        ox = box.l;
        oy = box.t;
        gpuAhead = memAhead = Box();
        if (!begin()) return false;
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        return true;
    }

    /// The processor's bitmaps handed back to be kept for the next canvas --
    /// after what the context has drawn with them is handed to the
    /// processor, since the next canvas's context may draw into them first.
    void giveBackGpu() {
        if (!gc) return;
        if (gc->inDraw && gpu && gc->target != gpu.get() && !readable) {
            // Laid from in what the context draws now (a layer restored): kept once that is handed over, which is not
            // done here for it.
            detach();
            gc->givenAfter.push_back(std::move(gpu));
            forgetGpu();
            return;
        }
        gc->finish(State::endOther);
        unbind();
        giveBitmap(std::move(gpu), false, gc->dev);
        giveBitmap(std::move(readable), true, gc->dev);
        forgetGpu();
    }

    /// The context's target is not this surface's bitmap any more, which is
    /// to be let go of: another context may take it, or another bitmap be
    /// made where it was.
    void unbind() {
        if (!gc || !gpu || gc->target != gpu.get()) return;
        gc->finish(State::endOther);
        gc->dc->SetTarget(nullptr);
        gc->target = nullptr;
    }

    /// Nothing of the processor's any more (the device is gone, or its
    /// bitmaps were handed back): a surface in memory from here on.
    void forgetGpu() {
        if (gc && gc->owner == this) gc->owner = nullptr;
        if (gc && gpu && gc->target == gpu.get()) gc->target = nullptr;
        gc = nullptr;
        gpu.reset();
        readable.reset();
        rt.reset();
        brush.reset();
        second.reset();
        drawing = false;
        pushed = 0;
        pushedSerial = 0;
        clipApplied = false;
        gpuAhead = memAhead = Box();
    }

    /// The memory, made (transparent, as a new layer's picture is) if this
    /// file has to make it.
    bool memory() {
        if (px) return true;
        if (w <= 0 || h <= 0) return false;
        own.assign(size_t(w) * size_t(h), 0);
        px = reinterpret_cast<uint8_t*>(own.data());
        stride = w * 4;
        return true;
    }

    /// `box` of the memory, as it is, onto the processor's picture.
    void upload(Box box) {
        box.intersect(bounds());
        if (box.empty() || !px || !gpu || !gpuCurrent(gc->dev)) return;
        gc->finish(State::endUpload);
        const uint64_t from = ticksNow();
        const D2D1_RECT_U rect = D2D1::RectU(UINT32(box.l - ox), UINT32(box.t - oy), UINT32(box.r - ox), UINT32(box.b - oy));
        const HRESULT hr = gpu->CopyFromMemory(&rect, px + size_t(box.t - oy) * size_t(stride) + size_t(box.l - ox) * 4, UINT32(stride));
        G().uploadTicks += ticksNow() - from;
        ++G().uploads;
        G().uploadPixels += uint64_t(box.width()) * uint64_t(box.height());
        if (FAILED(hr)) gpuFailed("ID2D1Bitmap::CopyFromMemory", hr, gc->dev);
        else if (G().traceTextGpu.load(std::memory_order_relaxed)) watchedUpload(*this, box);
    }

    /// The memory has in `want` what the processor has drawn there: what it
    /// has drawn since the last read-back is read back, all of it.
    bool pull(const Box& want) {
        if (!gc) return true;
        if (!memory()) return false;
        Box need = gpuAhead;
        need.intersect(want);
        if (need.empty()) return true;
        Box box = gpuAhead;
        box.intersect(bounds());
        gpuAhead = Box();
        if (box.empty()) return true;
        if (!gpuCurrent(gc->dev)) return false;
        gc->finish(State::endReadBack);
        const uint64_t from = ticksNow();
        struct Timed {
            uint64_t from;
            bool window;
            ~Timed() {
                const uint64_t ticks = ticksNow() - from;
                G().readBackTicks += ticks;
                if (window) G().windowReadBackTicks += ticks;
            }
        } timed{from, window};
        ++G().readBacks;
        G().readBackPixels += uint64_t(box.width()) * uint64_t(box.height());
        if (window) {
            ++G().windowReadBacks;
            G().windowReadBackPixels += uint64_t(box.width()) * uint64_t(box.height());
        }
        if (!readable) readable = takeBitmap(gc->dev, w, h, true);
        if (!readable) return false;
        const D2D1_POINT_2U at = D2D1::Point2U(UINT32(box.l - ox), UINT32(box.t - oy));
        const D2D1_RECT_U part = D2D1::RectU(UINT32(box.l - ox), UINT32(box.t - oy), UINT32(box.r - ox), UINT32(box.b - oy));
        HRESULT hr = readable->CopyFromBitmap(&at, gpu.get(), &part);
        if (FAILED(hr)) {
            gpuFailed("ID2D1Bitmap::CopyFromBitmap", hr, gc->dev);
            giveBitmap(std::move(readable), true, gc->dev);
            return false;
        }
        // (Mapping waits for the processor to have drawn everything before it: that wait is most of what a read-back costs.)
        D2D1_MAPPED_RECT mapped = {};
        hr = readable->Map(D2D1_MAP_OPTIONS_READ, &mapped);
        if (FAILED(hr) || !mapped.bits) {
            if (SUCCEEDED(hr)) readable->Unmap();
            gpuFailed("ID2D1Bitmap1::Map", hr, gc->dev);
            giveBitmap(std::move(readable), true, gc->dev);
            return false;
        }
        const size_t bytes = size_t(box.width()) * 4;
        for (int y = box.t; y < box.b; y++)
            memcpy(row(y) + (box.l - ox), mapped.bits + size_t(y - oy) * mapped.pitch + size_t(box.l - ox) * 4, bytes);
        readable->Unmap();
        // Let another surface reuse the staging bitmap before this one dies.
        giveBitmap(std::move(readable), true, gc->dev);
        return true;
    }

    /// Drawn on the processor in `box` (of the canvas's pixels): to be read
    /// back at the next flush.
    void drew(Box box) {
        if (!gc) return;
        box.intersect(bounds());
        gpuAhead.include(box);
    }

    /// The context is to draw into another surface: this one's clip is
    /// taken off it.
    void detach() {
        if (!drawing) return;
        popClip();
        drawing = false;
        if (gc && gc->owner == this) gc->owner = nullptr;
    }

    bool beginGpu() {
        if (gc && G().profiling.load(std::memory_order_relaxed)) tlProfileContext = gc;
        if (drawing) return true;
        if (!gpu || !gpuCurrent(gc->dev)) return false;
        if (gc->owner && gc->owner != this) gc->owner->detach();
        // What the memory has goes up before anything is drawn over it.
        if (!memAhead.empty()) {
            upload(memAhead);
            memAhead = Box();
        }
        if (gc->target != gpu.get()) {
            gc->dc->SetTarget(gpu.get());
            gc->target = gpu.get();
        }
        if (!gc->inDraw) {
            gc->dc->BeginDraw();
            gc->inDraw = true;
            ++G().sessions;
        }
        gc->owner = this;
        drawing = true;
        pushed = 0;
        pushedSerial = 0;
        clipApplied = false;
        return true;
    }

    /// Memory of its own, all transparent, covering `box` of the canvas.
    bool allocate(const Box& box) {
        if (box.empty()) return false;
        if (box.width() != w || box.height() != h || own.empty()) {
            end();
            rt.reset();
            brush.reset();
            second.reset();
            mirror.reset();
            own.assign(size_t(box.width()) * size_t(box.height()), 0);
        } else {
            end();
            std::fill(own.begin(), own.end(), 0u);
        }
        px = reinterpret_cast<uint8_t*>(own.data());
        w = box.width();
        h = box.height();
        stride = w * 4;
        ox = box.l;
        oy = box.t;
        return true;
    }

    bool make() {
        State& s = G();
        if (gc) return gpu && rt && gpuCurrent(gc->dev);
        if (rt) return true;
        if (!px || w <= 0 || h <= 0) return false;
        const uint64_t from = ticksNow();
        struct Timed {
            uint64_t from;
            ~Timed() {
                G().makeTicks += ticksNow() - from;
                ++G().targetsMade;
            }
        } timed{from};
        Ref<IWICBitmap> bitmap;
        if (s.copying) {
            IWICImagingFactory* factory = wic();
            if (!factory) return false;
            const HRESULT hr = factory->CreateBitmap(UINT(w), UINT(h), wic32bppPBGRA, WICBitmapCacheOnLoad, mirror.put());
            if (FAILED(hr)) {
                failed("IWICImagingFactory::CreateBitmap", hr);
                return false;
            }
            bitmap = mirror;
        } else {
            bitmap.attach(new (std::nothrow) MemoryBitmap(px, UINT(w), UINT(h), UINT(stride)));
            if (!bitmap) return false;
        }
        const D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        HRESULT hr = s.d2d->CreateWicBitmapRenderTarget(bitmap.get(), &properties, rt.put());
        if (FAILED(hr)) {
            failed("ID2D1Factory::CreateWicBitmapRenderTarget", hr);
            rt.reset();
            mirror.reset();
            return false;
        }
        hr = rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), brush.put());
        if (SUCCEEDED(hr)) hr = rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), second.put());
        if (FAILED(hr)) {
            failed("ID2D1RenderTarget::CreateSolidColorBrush", hr);
            rt.reset();
            mirror.reset();
            return false;
        }
        return true;
    }

    /// The mirror's memory from the surface's (`in`), or back.
    void copyMirror(bool in) {
        Ref<IWICBitmapLock> lock;
        WICRect all = {0, 0, w, h};
        UINT size = 0, pitch = 0;
        BYTE* data = nullptr;
        HRESULT hr = mirror->Lock(&all, in ? WICBitmapLockWrite : WICBitmapLockRead, lock.put());
        if (SUCCEEDED(hr)) hr = lock->GetStride(&pitch);
        if (SUCCEEDED(hr)) hr = lock->GetDataPointer(&size, &data);
        if (FAILED(hr) || !data) {
            failed("IWICBitmap::Lock", hr);
            return;
        }
        for (int y = 0; y < h; y++) {
            if (in) memcpy(data + size_t(y) * pitch, px + size_t(y) * size_t(stride), size_t(w) * 4);
            else memcpy(px + size_t(y) * size_t(stride), data + size_t(y) * pitch, size_t(w) * 4);
        }
    }

    /// Ready to be drawn on: false when Direct2D cannot.
    bool begin() {
        if (gc) return beginGpu();
        if (drawing) return true;
        if (!make()) return false;
        if (mirror) copyMirror(true);
        rt->BeginDraw();
        G().sessionPixels += uint64_t(w) * uint64_t(h);
        drawing = true;
        pushed = 0;
        pushedSerial = 0;
        clipApplied = false;
        ++G().sessions;
        return true;
    }

    void popClip() {
        if (pushed == 2) rt->PopLayer();
        if (pushed >= 1) rt->PopAxisAlignedClip();
        pushed = 0;
        pushedSerial = 0;
        clipApplied = false;
    }

    /// Everything drawn so far is in the memory when this returns -- or, on
    /// the graphics processor, handed to it: pull() reads it back.
    void end() {
        if (gc) {
            if (drawing) gc->finish(State::endFlush);
            return;
        }
        if (!drawing) return;
        popClip();
        const uint64_t from = ticksNow();
        const HRESULT hr = rt->EndDraw();
        G().endTicks += ticksNow() - from;
        drawing = false;
        if (mirror && SUCCEEDED(hr)) copyMirror(false);
        if (FAILED(hr)) {
            // A target that reports a failure is made again at its next drawing.
            failed("ID2D1RenderTarget::EndDraw", hr);
            rt.reset();
            brush.reset();
            second.reset();
            mirror.reset();
        }
    }

    /// The clip for what is drawn next (the surface is drawing). `drawn`, when the caller knows it: where the drawing
    /// lands, in the canvas's pixels; off a rounded rectangle's corners the box alone is the clip, no layer
    /// (Clip::offCorners). `inside`: the drawing is within the clip's geometry anyway, which then needs no layer either.
    void useClip(const Clip& clip, const Box* drawn = nullptr, bool inside = false) {
        const bool layer = clip.g && !inside && !(drawn && clip.offCorners(*drawn));
        // (A layer pushed for this clip already serves every drawing under it: kept, not taken off and pushed again.)
        if (clipApplied && pushedSerial == clip.serial && (pushedLayer || !layer)) {
            if (clip.round && !pushedLayer) ++G().roundUses[0];
            return;
        }
        if (clip.round) ++G().roundUses[layer ? 2 : 0];
        popClip();
        pushedSerial = clip.serial;
        pushedLayer = layer;
        clipApplied = true;
        const Box mine = bounds();
        if (!layer && clip.box.l <= mine.l && clip.box.t <= mine.t && clip.box.r >= mine.r && clip.box.b >= mine.b) return;
        const D2D1_RECT_F rect = D2D1::RectF(float(clip.box.l - ox), float(clip.box.t - oy), float(clip.box.r - ox), float(clip.box.b - oy));
        rt->SetTransform(Matrix3x2F::Identity());
        rt->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_ALIASED);
        pushed = 1;
        if (layer) {
            // (No layer object: Direct2D keeps its own since Windows 8.)
            rt->PushLayer(D2D1::LayerParameters(rect, clip.g.get(), clip.smooth ? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE : D2D1_ANTIALIAS_MODE_ALIASED,
                                                Matrix3x2F::Translation(float(-ox), float(-oy))),
                          nullptr);
            pushed = 2;
        }
    }

    /// The matrix for what is drawn next: `m` takes the drawing's coordinates to the canvas's pixels.
    void setMatrix(const Matrix3x2F& m) { rt->SetTransform(m * Matrix3x2F::Translation(float(-ox), float(-oy))); }

    /// Only `box` (of the canvas's pixels) can be drawn on, whatever the
    /// canvas's clip, which is in what is drawn already (the surface is
    /// drawing). The next useClip puts the canvas's clip back.
    void useBoxClip(const Box& box) {
        popClip();
        rt->SetTransform(Matrix3x2F::Identity());
        rt->PushAxisAlignedClip(D2D1::RectF(float(box.l - ox), float(box.t - oy), float(box.r - ox), float(box.b - oy)), D2D1_ANTIALIAS_MODE_ALIASED);
        pushed = 1;
        pushedSerial = 0;
        clipApplied = false;
    }

    // On Adreno a whole-target Clear can run before earlier drawing and
    // leave the previous picture over fullscreen video. Two partial clears
    // keep their order. The first clear of an untouched target needs one.
    void wipe(const Box& box, const D2D1_COLOR_F& color) {
        Box part = box;
        if (!gpuAhead.empty() && box.covers(bounds()) && box.height() > 1) {
            part.b = part.t + box.height() / 2;
            useBoxClip(part);
            rt->Clear(color);
            part.t = part.b;
            part.b = box.b;
        }
        useBoxClip(part);
        rt->Clear(color);
        popClip();
        drew(box);
    }
};

void GpuContext::finish(int why) {
    if (owner) owner->detach();
    if (inDraw) {
        inDraw = false;
        const uint64_t from = ticksNow();
        const HRESULT hr = dc->EndDraw();
        const uint64_t took = ticksNow() - from;
        State& s = G();
        s.endTicks += took;
        s.endsBy[why]++;
        s.endTicksBy[why] += took;
        if (FAILED(hr)) gpuFailed("ID2D1DeviceContext::EndDraw", hr, dev);
    }
    // (Not drawing, what is waiting here was handed over by an EndDraw of present's: kept now all the same.)
    handedOver();
}

void GpuContext::handedOver() {
    for (Ref<ID2D1Bitmap1>& b : givenAfter) giveBitmap(std::move(b), false, dev);
    givenAfter.clear();
}

/// Direct2D and DirectWrite, at the first call from the core. False when the
/// device has not got them, or Direct2D cannot draw into memory.
bool start();

inline bool started() {
    const int state = G().started.load(std::memory_order_acquire);
    return state > 0 || (state == 0 && start());
}

// MARK: Shapes Direct2D keeps

/// A path as megler.h's draw_path has it, as a geometry. A stream that is not
/// well formed ends where it goes wrong; a figure with nothing after its
/// MOVE is left out. Null when nothing is in it.
Ref<ID2D1PathGeometry> pathGeometry(const float* path, int count, int fill) {
    Ref<ID2D1PathGeometry> geometry;
    Ref<ID2D1GeometrySink> sink;
    if (!path || count <= 0) return geometry;
    if (FAILED(G().d2d->CreatePathGeometry(geometry.put())) || FAILED(geometry->Open(sink.put()))) {
        geometry.reset();
        return geometry;
    }
    sink->SetFillMode(fill == MEGLER_GFX_EVEN_ODD ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING);
    D2D1_POINT_2F start = D2D1::Point2F(0, 0);
    bool moved = false, open = false, any = false;
    int i = 0;
    while (i < count) {
        if (!(path[i] >= 0 && path[i] <= 4)) break;
        const int verb = int(path[i++]);
        const int need = verb == MEGLER_GFX_PATH_QUAD ? 4 : verb == MEGLER_GFX_PATH_CUBIC ? 6 : verb == MEGLER_GFX_PATH_CLOSE ? 0 : 2;
        if (i + need > count) break;
        // (Numbers, and none so large that arithmetic on it stops being one: see sane().)
        bool finite = true;
        for (int k = 0; k < need; k++) finite = finite && std::isfinite(path[i + k]) && std::fabs(path[i + k]) < 1.0e9f;
        if (!finite) break;
        if (verb == MEGLER_GFX_PATH_MOVE) {
            if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
            open = false;
            moved = true;
            start = D2D1::Point2F(path[i], path[i + 1]);
        } else if (verb == MEGLER_GFX_PATH_CLOSE) {
            if (open) sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            open = false;
            moved = false;
        } else {
            if (!open) {
                // (A stream that begins without a MOVE begins at the origin, as Android's Path does.)
                sink->BeginFigure(moved ? start : D2D1::Point2F(0, 0), D2D1_FIGURE_BEGIN_FILLED);
                open = true;
                any = true;
            }
            if (verb == MEGLER_GFX_PATH_LINE) {
                sink->AddLine(D2D1::Point2F(path[i], path[i + 1]));
            } else if (verb == MEGLER_GFX_PATH_QUAD) {
                sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(path[i], path[i + 1]), D2D1::Point2F(path[i + 2], path[i + 3])));
            } else {
                sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(path[i], path[i + 1]), D2D1::Point2F(path[i + 2], path[i + 3]),
                                                    D2D1::Point2F(path[i + 4], path[i + 5])));
            }
        }
        i += need;
    }
    if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close()) || !any) geometry.reset();
    return geometry;
}

/// A stroke's caps, joins and miter limit as Direct2D keeps them. Android's
/// miter limit and Direct2D's are the same number: with "miter or bevel" a
/// corner is bevelled when its miter would be longer than the limit times
/// the width (seen: with 4, between corners of 29.2 and 28.8 degrees).
/// `hairline`: a pixel wide whatever the matrix, which needs ID2D1Factory1.
Ref<ID2D1StrokeStyle> strokeStyle(int cap, int join, float miterLimit, bool hairline) {
    State& s = G();
    uint32_t miterBits;
    memcpy(&miterBits, &miterLimit, 4);
    const uint64_t key = uint64_t(miterBits) << 8 | uint64_t(cap & 3) << 4 | uint64_t(join & 3) << 2 | (hairline ? 1 : 0);
    std::lock_guard<std::mutex> lock(s.strokeMutex);
    auto found = s.strokes.find(key);
    if (found != s.strokes.end()) return found->second;
    const D2D1_CAP_STYLE capStyle = cap == MEGLER_GFX_CAP_ROUND ? D2D1_CAP_STYLE_ROUND : cap == MEGLER_GFX_CAP_SQUARE ? D2D1_CAP_STYLE_SQUARE : D2D1_CAP_STYLE_FLAT;
    const D2D1_LINE_JOIN joinStyle =
        join == MEGLER_GFX_JOIN_ROUND ? D2D1_LINE_JOIN_ROUND : join == MEGLER_GFX_JOIN_BEVEL ? D2D1_LINE_JOIN_BEVEL : D2D1_LINE_JOIN_MITER_OR_BEVEL;
    Ref<ID2D1StrokeStyle> style;
    HRESULT hr;
    if (hairline && s.d2d1) {
        D2D1_STROKE_STYLE_PROPERTIES1 properties = {};
        properties.startCap = properties.endCap = properties.dashCap = capStyle;
        properties.lineJoin = joinStyle;
        properties.miterLimit = miterLimit;
        properties.dashStyle = D2D1_DASH_STYLE_SOLID;
        properties.transformType = D2D1_STROKE_TRANSFORM_TYPE_HAIRLINE;
        Ref<ID2D1StrokeStyle1> style1;
        hr = s.d2d1->CreateStrokeStyle(&properties, nullptr, 0, style1.put());
        if (SUCCEEDED(hr)) style = Ref<ID2D1StrokeStyle>(style1);
    } else {
        hr = s.d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(capStyle, capStyle, capStyle, joinStyle, miterLimit), nullptr, 0, style.put());
    }
    if (FAILED(hr)) {
        failed("ID2D1Factory::CreateStrokeStyle", hr);
        style.reset();
        return style;
    }
    // (An app can ask for any miter limit: the table is not let grow for ever. A style in use is held by who uses it.)
    if (s.strokes.size() >= 256) s.strokes.clear();
    s.strokes.emplace(key, style);
    return style;
}

// MARK: Shaders

constexpr uint32_t canvasMagic = 0x31764347, shaderMagic = 0x31687347, faceMagic = 0x31667447;

struct Shader {
    uint32_t magic = shaderMagic;
    enum Kind { linear, radial, sweep, bitmap } kind = linear;
    // The brushes Direct2D fills with (not for a sweep), [0] for surfaces in
    // memory and [1] for those on the graphics processor, each made when it
    // is first drawn with (brushFor): their matrix, opacity and sampling are
    // set for each drawing, under `mutex`.
    std::mutex mutex;
    Ref<ID2D1Brush> brushes[2];
    Ref<ID2D1BitmapBrush> bitmapBrushes[2];
    const GpuDevice* brushDev = nullptr;       // the device brushes[1] is of: made again once another is drawn with
    Matrix3x2F local = Matrix3x2F::Identity(); // shader coordinates to the drawing's
    bool opaque = false;                       // every colour it can give has alpha 255
    // What it was made of. A gradient: the line from `from` to `to`, or the circle round `from`, and the stops.
    D2D1_POINT_2F from = {}, to = {};
    float radius = 0;
    std::vector<D2D1_GRADIENT_STOP> stops;
    D2D1_EXTEND_MODE extend = D2D1_EXTEND_MODE_CLAMP;
    // A bitmap: its pixels as they were when it was made (the graphics processor's brush is the kept bitmap's).
    std::vector<uint32_t> pixels;
    int width = 0, height = 0;
    // A sweep: where its centre is, and its colours at 1024 angles, premultiplied.
    float cx = 0, cy = 0;
    std::vector<uint32_t> table;

    /// The brush for a surface on the graphics processor or in memory, made
    /// now if it has not been. Null when it cannot be. Under `mutex`.
    ID2D1Brush* brushFor(bool onGpu);
    ID2D1BitmapBrush* bitmapBrushFor(bool onGpu) {
        brushFor(onGpu);
        return bitmapBrushes[onGpu ? 1 : 0].get();
    }
};

Shader* shaderOf(void* handle) {
    Shader* s = static_cast<Shader*>(handle);
    return s && s->magic == shaderMagic ? s : nullptr;
}

/// The colour of a gradient at t in 0..1: between two stops interpolated as
/// it stands, not premultiplied (the stops' positions never go down).
uint32_t gradientAt(const uint32_t* colors, const float* positions, int count, float t) {
    if (count <= 0) return 0;
    if (count == 1 || t <= positions[0]) return colors[0];
    for (int i = 1; i < count; i++) {
        if (t <= positions[i]) {
            const float span = positions[i] - positions[i - 1], k = span > 0 ? (t - positions[i - 1]) / span : 1;
            uint32_t out = 0;
            for (int shift = 0; shift < 32; shift += 8) {
                const float a = float((colors[i - 1] >> shift) & 255), b = float((colors[i] >> shift) & 255);
                out |= uint32_t(std::lround(a + (b - a) * k)) << shift;
            }
            return out;
        }
    }
    return colors[count - 1];
}

D2D1_EXTEND_MODE extendOf(int tile) {
    return tile == MEGLER_GFX_TILE_REPEAT ? D2D1_EXTEND_MODE_WRAP : tile == MEGLER_GFX_TILE_MIRROR ? D2D1_EXTEND_MODE_MIRROR : D2D1_EXTEND_MODE_CLAMP;
}

/// A gradient's stops as Direct2D takes them, and whether every colour of
/// them is opaque.
std::vector<D2D1_GRADIENT_STOP> stopsOf(const uint32_t* colors, const float* positions, int count, bool* opaque) {
    std::vector<D2D1_GRADIENT_STOP> stops(static_cast<size_t>(count));
    *opaque = true;
    for (int i = 0; i < count; i++) {
        float at = positions ? positions[i] : count > 1 ? float(i) / float(count - 1) : 0;
        if (!(at >= 0)) at = 0;
        if (at > 1) at = 1;
        stops[size_t(i)].position = at;
        stops[size_t(i)].color = colorOf(colors[i]);
        if ((colors[i] >> 24) != 255) *opaque = false;
    }
    return stops;
}

/// What makes the brushes and bitmaps several surfaces share: the render
/// target of one pixel for those in memory (software render targets of one
/// factory share what they make), the graphics processor's resource context
/// for the others (a device's contexts share what they make).
ID2D1RenderTarget* resourceMaker(bool onGpu) {
    State& s = G();
    if (onGpu) {
        const GpuDevice* d = gpuDev();
        return d && d->resource && !gpuGone() ? d->resource.get() : nullptr;
    }
    return s.resource ? s.resource->rt.get() : nullptr;
}

Ref<ID2D1Bitmap1> keptBitmap(const GpuDevice* d, const megler_gfx_image& image);

/// A gradient's stops made into a collection by `maker`, kept: Yandex Maps made a LinearGradient in one drawing after
/// another, each stops' collection made anew -- on the graphics processor a texture of its own -- and Gfx.shLinear was 13%
/// of its main thread (package 536). The same stops and extend mode give the same collection, which the brushes share
/// (a brush's own matrix and opacity are its own). Null, with `*hr`, when it cannot be made.
Ref<ID2D1GradientStopCollection> gradientStops(ID2D1RenderTarget* maker, const std::vector<D2D1_GRADIENT_STOP>& stops, D2D1_EXTEND_MODE extend,
                                               HRESULT* hr) {
    State& s = G();
    std::string key(reinterpret_cast<const char*>(&maker), sizeof(maker));
    key.append(reinterpret_cast<const char*>(&extend), sizeof(extend));
    key.append(reinterpret_cast<const char*>(stops.data()), stops.size() * sizeof(D2D1_GRADIENT_STOP));
    *hr = S_OK;
    {
        std::lock_guard<std::mutex> lock(s.gradientMutex);
        auto found = s.gradients.find(key);
        if (found != s.gradients.end()) return found->second;
    }
    Ref<ID2D1GradientStopCollection> made;
    // Colours as they are (gamma 2.2 is "no conversion"), interpolated straight and premultiplied afterwards, which is what
    // ID2D1RenderTarget's collection does.
    *hr = maker->CreateGradientStopCollection(stops.data(), UINT32(stops.size()), D2D1_GAMMA_2_2, extend, made.put());
    if (FAILED(*hr)) return Ref<ID2D1GradientStopCollection>();
    std::lock_guard<std::mutex> lock(s.gradientMutex);
    // (An app can make any number of them: the table is not let grow for ever. One in use is held by its brushes.)
    if (phone81 && s.trimmed >= 2) return made;
    if (s.gradients.size() >= 256) s.gradients.clear();
    s.gradients.emplace(key, made);
    return made;
}

ID2D1Brush* Shader::brushFor(bool onGpu) {
    const int k = onGpu ? 1 : 0;
    if (onGpu && brushDev != gpuDev()) {
        // (A device lost and replaced since it was made: a brush of the new one's, a bitmap's from the shader's own pixels.)
        brushes[1].reset();
        bitmapBrushes[1].reset();
        brushDev = gpuDev();
    }
    if (brushes[k] || kind == sweep) return brushes[k].get();
    ID2D1RenderTarget* maker = resourceMaker(onGpu);
    if (!maker) return nullptr;
    HRESULT hr = S_OK;
    if (kind == bitmap) {
        Ref<ID2D1Bitmap> image;
        const D2D1_BITMAP_PROPERTIES properties = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        hr = maker->CreateBitmap(D2D1::SizeU(UINT32(width), UINT32(height)), pixels.data(), UINT32(width) * 4, properties, image.put());
        if (SUCCEEDED(hr))
            hr = maker->CreateBitmapBrush(image.get(), D2D1::BitmapBrushProperties(extend, extend, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR),
                                          bitmapBrushes[k].put());
        if (SUCCEEDED(hr)) brushes[k] = Ref<ID2D1Brush>(bitmapBrushes[k]);
    } else {
        Ref<ID2D1GradientStopCollection> collection = gradientStops(maker, stops, extend, &hr);
        if (SUCCEEDED(hr) && kind == linear) {
            Ref<ID2D1LinearGradientBrush> brush;
            hr = maker->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(from, to), collection.get(), brush.put());
            if (SUCCEEDED(hr)) brushes[k] = Ref<ID2D1Brush>(brush);
        } else if (SUCCEEDED(hr)) {
            Ref<ID2D1RadialGradientBrush> brush;
            hr = maker->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(from, D2D1::Point2F(0, 0), radius, radius), collection.get(), brush.put());
            if (SUCCEEDED(hr)) brushes[k] = Ref<ID2D1Brush>(brush);
        }
    }
    if (FAILED(hr)) {
        if (onGpu) gpuFailed("making a shader's brush", hr, brushDev);
        else failed("making a shader's brush", hr);
        brushes[k].reset();
        bitmapBrushes[k].reset();
    }
    return brushes[k].get();
}

// MARK: Canvases

/// How many pixels of a canvas's own memory are kept from one drawing to the
/// next (a megabyte's worth).
constexpr size_t scratchKept = 256 * 1024;

/// One save: the clip it will bring back, and the layer it began, if it did.
struct Level {
    Clip clip;
    bool isLayer = false;
    std::unique_ptr<Surface> layer; // the layer's picture; null for a layer with no extent
    int alpha = 255, blend = MEGLER_GFX_BLEND_SRC_OVER;
    float blurSigma = 0;            // save_layer_blur's: the blur's standard deviation in pixels, 0 for none ...
    bool blurClamp = false;         // ... and whether what lies beyond the layer is its edge carried on
};

/// A render target made over one part of a canvas's memory, kept for the
/// next time that part is drawn on (Canvas::fitBase).
struct PartTarget {
    Box box;
    Ref<ID2D1RenderTarget> rt;
    Ref<ID2D1SolidColorBrush> brush, second;
    Ref<IWICBitmap> mirror;
};

/// How many such targets a canvas keeps: the window's few dirty rectangles
/// that come back frame after frame (a spinner, a caret, a list's row).
constexpr size_t partTargetsKept = 4;

struct Canvas {
    uint32_t magic = canvasMagic;
    uint64_t serial = G().canvasSerial.fetch_add(1); // its own, never another's
    Surface base;                  // the memory, or the part of it the clip leaves open (fitBase); on the graphics processor all of it
    uint8_t* memory = nullptr;     // the canvas's memory as a whole
    int memoryW = 0, memoryH = 0, memoryStride = 0;
    GpuContext* gc = nullptr;      // on the graphics processor: what base and the layers are drawn through
    // Drawn in memory for want of a device (the device lost under it, or made while there was none): back on the graphics
    // processor at its first call once there is one (canvasOf), tried once for each device.
    bool wantsGpu = false;
    const GpuDevice* triedDev = nullptr;
    std::vector<PartTarget> parts; // render targets made over parts of it before, newest last
    std::vector<Level> levels;     // levels.back() is the state in force; levels[0] is the canvas's own
    Matrix3x2F matrix = Matrix3x2F::Identity();
    Surface cover, source, extra;  // memory of the canvas's own that a drawing call is put together in
    std::vector<uint8_t> blurA, blurB;
    std::vector<uint32_t> tint;    // a bitmap's pixels as a paint's alpha and colour filter make them
    // A changing large image (software video) gets a private upload texture, each of the last few drawn: a player that
    // draws its frames into bitmaps in turn (MediaCodec onto a SurfaceTexture, three) has each frame put into its
    // bitmap's texture, not into a texture made for the frame. Never shared with another canvas or a persistent bitmap
    // shader.
    struct Changing {
        uint32_t id = 0, version = 0;
        int w = 0, h = 0;
        uint64_t used = 0;
        Ref<ID2D1Bitmap1> bitmap;
    };
    enum { changings = 4 };
    Changing changing[changings];
    uint64_t changingClock = 0;
    // On the graphics processor, what a drawing call is put together in there (workSurface): its colours times its
    // coverage, the coverage alone, colours or a shadow's coverage before they are cut, and a copy of the picture.
    enum { workA, workC, workS, workD, workK, works };
    Surface work[works];

    Clip& clip() { return levels.back().clip; }

    /// What is drawn into now: the innermost layer's picture, or the bitmap.
    /// Null inside a layer that has no extent.
    Surface* target() {
        for (size_t i = levels.size(); i-- > 0;)
            if (levels[i].isLayer) return levels[i].layer.get();
        if (!base.gc) fitBase();
        return &base;
    }

    /// The graphics processor's device is gone: the canvas is drawn in
    /// memory until a new one is made. Its memory has what the last flush put
    /// there; an open layer keeps what was read back of it, which is nothing
    /// unless something had to be put on in memory.
    void leaveGpu() {
        if (!gc) return;
        wantsGpu = true;
        for (Changing& c : changing) c = Changing();
        for (Level& level : levels)
            if (level.layer && level.layer->gc) {
                level.layer->memory();
                level.layer->forgetGpu();
            }
        for (Surface& s : work) s.forgetGpu();
        base.forgetGpu();
        base.px = memory;
        base.w = memoryW;
        base.h = memoryH;
        base.stride = memoryStride;
        base.ox = base.oy = 0;
        delete gc;
        gc = nullptr;
    }

    /// Drawn on the graphics processor from here on, with the device `d`: a
    /// context and a target bitmap of the canvas's size, the memory going up
    /// before the first drawing that does not replace it (as canvas_new makes
    /// one; and again once a lost device is replaced, what was drawn in
    /// memory meanwhile put into the memory first). False, the canvas left in
    /// memory, where the device takes no bitmap of its size or has no room.
    bool enterGpu(const GpuDevice* d) {
        if (gc || !d || !memory || UINT32(memoryW) > d->maxSize || UINT32(memoryH) > d->maxSize) return false;
        GpuContext* context = takeContext(d);
        Ref<ID2D1Bitmap1> picture = context ? takeBitmap(d, memoryW, memoryH, false) : Ref<ID2D1Bitmap1>();
        if (!picture) {
            giveContext(context);
            return false;
        }
        // (What the software render targets have drawn goes into the memory, and they go: the memory is the picture's.)
        base.end();
        base.rt.reset();
        base.brush.reset();
        base.second.reset();
        base.mirror.reset();
        parts.clear();
        base.px = memory;
        base.w = memoryW;
        base.h = memoryH;
        base.stride = memoryStride;
        base.ox = base.oy = 0;
        gc = context;
        base.gc = gc;
        base.gpu = std::move(picture);
        base.rt = Ref<ID2D1RenderTarget>(gc->dc);
        base.brush = gc->brush;
        base.second = gc->second;
        base.gpuAhead = Box();
        base.memAhead = base.bounds();
        return true;
    }

    /// The bitmap's render target made over the part of the memory the clip
    /// leaves open, when that is a small part of a large bitmap. A software
    /// render target's memory is copied in and out whole at every BeginDraw
    /// and EndDraw, whatever little is drawn: 0.9 ms for a 720x1280 window on
    /// the phone, a dozen milliseconds a frame for a window that redraws a
    /// small part of itself. So base covers what the clip leaves open; a
    /// drawing whose clip goes beyond it ends the drawing so far and moves
    /// base, and a new drawing on a canvas starts from what its clip asks.
    void fitBase() {
        if (!memory) return;
        Box full;
        full.r = memoryW;
        full.b = memoryH;
        Box want = clip().box;
        want.intersect(full);
        if (want.empty()) return;
        const Box now = base.bounds();
        const bool covers = want.l >= now.l && want.t >= now.t && want.r <= now.r && want.b <= now.b;
        // Small bitmaps, and clips that leave most of one open: the whole of it, as before.
        Box region = want;
        if (int64_t(memoryW) * memoryH < int64_t(256) * 256 || int64_t(region.width()) * region.height() * 2 > int64_t(memoryW) * memoryH) region = full;
        if (covers && (base.drawing || (region.l == now.l && region.t == now.t && region.r == now.r && region.b == now.b))) return;
        moveBase(region);
    }

    void moveBase(const Box& region) {
        base.end();
        // The target over the part it covered is kept; one made over the new part before is taken back.
        if (base.rt) {
            PartTarget kept;
            kept.box = base.bounds();
            kept.rt = std::move(base.rt);
            kept.brush = std::move(base.brush);
            kept.second = std::move(base.second);
            kept.mirror = std::move(base.mirror);
            parts.push_back(std::move(kept));
        }
        base.rt.reset();
        base.brush.reset();
        base.second.reset();
        base.mirror.reset();
        for (size_t i = parts.size(); i-- > 0;) {
            const Box& b = parts[i].box;
            if (b.l != region.l || b.t != region.t || b.r != region.r || b.b != region.b) continue;
            base.rt = std::move(parts[i].rt);
            base.brush = std::move(parts[i].brush);
            base.second = std::move(parts[i].second);
            base.mirror = std::move(parts[i].mirror);
            parts.erase(parts.begin() + std::ptrdiff_t(i));
            break;
        }
        while (parts.size() > partTargetsKept) parts.erase(parts.begin());
        base.px = memory + size_t(region.t) * size_t(memoryStride) + size_t(region.l) * 4;
        base.w = region.width();
        base.h = region.height();
        base.ox = region.l;
        base.oy = region.t;
        ++G().partTargets;
    }
};

/// A lost device made again, if it is time to (GfxHost.h, "A lost device"); by one thread, the others drawing in memory meanwhile.
void maybeRecover();

Canvas* canvasOf(void* handle) {
    Canvas* c = static_cast<Canvas*>(handle);
    if (!c || c->magic != canvasMagic) return nullptr;
    // (Every call on a canvas comes through here, on the thread that draws it: the place to leave a lost device, and to come
    // back to the graphics processor once another is made -- at a call with no layer open, which would have to move too.)
    maybeRecover();
    if (c->gc && !gpuCurrent(c->gc->dev)) c->leaveGpu();
    if (!c->gc && c->wantsGpu && !gpuGone()) {
        GpuDevice* d = gpuDev();
        bool layer = false;
        for (const Level& level : c->levels) layer = layer || level.isLayer;
        if (d && d != c->triedDev && !layer) {
            c->triedDev = d;
            if (c->enterGpu(d)) c->wantsGpu = false;
        }
    }
    return c;
}

void touchClip(Clip& clip) { clip.serial = G().clipSerial.fetch_add(1); }

Ref<ID2D1Geometry> rectangleGeometry(const Box& box) {
    Ref<ID2D1RectangleGeometry> rect;
    Ref<ID2D1Geometry> out;
    if (SUCCEEDED(G().d2d->CreateRectangleGeometry(D2D1::RectF(float(box.l), float(box.t), float(box.r), float(box.b)), rect.put()))) out = Ref<ID2D1Geometry>(rect);
    return out;
}

Ref<ID2D1Geometry> transformed(ID2D1Geometry* geometry, const Matrix3x2F& m) {
    Ref<ID2D1TransformedGeometry> moved;
    Ref<ID2D1Geometry> out;
    if (geometry && SUCCEEDED(G().d2d->CreateTransformedGeometry(geometry, m, moved.put()))) out = Ref<ID2D1Geometry>(moved);
    return out;
}

/// `a` and `b`, both in the canvas's pixels, combined into one geometry.
Ref<ID2D1Geometry> combined(ID2D1Geometry* a, ID2D1Geometry* b, D2D1_COMBINE_MODE mode) {
    Ref<ID2D1PathGeometry> result;
    Ref<ID2D1GeometrySink> sink;
    Ref<ID2D1Geometry> out;
    HRESULT hr = G().d2d->CreatePathGeometry(result.put());
    if (SUCCEEDED(hr)) hr = result->Open(sink.put());
    if (SUCCEEDED(hr)) hr = a->CombineWithGeometry(b, mode, nullptr, sink.get());
    if (SUCCEEDED(hr)) hr = sink->Close();
    if (FAILED(hr)) {
        failed("ID2D1Geometry::CombineWithGeometry", hr);
        return out;
    }
    out = Ref<ID2D1Geometry>(result);
    return out;
}

/// A shape, in the canvas's pixels, taken into the clip: what is inside both
/// stays (INTERSECT), or the shape is cut out (DIFFERENCE). `cover` is the
/// pixels the shape can touch.
void clipByGeometry(Clip& clip, ID2D1Geometry* shape, const Box& cover, int op, bool smooth) {
    // (Whatever the geometry becomes, it is not known to be one rounded rectangle: clipPath says so when it is.)
    clip.round = false;
    if (clip.box.empty()) return;
    if (op == MEGLER_GFX_CLIP_INTERSECT) {
        if (!shape) {
            // Nothing is inside a shape with nothing in it.
            clip.box.r = clip.box.l;
        } else {
            clip.box.intersect(cover);
            if (clip.g) {
                Ref<ID2D1Geometry> both = combined(clip.g.get(), shape, D2D1_COMBINE_MODE_INTERSECT);
                if (both) clip.g = both;
            } else {
                shape->AddRef();
                clip.g.attach(shape);
            }
            clip.smooth = clip.smooth || smooth;
        }
    } else if (shape) {
        Ref<ID2D1Geometry> from = clip.g ? clip.g : rectangleGeometry(clip.box);
        if (from) {
            Ref<ID2D1Geometry> rest = combined(from.get(), shape, D2D1_COMBINE_MODE_EXCLUDE);
            if (rest) {
                clip.g = rest;
                clip.smooth = clip.smooth || smooth;
            }
        }
    }
    touchClip(clip);
}

// MARK: Putting a drawing onto the picture by this file's own arithmetic

/// Where the colours of a composed drawing come from.
struct Source {
    uint32_t solid = 0;               // premultiplied: the colour, when the two below are null
    const Surface* pixels = nullptr;  // a picture of the canvas's pixels
    const Shader* sweep = nullptr;    // a sweep gradient ...
    Matrix3x2F toShader;              // ... and what takes a pixel's centre to its coordinates
    uint32_t alpha = 255;             // multiplies every colour (a paint's, a layer's)
    int filterMode = -1;              // a colour filter: megler.h, "THE PAINT"
    uint32_t filter = 0;              // premultiplied
};

inline uint32_t sweepAt(const Shader& s, const Matrix3x2F& toShader, int x, int y) {
    const D2D1_POINT_2F p = toShader.TransformPoint(D2D1::Point2F(float(x) + 0.5f, float(y) + 0.5f));
    // Position 0 points along +x and positions grow clockwise as seen on screen, y being down.
    float turn = std::atan2(p.y - s.cy, p.x - s.cx) * 0.15915494f;
    if (turn < 0) turn += 1;
    const int index = std::min(1023, std::max(0, int(turn * 1024.0f)));
    return s.table[size_t(index)];
}

/// `box` of the target gets the source, as far as `cover` says (the alpha
/// byte of each of its pixels is how much of the pixel is covered; null:
/// all of every pixel), by the transfer mode. Both pictures are of the same
/// canvas, and the target is not drawing.
void composeUntimed(Surface& target, Box box, const Source& src, const Surface* cover, int blend);

/// compose, its time and pixels counted for the log's line. A target on the
/// graphics processor is read back where the drawing goes, put together in
/// memory, and uploaded again there.
void compose(Surface& target, Box box, const Source& src, const Surface* cover, int blend) {
    const uint64_t from = ticksNow();
    if (target.gc) {
        box.intersect(target.bounds());
        if (box.empty() || !target.pull(box)) return;
        composeUntimed(target, box, src, cover, blend);
        target.upload(box);
        ++G().throughMemory;
    } else {
        composeUntimed(target, box, src, cover, blend);
    }
    G().composeTicks += ticksNow() - from;
    if (!box.empty()) G().composedPixels += uint64_t(box.width()) * uint64_t(box.height());
}

void composeUntimed(Surface& target, Box box, const Source& src, const Surface* cover, int blend) {
    box.intersect(target.bounds());
    if (cover) box.intersect(cover->bounds());
    if (src.pixels) box.intersect(src.pixels->bounds());
    if (box.empty()) return;
    const bool keeps = keepsUncovered(blend);
    const bool plain = !src.pixels && !src.sweep;
    uint32_t solid = faded(src.solid, src.alpha);
    if (plain && src.filterMode >= 0) solid = blended(src.filterMode, src.filter, solid);
    for (int y = box.t; y < box.b; y++) {
        uint32_t* d = target.row(y) + (box.l - target.ox);
        const uint32_t* c = cover ? cover->row(y) + (box.l - cover->ox) : nullptr;
        const uint32_t* p = src.pixels ? src.pixels->row(y) + (box.l - src.pixels->ox) : nullptr;
        const int n = box.width();
        if (plain && !c) {
            // The whole of every pixel in one colour: drawColor, and the frame's first call.
            if (blend == MEGLER_GFX_BLEND_SRC || blend == MEGLER_GFX_BLEND_CLEAR || (blend == MEGLER_GFX_BLEND_SRC_OVER && (solid >> 24) == 255)) {
                std::fill(d, d + n, blend == MEGLER_GFX_BLEND_CLEAR ? 0u : solid);
            } else {
                for (int x = 0; x < n; x++) d[x] = blended(blend, solid, d[x]);
            }
            continue;
        }
        for (int x = 0; x < n; x++) {
            const uint32_t covered = c ? c[x] >> 24 : 255;
            if (!covered) continue;
            uint32_t s;
            if (plain) {
                s = solid;
            } else {
                s = p ? p[x] : sweepAt(*src.sweep, src.toShader, box.l + x, y);
                // (Most of a layer is often nothing at all, and nothing leaves most modes' pictures as they are.)
                if (!s && keeps && src.filterMode < 0) continue;
                s = faded(s, src.alpha);
                if (src.filterMode >= 0) s = blended(src.filterMode, src.filter, s);
            }
            if (covered == 255) {
                d[x] = blended(blend, s, d[x]);
            } else if (keeps) {
                d[x] = blended(blend, faded(s, covered), d[x]);
            } else {
                d[x] = addPixels(faded(d[x], 255 - covered), blended(blend, faded(s, covered), d[x]));
            }
        }
    }
}

/// How much of each pixel of `box` the clip lets through, when the clip is
/// more than its box: into the canvas's `extra` picture. Null when the clip
/// is its box, which lets every pixel through whole.
const Surface* clipCover(Canvas& cv, const Box& box) {
    Clip& clip = cv.clip();
    if (!clip.g) return nullptr;
    Surface& s = cv.extra;
    if (!s.allocate(box) || !s.begin()) return nullptr;
    s.useClip(clip);
    s.rt->SetTransform(Matrix3x2F::Identity());
    s.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    s.brush->SetColor(D2D1::ColorF(1, 1, 1, 1));
    s.rt->FillRectangle(D2D1::RectF(0, 0, float(s.w), float(s.h)), s.brush.get());
    s.end();
    return &s;
}

// MARK: What a call draws

struct Shaped;
struct TextRun;

/// The shape of one drawing call, which can be drawn as it is (onto the
/// picture), in white (to learn which pixels it covers), or as a shadow.
struct Ink {
    enum Kind { rectangle, rounded, oval, geometry, glyphs } kind = rectangle;
    D2D1_RECT_F box = {};            // the first three
    float rx = 0, ry = 0;
    ID2D1Geometry* shape = nullptr;  // geometry
    const float* path = nullptr;     // ... and, made from a path, that path as megler.h has it (to keep its shadow by)
    int pathCount = 0, pathFill = 0;
    const Shaped* text = nullptr;    // glyphs: a run laid out ...
    Matrix3x2F textMatrix;           // ... and what takes its own coordinates (the baseline's start at 0, 0) to the drawing's
    int style = MEGLER_GFX_FILL;
    float strokeWidth = 0;           // 0: a hairline
    Ref<ID2D1StrokeStyle> stroke;
    float reach = 0;                 // how far beyond the outline a stroke can draw, in the drawing's coordinates
    bool smooth = true;
    // The box of all of it in the drawing's coordinates, the stroke's reach not counted in.
    float l = 0, t = 0, r = 0, b = 0;
};

void drawGlyphs(Surface& s, const Ink& ink, const Matrix3x2F& world, ID2D1Brush* brush, bool ownColours, uint32_t alpha);
Ref<ID2D1Geometry> glyphOutlines(const Shaped& shaped, const Matrix3x2F& textMatrix);

/// The pixels of the canvas the ink can touch: for memory to draw it in.
Box inkCover(const Ink& ink, const Matrix3x2F& m) {
    const bool stroked = ink.style != MEGLER_GFX_FILL && ink.kind != Ink::glyphs;
    const float reach = stroked ? ink.reach : 0;
    // (A hairline is a pixel wide whatever the matrix: its reach is in pixels.)
    return coverOf(m, ink.l - reach, ink.t - reach, ink.r + reach, ink.b + reach, stroked && !(ink.strokeWidth > 0) ? 3 : 2);
}

/// The ink on a surface that is drawing, through `m` (the drawing's
/// coordinates to the canvas's pixels), filled with `brush`.
void drawInk(Surface& s, const Ink& ink, const Matrix3x2F& m, ID2D1Brush* brush, bool ownColours, uint32_t alpha) {
    ID2D1RenderTarget* rt = s.rt.get();
    if (ink.kind == Ink::glyphs) {
        rt->SetTextAntialiasMode(ink.smooth ? D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE : D2D1_TEXT_ANTIALIAS_MODE_ALIASED);
        drawGlyphs(s, ink, m, brush, ownColours, alpha);
        return;
    }
    s.setMatrix(m);
    rt->SetAntialiasMode(ink.smooth ? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE : D2D1_ANTIALIAS_MODE_ALIASED);
    const bool fill = ink.style != MEGLER_GFX_STROKE, outline = ink.style != MEGLER_GFX_FILL;
    // A hairline's style makes it a pixel wide; without such a style it is as wide as a pixel is long under the matrix, about.
    float width = ink.strokeWidth;
    if (outline && !(width > 0)) width = G().d2d1 ? 1.0f : 1.0f / meanScale(m);
    switch (ink.kind) {
    case Ink::rectangle:
        if (fill) rt->FillRectangle(ink.box, brush);
        if (outline) rt->DrawRectangle(ink.box, brush, width, ink.stroke.get());
        break;
    case Ink::rounded:
        if (fill) rt->FillRoundedRectangle(D2D1::RoundedRect(ink.box, ink.rx, ink.ry), brush);
        if (outline) rt->DrawRoundedRectangle(D2D1::RoundedRect(ink.box, ink.rx, ink.ry), brush, width, ink.stroke.get());
        break;
    case Ink::oval: {
        const D2D1_ELLIPSE ellipse = D2D1::Ellipse(D2D1::Point2F((ink.box.left + ink.box.right) / 2, (ink.box.top + ink.box.bottom) / 2),
                                                   (ink.box.right - ink.box.left) / 2, (ink.box.bottom - ink.box.top) / 2);
        if (fill) rt->FillEllipse(ellipse, brush);
        if (outline) rt->DrawEllipse(ellipse, brush, width, ink.stroke.get());
        break;
    }
    default:
        if (!ink.shape) break;
        if (fill) rt->FillGeometry(ink.shape, brush);
        if (outline) rt->DrawGeometry(ink.shape, brush, width, ink.stroke.get());
        break;
    }
}

/// Which pixels of `box` the ink covers and how much of each, the clip
/// counted in when `clipped`: into the canvas's `cover` picture, in white.
const Surface* inkCoverage(Canvas& cv, const Ink& ink, const Box& box, bool clipped) {
    Surface& s = cv.cover;
    if (!s.allocate(box) || !s.begin()) return nullptr;
    if (clipped) s.useClip(cv.clip());
    s.brush->SetColor(D2D1::ColorF(1, 1, 1, 1));
    drawInk(s, ink, cv.matrix, s.brush.get(), false, 255);
    s.end();
    return &s;
}

/// A shader's colours over all of `box`, whatever shape is drawn: into the
/// canvas's `source` picture. The brush's own coordinates are the drawing's.
const Surface* shaderPicture(Canvas& cv, Shader& shader, const Box& box, bool filterBitmap) {
    Surface& s = cv.source;
    if (!s.allocate(box) || !s.begin()) return nullptr;
    {
        std::lock_guard<std::mutex> lock(shader.mutex);
        ID2D1Brush* brush = shader.brushFor(false);
        if (!brush) {
            s.end();
            return nullptr;
        }
        brush->SetTransform(shader.local * cv.matrix);
        brush->SetOpacity(1.0f);
        if (ID2D1BitmapBrush* bitmap = shader.bitmapBrushFor(false))
            bitmap->SetInterpolationMode(filterBitmap ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        s.rt->SetTransform(Matrix3x2F::Translation(float(-box.l), float(-box.t)));
        s.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        s.rt->FillRectangle(D2D1::RectF(float(box.l), float(box.t), float(box.r), float(box.b)), brush);
    }
    s.end();
    return &s;
}

/// The widest blur a shadow is given: that of the largest radius taken (150)
/// under a matrix that does not scale. A scaled-up canvas stops there.
constexpr float maxShadowSigma = 0.57735f * 150.0f + 0.5f;

/// A Gaussian blur of the alpha bytes of a picture, in place: Android's
/// shadow radius is a standard deviation of 0.57735 * radius + 0.5.
void blurCover(Canvas& cv, Surface& s, float sigma) {
    const int reach = std::max(1, int(std::ceil(sigma * 3)));
    std::vector<float> kernel(size_t(2 * reach + 1));
    float sum = 0;
    for (int i = -reach; i <= reach; i++) sum += kernel[size_t(i + reach)] = std::exp(-float(i * i) / (2 * sigma * sigma));
    for (float& k : kernel) k /= sum;
    const size_t n = size_t(s.w) * size_t(s.h);
    cv.blurA.resize(n);
    cv.blurB.resize(n);
    for (size_t i = 0; i < n; i++) cv.blurA[i] = uint8_t(s.own[i] >> 24);
    for (int y = 0; y < s.h; y++) {
        const uint8_t* in = cv.blurA.data() + size_t(y) * size_t(s.w);
        uint8_t* out = cv.blurB.data() + size_t(y) * size_t(s.w);
        for (int x = 0; x < s.w; x++) {
            float v = 0;
            const int from = std::max(0, x - reach), to = std::min(s.w - 1, x + reach);
            for (int k = from; k <= to; k++) v += float(in[k]) * kernel[size_t(k - x + reach)];
            out[x] = uint8_t(std::min(255.0f, v + 0.5f));
        }
    }
    for (int y = 0; y < s.h; y++) {
        const int from = std::max(0, y - reach), to = std::min(s.h - 1, y + reach);
        for (int x = 0; x < s.w; x++) {
            float v = 0;
            for (int k = from; k <= to; k++) v += float(cv.blurB[size_t(k) * size_t(s.w) + size_t(x)]) * kernel[size_t(k - y + reach)];
            s.own[size_t(y) * size_t(s.w) + size_t(x)] = uint32_t(std::min(255.0f, v + 0.5f)) << 24;
        }
    }
}

/// The paint's shadow under what a call draws: the ink's coverage, blurred,
/// moved by the paint's offset and laid on in the shadow's colour. Offset
/// and radius are the drawing's own: the offset goes through the matrix as
/// a direction, the blur grows with the matrix's scale.
bool gpuShadow(Canvas& cv, Surface& target, const Ink& ink, const megler_gfx_paint& paint);

void drawShadow(Canvas& cv, Surface& target, const Ink& ink, const megler_gfx_paint& paint) {
    if (target.gc && gpuShadow(cv, target, ink, paint)) return;
    // Opaque, the shadow's colour takes the paint's alpha; otherwise it keeps its own.
    uint32_t colour = paint.shadow_color;
    if ((colour >> 24) == 255) colour = (colour & 0x00FFFFFFu) | (paint.color & 0xFF000000u);
    if ((colour >> 24) == 0) return;
    const Matrix3x2F& m = cv.matrix;
    const float sigma = std::min((0.57735f * paint.shadow_radius + 0.5f) * meanScale(m), maxShadowSigma);
    const int reach = std::max(1, int(std::ceil(sigma * 3)));
    const float movedX = paint.shadow_dx * m._11 + paint.shadow_dy * m._21, movedY = paint.shadow_dx * m._12 + paint.shadow_dy * m._22;
    if (!(std::fabs(movedX) < 32768.0f && std::fabs(movedY) < 32768.0f)) return;
    const int dx = int(std::lround(movedX)), dy = int(std::lround(movedY));
    // Where the shadow can fall, and what of the ink can throw one there.
    Box lands = inkCover(ink, cv.matrix);
    lands.inflate(reach);
    lands.move(dx, dy);
    lands.intersect(cv.clip().box);
    lands.intersect(target.bounds());
    if (lands.empty()) return;
    Box from = lands;
    from.move(-dx, -dy);
    from.inflate(reach);
    if (int64_t(from.width()) * int64_t(from.height()) > (int64_t(1) << 24)) {
        note("shadow-size", "a shadow over %d x %d pixels is not drawn (said once)", from.width(), from.height());
        return;
    }
    target.end();
    const Surface* inked = inkCoverage(cv, ink, from, false);
    if (!inked) return;
    blurCover(cv, cv.cover, sigma);
    // The blurred coverage moved to where the shadow falls: the cover the shadow's colour is laid on through.
    Surface& moved = cv.source;
    if (!moved.allocate(lands)) return;
    for (int y = lands.t; y < lands.b; y++) memcpy(moved.row(y), cv.cover.row(y - dy) + (lands.l - dx - cv.cover.ox), size_t(lands.width()) * 4);
    if (const Surface* through = clipCover(cv, lands)) {
        for (int y = lands.t; y < lands.b; y++) {
            uint32_t* m = moved.row(y);
            const uint32_t* c = through->row(y);
            for (int x = 0; x < lands.width(); x++) m[x] = mul255(m[x] >> 24, c[x] >> 24) << 24;
        }
    }
    Source src;
    src.solid = premultiplied(colour);
    compose(target, lands, src, &moved, paint.blend);
}

// MARK: Putting a drawing together on the graphics processor

/// One of the canvas's work surfaces on the graphics processor
/// (Canvas::work) covering `box`, drawing, and cleared to nothing -- or, with
/// `keep`, not drawing and as it is, for a copy to go into. Its bitmap only
/// grows and may be larger than the box; what is beyond the box is never
/// shown. Null where the box is larger than the device's bitmaps.
Surface* workSurface(Canvas& cv, int which, const Box& box, bool keep = false) {
    Surface& s = cv.work[which];
    if (!cv.gc || box.empty() || !gpuCurrent(cv.gc->dev)) return nullptr;
    s.detach();
    const D2D1_SIZE_U size = s.gpu ? s.gpu->GetPixelSize() : D2D1::SizeU(0, 0);
    if (UINT32(box.width()) > size.width || UINT32(box.height()) > size.height) {
        // (Grown by 64 pixels at a time each way, so that a box a little larger than the last does not make another.)
        const UINT32 most = cv.gc->dev->maxSize;
        const UINT32 w = std::min(most, std::max(size.width, (UINT32(box.width()) + 63) & ~63u));
        const UINT32 h = std::min(most, std::max(size.height, (UINT32(box.height()) + 63) & ~63u));
        if (UINT32(box.width()) > w || UINT32(box.height()) > h) return nullptr;
        s.gc = cv.gc;
        s.unbind();
        s.gpu = gpuBitmap(cv.gc->dev, int(w), int(h), targetOptions);
        if (!s.gpu) return nullptr;
    }
    s.gc = cv.gc;
    s.rt = Ref<ID2D1RenderTarget>(cv.gc->dc);
    s.brush = cv.gc->brush;
    s.second = cv.gc->second;
    s.px = nullptr;
    s.ox = box.l;
    s.oy = box.t;
    s.w = box.width();
    s.h = box.height();
    s.stride = s.w * 4;
    s.gpuAhead = s.memAhead = Box();
    if (keep) return &s;
    if (!s.begin()) return nullptr;
    s.rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    return &s;
}

/// The composite mode of Direct2D's that is megler.h's transfer mode, and
/// whether it is one that leaves the picture as it was where the source is
/// nothing ("bounded"), so that DrawImage can put it on by itself.
bool compositeOf(int blend, D2D1_COMPOSITE_MODE* mode, bool* bounded) {
    *bounded = true;
    switch (blend) {
    case MEGLER_GFX_BLEND_SRC_OVER: *mode = D2D1_COMPOSITE_MODE_SOURCE_OVER; return true;
    case MEGLER_GFX_BLEND_DST_OVER: *mode = D2D1_COMPOSITE_MODE_DESTINATION_OVER; return true;
    case MEGLER_GFX_BLEND_DST_OUT: *mode = D2D1_COMPOSITE_MODE_DESTINATION_OUT; return true;
    case MEGLER_GFX_BLEND_SRC_ATOP: *mode = D2D1_COMPOSITE_MODE_SOURCE_ATOP; return true;
    case MEGLER_GFX_BLEND_XOR: *mode = D2D1_COMPOSITE_MODE_XOR; return true;
    case MEGLER_GFX_BLEND_PLUS: *mode = D2D1_COMPOSITE_MODE_PLUS; return true;
    default: break;
    }
    *bounded = false;
    switch (blend) {
    case MEGLER_GFX_BLEND_SRC_IN: *mode = D2D1_COMPOSITE_MODE_SOURCE_IN; return true;
    case MEGLER_GFX_BLEND_DST_IN: *mode = D2D1_COMPOSITE_MODE_DESTINATION_IN; return true;
    case MEGLER_GFX_BLEND_SRC_OUT: *mode = D2D1_COMPOSITE_MODE_SOURCE_OUT; return true;
    case MEGLER_GFX_BLEND_DST_ATOP: *mode = D2D1_COMPOSITE_MODE_DESTINATION_ATOP; return true;
    default: return false;
    }
}

/// Direct2D's Blend effect's mode for the five of megler.h's that are blends
/// (its formula, W3C's, is megler.h's for these five: S*(1-Da) + D*(1-Sa) +
/// Sa*Da*B(S/Sa, D/Da)); false for the others. Its MULTIPLY is megler.h's
/// MULTIPLY (Android's BlendMode.MULTIPLY), not MODULATE, whose alpha is Sa*Da.
bool blendOf(int blend, D2D1_BLEND_MODE* mode) {
    switch (blend) {
    case MEGLER_GFX_BLEND_SCREEN: *mode = D2D1_BLEND_MODE_SCREEN; return true;
    case MEGLER_GFX_BLEND_OVERLAY: *mode = D2D1_BLEND_MODE_OVERLAY; return true;
    case MEGLER_GFX_BLEND_DARKEN: *mode = D2D1_BLEND_MODE_DARKEN; return true;
    case MEGLER_GFX_BLEND_LIGHTEN: *mode = D2D1_BLEND_MODE_LIGHTEN; return true;
    case MEGLER_GFX_BLEND_MULTIPLY: *mode = D2D1_BLEND_MODE_MULTIPLY; return true;
    default: return false;
    }
}

/// The ColorMatrix effect's matrix applied to premultiplied pixels as they
/// are. (Its mode called PREMULTIPLIED, the default, divides by alpha first
/// and multiplies after; STRAIGHT leaves the values alone.)
constexpr D2D1_COLORMATRIX_ALPHA_MODE matrixAsItStands = D2D1_COLORMATRIX_ALPHA_MODE_STRAIGHT;

/// A premultiplied colour as Direct2D's effects take a vector: 0..1 a channel.
inline D2D1_VECTOR_4F vectorOf(uint32_t premultipliedColour) {
    return D2D1::Vector4F(float((premultipliedColour >> 16) & 255) / 255.0f, float((premultipliedColour >> 8) & 255) / 255.0f, float(premultipliedColour & 255) / 255.0f,
                          float(premultipliedColour >> 24) / 255.0f);
}

/// A colour filter (megler.h, THE PAINT) over `colours`: each colour C becomes
/// the blend of S = the filter's colour and D = C. With S fixed, fifteen of
/// the nineteen are a sum of C, C's alpha and S, which the ColorMatrix effect
/// works out as it stands (premultiplied, clamped to 0..1); OVERLAY, DARKEN,
/// LIGHTEN and MULTIPLY are the Blend effect with the colour as a Flood.
Ref<ID2D1Image> filtered(GpuContext& g, ID2D1Image* colours, int mode, uint32_t filterColour) {
    Ref<ID2D1Image> out;
    const uint32_t f = premultiplied(filterColour);
    D2D1_BLEND_MODE blendMode;
    if (blendOf(mode, &blendMode) && mode != MEGLER_GFX_BLEND_SCREEN) {
        ID2D1Effect* flood = g.effect(GpuContext::filterFlood);
        ID2D1Effect* blend = g.effect(GpuContext::filterBlend);
        if (!flood || !blend) return out;
        // (Flood's colour is the pixel it makes, premultiplied: seen, it does not multiply by the alpha itself.)
        flood->SetValue(D2D1_FLOOD_PROP_COLOR, vectorOf(f));
        blend->SetInput(0, colours);
        blend->SetInputEffect(1, flood);
        blend->SetValue(D2D1_BLEND_PROP_MODE, blendMode);
        blend->GetOutput(out.put());
        return out;
    }
    // Each channel out = p * C + q * C's alpha + r, by the mode (for the alpha channel C and its alpha are one):
    const float fa = float(f >> 24) / 255.0f;
    const D2D1_VECTOR_4F fv = vectorOf(f);
    const float fc[4] = {fv.x, fv.y, fv.z, fv.w};
    D2D1_MATRIX_5X4_F m = {};
    float* cell = &m._11; // row k (input R, G, B, A, then the constant), column c (output R, G, B, A): cell[k * 4 + c]
    for (int c = 0; c < 4; c++) {
        float p = 0, q = 0, r = 0;
        switch (mode) {
        case MEGLER_GFX_BLEND_CLEAR: break;
        case MEGLER_GFX_BLEND_SRC: r = fc[c]; break;
        case MEGLER_GFX_BLEND_DST: p = 1; break;
        case MEGLER_GFX_BLEND_DST_OVER: p = 1, q = -fc[c], r = fc[c]; break;
        case MEGLER_GFX_BLEND_SRC_IN: q = fc[c]; break;
        case MEGLER_GFX_BLEND_DST_IN: p = fa; break;
        case MEGLER_GFX_BLEND_SRC_OUT: q = -fc[c], r = fc[c]; break;
        case MEGLER_GFX_BLEND_DST_OUT: p = 1 - fa; break;
        case MEGLER_GFX_BLEND_SRC_ATOP: p = 1 - fa, q = fc[c]; break;
        case MEGLER_GFX_BLEND_DST_ATOP: p = fa, q = -fc[c], r = fc[c]; break;
        case MEGLER_GFX_BLEND_XOR: p = 1 - fa, q = -fc[c], r = fc[c]; break;
        case MEGLER_GFX_BLEND_PLUS: p = 1, r = fc[c]; break;
        case MEGLER_GFX_BLEND_MODULATE: p = fc[c]; break;
        case MEGLER_GFX_BLEND_SCREEN: p = 1 - fc[c], r = fc[c]; break;
        default: p = 1 - fa, r = fc[c]; break; // SRC_OVER
        }
        if (c < 3) {
            cell[c * 4 + c] = p;
            cell[3 * 4 + c] = q;
        } else {
            cell[3 * 4 + 3] = p + q;
        }
        cell[4 * 4 + c] = r;
    }
    ID2D1Effect* matrix = g.effect(GpuContext::filterMatrix);
    if (!matrix) return out;
    matrix->SetInput(0, colours);
    matrix->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, m);
    matrix->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, matrixAsItStands);
    matrix->SetValue(D2D1_COLORMATRIX_PROP_CLAMP_OUTPUT, TRUE);
    matrix->GetOutput(out.put());
    return out;
}

/// `a` -- the call's colours times its coverage, an image whose (0, 0) is
/// the box's corner -- put onto `target` in `box` by the transfer mode, on
/// the graphics processor. `c` is the coverage alone, in white: null where
/// every pixel of the box is covered whole, and needed only by the modes
/// that take colour away where a pixel is partly covered. As GfxHost.cpp's
/// top says: a bounded composite mode by DrawImage; the rest worked out over
/// a copy of the box, D, and copied into it:
///     the five blends               Blend(D, A)
///     the seven that take colour    D * (1 - C) + mode(A, D), the mode a
///     away                          Composite (SRC_IN, DST_IN, SRC_OUT,
///                                   DST_ATOP), A itself (SRC), an
///                                   ArithmeticComposite S*D (MODULATE) or
///                                   nothing (CLEAR)
/// False when it cannot be done there.
bool gpuPut(Canvas& cv, Surface& target, const Box& box, ID2D1Image* a, ID2D1Image* c, int blend) {
    GpuContext& g = *cv.gc;
    if (blend >= 0 && blend < State::blendModes) ++G().effectsMode[blend];
    const D2D1_POINT_2F at = D2D1::Point2F(float(box.l - target.ox), float(box.t - target.oy));
    const D2D1_RECT_F part = D2D1::RectF(0, 0, float(box.width()), float(box.height()));
    D2D1_COMPOSITE_MODE composite = D2D1_COMPOSITE_MODE_SOURCE_OVER;
    bool bounded = false;
    const bool porterDuff = compositeOf(blend, &composite, &bounded);
    if (porterDuff && bounded) {
        if (!target.begin()) return false;
        target.useBoxClip(box);
        g.dc->DrawImage(a, &at, &part, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, composite);
    } else {
        // What is there now, copied: the effects read the copy and their result replaces the box.
        Surface* d = workSurface(cv, Canvas::workD, box, true);
        if (!d) return false;
        g.finish(State::endBackdrop);
        const D2D1_POINT_2U origin = D2D1::Point2U(0, 0);
        const D2D1_RECT_U from = D2D1::RectU(UINT32(box.l - target.ox), UINT32(box.t - target.oy), UINT32(box.r - target.ox), UINT32(box.b - target.oy));
        const HRESULT hr = d->gpu->CopyFromBitmap(&origin, target.gpu.get(), &from);
        if (FAILED(hr)) {
            gpuFailed("ID2D1Bitmap::CopyFromBitmap", hr, cv.gc->dev);
            return false;
        }
        ID2D1Image* there = d->gpu.get();
        Ref<ID2D1Image> result;
        D2D1_BLEND_MODE blendMode;
        if (blendOf(blend, &blendMode)) {
            ID2D1Effect* e = g.effect(GpuContext::modeBlend);
            if (!e) return false;
            e->SetInput(0, there);
            e->SetInput(1, a);
            e->SetValue(D2D1_BLEND_PROP_MODE, blendMode);
            e->GetOutput(result.put());
        } else {
            Ref<ID2D1Image> moded; // mode(A, D)
            if (porterDuff) {
                ID2D1Effect* e = g.effect(GpuContext::modeComposite);
                if (!e) return false;
                e->SetValue(D2D1_COMPOSITE_PROP_MODE, composite);
                e->SetInput(0, there);
                e->SetInput(1, a);
                e->GetOutput(moded.put());
            } else if (blend == MEGLER_GFX_BLEND_MODULATE) {
                ID2D1Effect* e = g.effect(GpuContext::modeArithmetic);
                if (!e) return false;
                e->SetValue(D2D1_ARITHMETICCOMPOSITE_PROP_COEFFICIENTS, D2D1::Vector4F(1, 0, 0, 0));
                e->SetValue(D2D1_ARITHMETICCOMPOSITE_PROP_CLAMP_OUTPUT, TRUE);
                e->SetInput(0, there);
                e->SetInput(1, a);
                e->GetOutput(moded.put());
            } else if (blend == MEGLER_GFX_BLEND_SRC) {
                moded = Ref<ID2D1Image>();
                a->AddRef();
                moded.attach(a);
            }
            if (!c) {
                // Every pixel covered whole: the mode alone; CLEAR leaves nothing.
                if (!moded) {
                    if (!target.begin()) return false;
                    target.wipe(box, D2D1::ColorF(0, 0, 0, 0));
                    ++G().byEffects;
                    return true;
                }
                result = moded;
            } else {
                ID2D1Effect* held = g.effect(GpuContext::held);
                if (!held) return false;
                held->SetValue(D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_DESTINATION_OUT);
                held->SetInput(0, there);
                held->SetInput(1, c);
                if (!moded) {
                    held->GetOutput(result.put());
                } else {
                    ID2D1Effect* sum = g.effect(GpuContext::sum);
                    if (!sum) return false;
                    sum->SetValue(D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_PLUS);
                    sum->SetInputEffect(0, held);
                    sum->SetInput(1, moded.get());
                    sum->GetOutput(result.put());
                }
            }
        }
        if (!result || !target.begin()) return false;
        target.useBoxClip(box);
        g.dc->DrawImage(result.get(), &at, &part, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_BOUNDED_SOURCE_COPY);
    }
    target.drew(box);
    ++G().byEffects;
    // What the effects were given is handed to the processor before the next call gives them other inputs, and before the
    // work surfaces are drawn into or copied into again.
    g.finish(State::endEffects);
    return true;
}

/// The call's colours over the whole of `box`, at the paint's alpha and
/// through its colour filter, before the shape cuts them: for a shader with
/// a filter, a sweep (whose colours are worked out here, Direct2D having no
/// such brush, and uploaded), and a fill and stroke that overlap.
Ref<ID2D1Image> gpuColours(Canvas& cv, const Box& box, const megler_gfx_paint& paint, Shader* shader) {
    Ref<ID2D1Image> out;
    GpuContext& g = *cv.gc;
    const bool sweep = shader && shader->kind == Shader::sweep;
    Surface* s = workSurface(cv, Canvas::workS, box, sweep);
    if (!s) return out;
    if (!shader) {
        s->rt->Clear(colorOf(paint.color));
    } else if (sweep) {
        Matrix3x2F back = shader->local * cv.matrix;
        if (!back.Invert()) return out;
        std::vector<uint32_t> pixels(size_t(box.width()) * size_t(box.height()));
        const uint32_t alpha = paint.color >> 24;
        for (int y = box.t; y < box.b; y++)
            for (int x = box.l; x < box.r; x++) pixels[size_t(y - box.t) * size_t(box.width()) + size_t(x - box.l)] = faded(sweepAt(*shader, back, x, y), alpha);
        g.finish(State::endSweep);
        const D2D1_RECT_U all = D2D1::RectU(0, 0, UINT32(box.width()), UINT32(box.height()));
        const HRESULT hr = s->gpu->CopyFromMemory(&all, pixels.data(), UINT32(box.width()) * 4);
        ++G().uploads;
        G().uploadPixels += uint64_t(pixels.size());
        if (FAILED(hr)) {
            gpuFailed("ID2D1Bitmap::CopyFromMemory", hr, cv.gc->dev);
            return out;
        }
    } else {
        std::lock_guard<std::mutex> lock(shader->mutex);
        ID2D1Brush* brush = shader->brushFor(true);
        if (!brush) return out;
        brush->SetTransform(shader->local * cv.matrix);
        brush->SetOpacity(float(paint.color >> 24) / 255.0f);
        if (ID2D1BitmapBrush* bitmap = shader->bitmapBrushFor(true))
            bitmap->SetInterpolationMode((paint.flags & MEGLER_GFX_FILTER_BITMAP) ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        s->setMatrix(Matrix3x2F::Identity());
        s->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        s->rt->FillRectangle(D2D1::RectF(float(box.l), float(box.t), float(box.r), float(box.b)), brush);
    }
    Ref<ID2D1Image> colours;
    colours = Ref<ID2D1Image>(s->gpu);
    if (paint.filter_mode >= 0) return filtered(g, colours.get(), paint.filter_mode, paint.filter_color);
    return colours;
}

/// `colours` times the coverage `c`: what the shape cuts out of them.
Ref<ID2D1Image> covered(GpuContext& g, ID2D1Image* colours, ID2D1Image* c) {
    Ref<ID2D1Image> out;
    ID2D1Effect* in = g.effect(GpuContext::coverIn);
    if (!in) return out;
    in->SetValue(D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_DESTINATION_IN);
    in->SetInput(0, colours);
    in->SetInput(1, c);
    in->GetOutput(out.put());
    return out;
}

/// The coverage of the ink in white, under the canvas's clip (`clipped`),
/// over `box`, into the work surface `which`.
Surface* gpuCoverage(Canvas& cv, const Ink& ink, const Box& box, bool clipped, int which) {
    Surface* c = workSurface(cv, which, box);
    if (!c) return nullptr;
    if (clipped) c->useClip(cv.clip());
    c->brush->SetColor(D2D1::ColorF(1, 1, 1, 1));
    drawInk(*c, ink, cv.matrix, c->brush.get(), false, 255);
    return c;
}

/// One drawing call's ink put on by what Direct2D does not lay on by itself
/// -- another transfer mode, a shader with a colour filter, a sweep, a fill
/// and stroke that overlap -- on the graphics processor. False when it
/// cannot be done there; the caller puts it on through memory then.
bool gpuPaintInk(Canvas& cv, Surface& target, const Ink& ink, const megler_gfx_paint& paint, Shader* shader) {
    Box box = inkCover(ink, cv.matrix);
    box.intersect(cv.clip().box);
    box.intersect(target.bounds());
    if (box.empty()) return true;
    const bool keeps = keepsUncovered(paint.blend);
    const bool apart = (shader && (shader->kind == Shader::sweep || paint.filter_mode >= 0)) || paint.style == MEGLER_GFX_FILL_AND_STROKE;
    ++G().effectsBy[paint.blend != MEGLER_GFX_BLEND_SRC_OVER ? State::whyInkMode
                    : shader && shader->kind == Shader::sweep ? State::whyInkSweep
                    : shader && paint.filter_mode >= 0 ? State::whyInkShaderFilter
                    : paint.style == MEGLER_GFX_FILL_AND_STROKE ? State::whyInkFillStroke : State::whyOther];
    Surface* c = nullptr;
    if (!keeps || apart) {
        c = gpuCoverage(cv, ink, box, true, Canvas::workC);
        if (!c) return false;
    }
    Ref<ID2D1Image> a;
    if (!apart) {
        // The shape in its colours, under the clip: colour times coverage, as Direct2D draws it onto nothing.
        Surface* s = workSurface(cv, Canvas::workA, box);
        if (!s) return false;
        s->useClip(cv.clip());
        if (shader) {
            std::lock_guard<std::mutex> lock(shader->mutex);
            ID2D1Brush* brush = shader->brushFor(true);
            if (!brush) return false;
            Matrix3x2F brushMatrix = shader->local;
            if (ink.kind == Ink::glyphs) {
                Matrix3x2F back = ink.textMatrix;
                if (back.Invert()) brushMatrix = shader->local * back;
            }
            brush->SetTransform(brushMatrix);
            brush->SetOpacity(float(paint.color >> 24) / 255.0f);
            if (ID2D1BitmapBrush* bitmap = shader->bitmapBrushFor(true))
                bitmap->SetInterpolationMode((paint.flags & MEGLER_GFX_FILTER_BITMAP) ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR
                                                                                    : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            drawInk(*s, ink, cv.matrix, brush, false, 255);
        } else {
            s->brush->SetColor(colorOf(paint.color));
            drawInk(*s, ink, cv.matrix, s->brush.get(), true, paint.color >> 24);
        }
        a = Ref<ID2D1Image>(s->gpu);
    } else {
        // The colours over the whole box, and the shape (both its fill and its stroke, once) cutting them.
        Ref<ID2D1Image> colours = gpuColours(cv, box, paint, shader);
        if (!colours) return false;
        a = covered(*cv.gc, colours.get(), c->gpu.get());
        if (!a) return false;
    }
    return gpuPut(cv, target, box, a.get(), keeps ? nullptr : c->gpu.get(), paint.blend);
}

/// A drawColor that is not a Clear or a rectangle over the picture: the
/// colour over the box, cut by the clip.
bool gpuDrawColor(Canvas& cv, Surface& target, const Box& box, uint32_t colour, int blend) {
    const Clip& clip = cv.clip();
    Surface* c = nullptr;
    if (!keepsUncovered(blend) && clip.g) {
        c = workSurface(cv, Canvas::workC, box);
        if (!c) return false;
        c->useClip(clip);
        c->setMatrix(Matrix3x2F::Identity());
        c->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        c->brush->SetColor(D2D1::ColorF(1, 1, 1, 1));
        c->rt->FillRectangle(D2D1::RectF(float(box.l), float(box.t), float(box.r), float(box.b)), c->brush.get());
    }
    Surface* s = workSurface(cv, Canvas::workA, box);
    if (!s) return false;
    s->useClip(clip);
    s->setMatrix(Matrix3x2F::Identity());
    s->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    s->brush->SetColor(colorOf(colour));
    s->rt->FillRectangle(D2D1::RectF(float(box.l), float(box.t), float(box.r), float(box.b)), s->brush.get());
    ++G().effectsBy[State::whyColour];
    return gpuPut(cv, target, box, s->gpu.get(), c ? c->gpu.get() : nullptr, blend);
}

/// A layer put onto `outer` at its restore by a mode other than SRC_OVER:
/// the layer's box at its alpha (the ColorMatrix effect), cut by the clip at
/// the save where that is more than its box.
bool gpuRestore(Canvas& cv, Surface& outer, Surface& layer, const Box& box, int alpha, int blend) {
    GpuContext& g = *cv.gc;
    ++G().effectsBy[State::whyRestore];
    Surface* s = workSurface(cv, Canvas::workS, box, true);
    if (!s) return false;
    g.finish(State::endLayerMode);
    const D2D1_POINT_2U origin = D2D1::Point2U(0, 0);
    const D2D1_RECT_U from = D2D1::RectU(UINT32(box.l - layer.ox), UINT32(box.t - layer.oy), UINT32(box.r - layer.ox), UINT32(box.b - layer.oy));
    const HRESULT hr = s->gpu->CopyFromBitmap(&origin, layer.gpu.get(), &from);
    if (FAILED(hr)) {
        gpuFailed("ID2D1Bitmap::CopyFromBitmap", hr, cv.gc->dev);
        return false;
    }
    Ref<ID2D1Image> a(s->gpu);
    if (alpha < 255) {
        ID2D1Effect* e = g.effect(GpuContext::opacity);
        if (!e) return false;
        const float k = float(alpha) / 255.0f;
        e->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, D2D1::Matrix5x4F(k, 0, 0, 0, 0, k, 0, 0, 0, 0, k, 0, 0, 0, 0, k, 0, 0, 0, 0));
        e->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, matrixAsItStands);
        e->SetInput(0, a.get());
        a.reset();
        e->GetOutput(a.put());
    }
    const Clip& clip = cv.clip();
    Surface* c = nullptr;
    if (clip.g) {
        c = workSurface(cv, Canvas::workC, box);
        if (!c) return false;
        c->useClip(clip);
        c->setMatrix(Matrix3x2F::Identity());
        c->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        c->brush->SetColor(D2D1::ColorF(1, 1, 1, 1));
        c->rt->FillRectangle(D2D1::RectF(float(box.l), float(box.t), float(box.r), float(box.b)), c->brush.get());
        a = covered(g, a.get(), c->gpu.get());
        if (!a) return false;
    }
    return gpuPut(cv, outer, box, a.get(), keepsUncovered(blend) || !c ? nullptr : c->gpu.get(), blend);
}

/// A blurred layer (save_layer_blur) put onto the picture on the graphics processor: the layer's part within `box` copied
/// out, cut to that part (Crop: the work surface may be larger, with older pictures in the rest), blurred (GaussianBlur, what
/// lies beyond it transparent -- the soft border -- or its edge carried on -- the hard one), at the layer's alpha, cut by the
/// clip, laid over the picture.
bool gpuBlurRestore(Canvas& cv, Surface& outer, Surface& layer, const Box& box, int alpha, float sigma, bool clamp) {
    GpuContext& g = *cv.gc;
    ++G().effectsBy[State::whyBlurRestore];
    Surface* s = workSurface(cv, Canvas::workS, box, true);
    if (!s) return false;
    g.finish(State::endLayerBlur);
    const D2D1_POINT_2U origin = D2D1::Point2U(0, 0);
    const D2D1_RECT_U from = D2D1::RectU(UINT32(box.l - layer.ox), UINT32(box.t - layer.oy), UINT32(box.r - layer.ox), UINT32(box.b - layer.oy));
    const HRESULT hr = s->gpu->CopyFromBitmap(&origin, layer.gpu.get(), &from);
    if (FAILED(hr)) {
        gpuFailed("ID2D1Bitmap::CopyFromBitmap", hr, cv.gc->dev);
        return false;
    }
    ID2D1Effect* crop = g.effect(GpuContext::layerCrop);
    ID2D1Effect* blur = g.effect(GpuContext::layerBlur);
    if (!crop || !blur) return false;
    crop->SetInput(0, s->gpu.get());
    crop->SetValue(D2D1_CROP_PROP_RECT, D2D1::Vector4F(0, 0, float(box.width()), float(box.height())));
    blur->SetInputEffect(0, crop);
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma);
    // (A wide blur on the phone's processor: Direct2D's faster way, which works on a smaller copy, is as smooth at that width.)
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, sigma > 12 ? D2D1_GAUSSIANBLUR_OPTIMIZATION_SPEED : D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, clamp ? D2D1_BORDER_MODE_HARD : D2D1_BORDER_MODE_SOFT);
    Ref<ID2D1Image> a;
    blur->GetOutput(a.put());
    if (!a) return false;
    if (alpha < 255) {
        ID2D1Effect* e = g.effect(GpuContext::opacity);
        if (!e) return false;
        const float k = float(alpha) / 255.0f;
        e->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, D2D1::Matrix5x4F(k, 0, 0, 0, 0, k, 0, 0, 0, 0, k, 0, 0, 0, 0, k, 0, 0, 0, 0));
        e->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, matrixAsItStands);
        e->SetInput(0, a.get());
        a.reset();
        e->GetOutput(a.put());
    }
    const Clip& clip = cv.clip();
    Surface* c = nullptr;
    if (clip.g) {
        c = workSurface(cv, Canvas::workC, box);
        if (!c) return false;
        c->useClip(clip);
        c->setMatrix(Matrix3x2F::Identity());
        c->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        c->brush->SetColor(D2D1::ColorF(1, 1, 1, 1));
        c->rt->FillRectangle(D2D1::RectF(float(box.l), float(box.t), float(box.r), float(box.b)), c->brush.get());
        a = covered(g, a.get(), c->gpu.get());
        if (!a) return false;
    }
    ++G().layerBlurs;
    return gpuPut(cv, outer, box, a.get(), nullptr, MEGLER_GFX_BLEND_SRC_OVER);
}

/// The paint's shadow under what a call draws, on the graphics processor:
/// the ink's coverage blurred (the GaussianBlur effect, a standard deviation
/// of 0.57735 * radius + 0.5 grown with the matrix's scale, as in memory),
/// moved by the offset, cut by the clip, in the shadow's colour, put on by
/// the paint's transfer mode.
/// A run's faces, sizes, glyphs and their places, as bytes after `key` (shadowKey; defined with the runs, below).
void putShapedKey(const Shaped& shaped, std::vector<uint8_t>* key);

/// What a shadow is made of, as bytes, to keep it by (gpuShadowKept): the ink -- a run's faces, sizes, glyphs and their
/// places, a path's numbers, or a rectangle's, a rounded one's or an oval's size -- its style and stroke, the matrix that
/// lays it on the canvas but for that matrix's move in whole pixels (put in ix, iy; an eighth of a pixel of it is in the
/// key), the blur, the offset and the colour. False for an ink not kept so (a dashed stroke, a shape of other making).
bool shadowKey(const Ink& ink, const Matrix3x2F& m, uint32_t colour, float sigma, int dx, int dy, std::vector<uint8_t>* key, int* ix, int* iy) {
    Matrix3x2F at;
    auto put = [key](const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        key->insert(key->end(), b, b + n);
    };
    key->clear();
    const int kind = int(ink.kind);
    const uint8_t smooth = ink.smooth ? 1 : 0;
    put(&kind, sizeof(kind));
    put(&ink.style, sizeof(ink.style));
    put(&ink.strokeWidth, sizeof(ink.strokeWidth));
    put(&smooth, 1);
    if (ink.style != MEGLER_GFX_FILL && ink.stroke) {
        // How it is stroked; dashes are not kept by.
        if (ink.stroke->GetDashStyle() != D2D1_DASH_STYLE_SOLID) return false;
        const int how[3] = {int(ink.stroke->GetLineJoin()), int(ink.stroke->GetStartCap()), int(ink.stroke->GetEndCap())};
        const float miter = ink.stroke->GetMiterLimit();
        put(how, sizeof(how));
        put(&miter, sizeof(miter));
    }
    if (ink.kind == Ink::glyphs) {
        if (!ink.text) return false;
        at = ink.textMatrix * m;
        putShapedKey(*ink.text, key);
    } else if (ink.kind == Ink::geometry && !ink.path && ink.text) {
        // A run's outlines, stroked or made bold (drawText), by the run and the text's own matrix, before which the
        // stroke's width is: TikTok Lite's names over its videos are bold, with a shadow, three a frame.
        const uint8_t outlines = 1;
        const float own[4] = {ink.textMatrix._11, ink.textMatrix._12, ink.textMatrix._21, ink.textMatrix._22};
        put(&outlines, 1);
        put(own, sizeof(own));
        at = ink.textMatrix * m;
        putShapedKey(*ink.text, key);
    } else if (ink.kind == Ink::geometry) {
        // A path, by its numbers (made again at each call, its geometry is no key): an icon's, drawn where the matrix says.
        if (!ink.path || ink.pathCount <= 0 || ink.pathCount > 65536) return false;
        const uint8_t outlines = 0;
        put(&outlines, 1);
        at = m;
        put(&ink.pathFill, sizeof(ink.pathFill));
        put(&ink.pathCount, sizeof(ink.pathCount));
        put(ink.path, size_t(ink.pathCount) * sizeof(float));
    } else if (ink.kind == Ink::rectangle || ink.kind == Ink::rounded || ink.kind == Ink::oval) {
        // The shape from its own corner, which the matrix's move takes along.
        const float size[4] = {ink.box.right - ink.box.left, ink.box.bottom - ink.box.top, ink.rx, ink.ry};
        put(size, sizeof(size));
        at = Matrix3x2F::Translation(ink.box.left, ink.box.top) * m;
    } else {
        return false;
    }
    const float linear[4] = {at._11, at._12, at._21, at._22};
    const float fx = std::floor(at._31), fy = std::floor(at._32);
    if (!(std::fabs(fx) < 1e7f && std::fabs(fy) < 1e7f)) return false;
    const int16_t eighths[2] = {int16_t(std::lround((at._31 - fx) * 8)), int16_t(std::lround((at._32 - fy) * 8))};
    put(linear, sizeof(linear));
    put(eighths, sizeof(eighths));
    put(&colour, sizeof(colour));
    put(&sigma, sizeof(sigma));
    put(&dx, sizeof(dx));
    put(&dy, sizeof(dy));
    *ix = int(fx);
    *iy = int(fy);
    return true;
}

/// Shadows kept on the graphics processor: at most this many bytes, the least recently laid going first.
constexpr uint64_t shadowBudget = (phone81 ? 4ull : 16ull) << 20;

uint64_t keyHash(const std::vector<uint8_t>& key) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint8_t b : key) h = (h ^ b) * 0x100000001b3ull;
    return h;
}

/*
 * A shadow laid from those kept, or made once and kept, for an ink drawn in the plain mode: TikTok Lite's feed draws the
 * same few lines of white text with a shadow over its playing video at every frame, and each shadow was a blur through
 * the effects and a drawing ended for them (3.6 ms each, four a frame, a third of the frame). Made, the ink's whole shadow,
 * unclipped, goes into a bitmap of its own, blurred and in its colour as gpuShadow makes it; laid, that bitmap goes where
 * the ink is now, its place moved by whole pixels, under the canvas's clip: nothing through the effects. False when the
 * ink is not kept so, or its shadow is over a million pixels: gpuShadow lays it then.
 */
bool gpuShadowKept(Canvas& cv, Surface& target, const Ink& ink, uint32_t colour, float sigma, int reach, int dx, int dy) {
    State& s = G();
    std::vector<uint8_t> key;
    int ix = 0, iy = 0, ox = 0, oy = 0, w = 0, h = 0;
    Ref<ID2D1Bitmap1> bm;
    if (phone81 && s.trimmed) return false;
    if (!cv.gc || !gpuCurrent(cv.gc->dev) || !shadowKey(ink, cv.matrix, colour, sigma, dx, dy, &key, &ix, &iy)) return false;
    const GpuDevice* const dev = cv.gc->dev;
    const uint64_t hash = keyHash(key);
    {
        std::lock_guard<std::mutex> lock(s.shadowMutex);
        auto found = s.shadows.find(hash);
        if (found != s.shadows.end() && found->second.key == key && found->second.dev == dev) {
            found->second.used = ++s.shadowClock;
            bm = found->second.bitmap;
            ox = found->second.ox;
            oy = found->second.oy;
            w = found->second.w;
            h = found->second.h;
        }
    }
    if (bm) {
        ++s.shadowsReused;
    } else {
        Box full = inkCover(ink, cv.matrix);
        full.inflate(reach);
        full.move(dx, dy);
        if (full.empty() || int64_t(full.width()) * int64_t(full.height()) > (int64_t(1) << 20)) return false;
        Box from = full;
        from.move(-dx, -dy);
        from.inflate(reach);
        GpuContext& g = *cv.gc;
        Surface* ink0 = gpuCoverage(cv, ink, from, false, Canvas::workS);
        if (!ink0) return false;
        ID2D1Effect* blur = g.effect(GpuContext::shadowBlur);
        ID2D1Effect* e = g.effect(GpuContext::opacity);
        if (!blur || !e) return false;
        blur->SetInput(0, ink0->gpu.get());
        blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma);
        blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY);
        blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_SOFT);
        // Each output channel the colour's times the blurred coverage's alpha, as gpuShadow has it.
        const D2D1_VECTOR_4F v = vectorOf(premultiplied(colour));
        e->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, D2D1::Matrix5x4F(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, v.x, v.y, v.z, v.w, 0, 0, 0, 0));
        e->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, matrixAsItStands);
        e->SetInputEffect(0, blur);
        Ref<ID2D1Image> coloured;
        e->GetOutput(coloured.put());
        Surface* k = workSurface(cv, Canvas::workK, full);
        if (!k || !coloured) return false;
        k->rt->SetTransform(Matrix3x2F::Identity());
        const D2D1_POINT_2F at = D2D1::Point2F(float(from.l + dx - full.l), float(from.t + dy - full.t));
        const D2D1_RECT_F part = D2D1::RectF(0, 0, float(from.width()), float(from.height()));
        g.dc->DrawImage(coloured.get(), &at, &part, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_SOURCE_OVER);
        // (Ended, so that the copy below reads what was drawn.)
        g.finish(State::endEffects);
        w = full.width();
        h = full.height();
        bm = gpuBitmap(dev, w, h, D2D1_BITMAP_OPTIONS_NONE);
        if (!bm) return false;
        const D2D1_POINT_2U origin = D2D1::Point2U(0, 0);
        const D2D1_RECT_U src = D2D1::RectU(0, 0, UINT32(w), UINT32(h));
        if (FAILED(bm->CopyFromBitmap(&origin, k->gpu.get(), &src))) return false;
        ox = full.l - ix;
        oy = full.t - iy;
        const uint64_t bytes = uint64_t(w) * uint64_t(h) * 4;
        std::lock_guard<std::mutex> lock(s.shadowMutex);
        // (Kept while its device is the one drawn with: what a loss let go of is not filled again with the lost device's.)
        if (!gpuCurrent(dev) || (phone81 && s.trimmed)) return false;
        auto old = s.shadows.find(hash);
        if (old != s.shadows.end()) {
            s.shadowBytes -= uint64_t(old->second.w) * uint64_t(old->second.h) * 4;
            s.shadows.erase(old);
        }
        while (s.shadowBytes + bytes > shadowBudget && !s.shadows.empty()) {
            auto oldest = s.shadows.begin();
            for (auto it = s.shadows.begin(); it != s.shadows.end(); ++it)
                if (it->second.used < oldest->second.used) oldest = it;
            s.shadowBytes -= uint64_t(oldest->second.w) * uint64_t(oldest->second.h) * 4;
            s.shadows.erase(oldest);
        }
        State::KeptShadow& kept = s.shadows[hash];
        kept.key = std::move(key);
        kept.bitmap = bm;
        kept.ox = ox;
        kept.oy = oy;
        kept.w = w;
        kept.h = h;
        kept.used = ++s.shadowClock;
        kept.dev = dev;
        s.shadowBytes += bytes;
        ++s.shadowsMade;
    }
    // Laid as it is where the ink is now, under the canvas's clip.
    Box onto;
    onto.l = ix + ox;
    onto.t = iy + oy;
    onto.r = onto.l + w;
    onto.b = onto.t + h;
    Box drawn = onto;
    drawn.intersect(cv.clip().box);
    drawn.intersect(target.bounds());
    if (drawn.empty()) return true;
    if (!target.begin()) return false;
    target.useBoxClip(drawn);
    target.setMatrix(Matrix3x2F::Identity());
    const Clip& clip = cv.clip();
    if (clip.g) {
        // Under a clip that is a shape (a view's rounded corners): that shape filled with the shadow, under the shadow's box,
        // not a layer pushed over the canvas for it.
        Ref<ID2D1BitmapBrush> brush;
        if (FAILED(target.rt->CreateBitmapBrush(bm.get(),
                                                D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
                                                                            D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR),
                                                D2D1::BrushProperties(1.0f, Matrix3x2F::Translation(float(onto.l), float(onto.t))),
                                                brush.put())))
            return false;
        target.rt->SetAntialiasMode(clip.smooth ? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE : D2D1_ANTIALIAS_MODE_ALIASED);
        target.rt->FillGeometry(clip.g.get(), brush.get());
    } else {
        const D2D1_RECT_F dst = D2D1::RectF(float(onto.l), float(onto.t), float(onto.r), float(onto.b));
        target.rt->DrawBitmap(bm.get(), &dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr);
    }
    target.drew(drawn);
    ++s.direct;
    return true;
}

bool gpuShadow(Canvas& cv, Surface& target, const Ink& ink, const megler_gfx_paint& paint) {
    uint32_t colour = paint.shadow_color;
    if ((colour >> 24) == 255) colour = (colour & 0x00FFFFFFu) | (paint.color & 0xFF000000u);
    if ((colour >> 24) == 0) return true;
    const Matrix3x2F& m = cv.matrix;
    const float sigma = std::min((0.57735f * paint.shadow_radius + 0.5f) * meanScale(m), maxShadowSigma);
    const int reach = std::max(1, int(std::ceil(sigma * 3)));
    const float movedX = paint.shadow_dx * m._11 + paint.shadow_dy * m._21, movedY = paint.shadow_dx * m._12 + paint.shadow_dy * m._22;
    if (!(std::fabs(movedX) < 32768.0f && std::fabs(movedY) < 32768.0f)) return true;
    const int dx = int(std::lround(movedX)), dy = int(std::lround(movedY));
    Box lands = inkCover(ink, cv.matrix);
    lands.inflate(reach);
    lands.move(dx, dy);
    lands.intersect(cv.clip().box);
    lands.intersect(target.bounds());
    if (lands.empty()) return true;
    if (paint.blend == MEGLER_GFX_BLEND_SRC_OVER && gpuShadowKept(cv, target, ink, colour, sigma, reach, dx, dy)) return true;
    {
        Box full = inkCover(ink, cv.matrix);
        full.inflate(reach);
        ++G().effectsBy[paint.blend != MEGLER_GFX_BLEND_SRC_OVER ? State::whyShadowMode
                        : int64_t(full.width()) * int64_t(full.height()) > (int64_t(1) << 20) ? State::whyShadowLarge
                        : ink.kind == Ink::geometry ? (ink.path ? State::whyShadowPath : State::whyShadowText)
                        : State::whyShadowShape];
    }
    Box from = lands;
    from.move(-dx, -dy);
    from.inflate(reach);
    GpuContext& g = *cv.gc;
    // The ink's coverage where it can throw a shadow into the box, unclipped; blurred.
    Surface* ink0 = gpuCoverage(cv, ink, from, false, Canvas::workS);
    if (!ink0) return false;
    ID2D1Effect* blur = g.effect(GpuContext::shadowBlur);
    if (!blur) return false;
    blur->SetInput(0, ink0->gpu.get());
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma);
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY);
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_SOFT);
    Ref<ID2D1Image> blurred;
    blur->GetOutput(blurred.put());
    // Moved to where the shadow falls and cut by the clip: the shadow's coverage.
    Surface* c = workSurface(cv, Canvas::workC, lands);
    if (!c) return false;
    c->useClip(cv.clip());
    c->rt->SetTransform(Matrix3x2F::Identity());
    const D2D1_POINT_2F at = D2D1::Point2F(float(from.l + dx - lands.l), float(from.t + dy - lands.t));
    const D2D1_RECT_F part = D2D1::RectF(0, 0, float(from.width()), float(from.height()));
    g.dc->DrawImage(blurred.get(), &at, &part, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_SOURCE_OVER);
    // The shadow's colour times that coverage: each output channel is the colour's times the coverage's alpha.
    const D2D1_VECTOR_4F v = vectorOf(premultiplied(colour));
    ID2D1Effect* e = g.effect(GpuContext::opacity);
    if (!e) return false;
    e->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, D2D1::Matrix5x4F(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, v.x, v.y, v.z, v.w, 0, 0, 0, 0));
    e->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, matrixAsItStands);
    e->SetInput(0, c->gpu.get());
    Ref<ID2D1Image> a;
    e->GetOutput(a.put());
    return gpuPut(cv, target, lands, a.get(), keepsUncovered(paint.blend) ? nullptr : c->gpu.get(), paint.blend);
}

/*
 * A rectangle (`onto`, in the coordinates `m` takes to the canvas's pixels) filled with one brush, under a clip that is one
 * rounded rectangle (Clip::round) whose corners it reaches: the rounded rectangle filled with the brush, with the box of the
 * clip and of the rectangle as the clip. That is what the rectangle shows under the clip, and no layer is pushed for it
 * (Clip). False, nothing done, where it is not so: no such clip, a matrix that turns, a rectangle whose sides are not on whole
 * pixels (its own edge would be smoothed there, which the box does not do).
 */
bool fillThroughRound(Surface& s, const Clip& clip, const Matrix3x2F& m, const D2D1_RECT_F& onto, ID2D1Brush* brush) {
    if (!clip.round || !scalesOnly(m) || !brush) return false;
    // (A layer already pushed for this clip, by a drawing before under it: the rectangle drawn under it as it is.)
    if (s.clipApplied && s.pushedSerial == clip.serial && s.pushedLayer) return false;
    const D2D1_POINT_2F a = m.TransformPoint(D2D1::Point2F(onto.left, onto.top)), b = m.TransformPoint(D2D1::Point2F(onto.right, onto.bottom));
    const float l = std::min(a.x, b.x), t = std::min(a.y, b.y), r = std::max(a.x, b.x), bottom = std::max(a.y, b.y);
    auto whole = [](float v) { return std::fabs(v - std::round(v)) < 0.01f; };
    if (!whole(l) || !whole(t) || !whole(r) || !whole(bottom)) return false;
    Matrix3x2F back = m;
    if (!back.Invert()) return false;
    Box area;
    area.l = int(std::lround(l));
    area.t = int(std::lround(t));
    area.r = int(std::lround(r));
    area.b = int(std::lround(bottom));
    area.intersect(clip.box);
    area.intersect(s.bounds());
    ++G().roundUses[1];
    if (area.empty()) return true;                               /* (nothing of it is within the clip's box) */
    // The rounded rectangle in the drawing's coordinates, which the matrix only scales and moves.
    const D2D1_POINT_2F p = back.TransformPoint(D2D1::Point2F(clip.rr.rect.left, clip.rr.rect.top));
    const D2D1_POINT_2F q = back.TransformPoint(D2D1::Point2F(clip.rr.rect.right, clip.rr.rect.bottom));
    D2D1_ROUNDED_RECT local;
    local.rect = D2D1::RectF(std::min(p.x, q.x), std::min(p.y, q.y), std::max(p.x, q.x), std::max(p.y, q.y));
    local.radiusX = clip.rr.radiusX / std::fabs(m._11);
    local.radiusY = clip.rr.radiusY / std::fabs(m._22);
    s.useBoxClip(area);
    s.setMatrix(m);
    s.rt->SetAntialiasMode(clip.smooth ? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE : D2D1_ANTIALIAS_MODE_ALIASED);
    s.rt->FillRoundedRectangle(local, brush);
    return true;
}

/// Whether a filled rounded rectangle (`ink`, under `m`) lies within the clip's rounded rectangle: the same box, its corners
/// as round or rounder. It then needs no clip but the box.
bool roundWithin(const Ink& ink, const Matrix3x2F& m, const Clip& clip) {
    if (!clip.round || ink.kind != Ink::rounded || ink.style != MEGLER_GFX_FILL || !scalesOnly(m)) return false;
    const D2D1_POINT_2F a = m.TransformPoint(D2D1::Point2F(ink.box.left, ink.box.top)), b = m.TransformPoint(D2D1::Point2F(ink.box.right, ink.box.bottom));
    const D2D1_RECT_F& c = clip.rr.rect;
    if (std::fabs(std::min(a.x, b.x) - c.left) > 0.5f || std::fabs(std::min(a.y, b.y) - c.top) > 0.5f || std::fabs(std::max(a.x, b.x) - c.right) > 0.5f ||
        std::fabs(std::max(a.y, b.y) - c.bottom) > 0.5f)
        return false;
    return ink.rx * std::fabs(m._11) >= clip.rr.radiusX - 0.5f && ink.ry * std::fabs(m._22) >= clip.rr.radiusY - 0.5f;
}

/// Whether Direct2D can put this onto the picture itself: laid over what is
/// there, in a colour or through a brush, each pixel of the shape once.
bool drawsDirect(const megler_gfx_paint& paint, const Shader* shader, int style) {
    if (paint.blend != MEGLER_GFX_BLEND_SRC_OVER) return false;
    if (shader && (shader->kind == Shader::sweep || paint.filter_mode >= 0)) return false;
    // Filled and stroked, the two overlap: only what is opaque may be drawn twice.
    if (style == MEGLER_GFX_FILL_AND_STROKE && !(shader ? shader->opaque && (paint.color >> 24) == 255 : (paint.color >> 24) == 255)) return false;
    return true;
}

/// One drawing call's ink onto the canvas, by the paint.
void paintInk(Canvas& cv, const Ink& ink, const megler_gfx_paint& paint, Shader* shader) {
    Surface* target = cv.target();
    if (!target || cv.clip().box.empty()) return;
    if (paint.shadow_radius > 0 && (paint.shadow_color >> 24) != 0) drawShadow(cv, *target, ink, paint);
    const bool filterBitmap = (paint.flags & MEGLER_GFX_FILTER_BITMAP) != 0;
    if (drawsDirect(paint, shader, ink.style)) {
        if (!target->begin()) return;
        const Clip& clip = cv.clip();
        const Box lands = inkCover(ink, cv.matrix);
        // Under a rounded rectangle's clip: a rectangle of a colour that reaches its corners filled through it, a rounded
        // rectangle that is the clip's own, or anything off its corners, with the box alone -- no layer (Clip::round).
        if (clip.round && !shader && ink.kind == Ink::rectangle && ink.style == MEGLER_GFX_FILL && !clip.offCorners(lands)) {
            target->brush->SetColor(colorOf(paint.color));
            if (fillThroughRound(*target, clip, cv.matrix, ink.box, target->brush.get())) {
                if (target->gc) {
                    Box drawn = lands;
                    drawn.intersect(clip.box);
                    target->drew(drawn);
                }
                ++G().direct;
                return;
            }
        }
        target->useClip(clip, &lands, roundWithin(ink, cv.matrix, clip));
        if (shader) {
            std::lock_guard<std::mutex> lock(shader->mutex);
            ID2D1Brush* brush = shader->brushFor(target->gc != nullptr);
            if (!brush) return;
            // The brush's coordinates are the drawing's; glyphs are drawn in the run's own, so those are undone for it.
            Matrix3x2F brushMatrix = shader->local;
            if (ink.kind == Ink::glyphs) {
                Matrix3x2F back = ink.textMatrix;
                if (back.Invert()) brushMatrix = shader->local * back;
            }
            brush->SetTransform(brushMatrix);
            brush->SetOpacity(float(paint.color >> 24) / 255.0f);
            if (ID2D1BitmapBrush* bitmap = shader->bitmapBrushFor(target->gc != nullptr))
                bitmap->SetInterpolationMode(filterBitmap ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            drawInk(*target, ink, cv.matrix, brush, false, 255);
        } else {
            target->brush->SetColor(colorOf(paint.color));
            drawInk(*target, ink, cv.matrix, target->brush.get(), true, paint.color >> 24);
        }
        if (target->gc) {
            Box drawn = inkCover(ink, cv.matrix);
            drawn.intersect(cv.clip().box);
            target->drew(drawn);
        }
        ++G().direct;
        return;
    }
    // On the graphics processor, by Direct2D's effects.
    if (target->gc && gpuPaintInk(cv, *target, ink, paint, shader)) return;
    // Drawn in white in memory of the canvas's own, to learn the pixels; the colours come from the paint, or the shader over those pixels.
    Box box = inkCover(ink, cv.matrix);
    box.intersect(cv.clip().box);
    box.intersect(target->bounds());
    if (box.empty()) return;
    target->end();
    const Surface* cover = inkCoverage(cv, ink, box, true);
    if (!cover) return;
    Source src;
    src.alpha = paint.color >> 24;
    src.filterMode = paint.filter_mode;
    src.filter = premultiplied(paint.filter_color);
    if (!shader) {
        src.solid = premultiplied(paint.color | 0xFF000000u);
    } else if (shader->kind == Shader::sweep) {
        Matrix3x2F back = shader->local * cv.matrix;
        if (!back.Invert()) return;
        src.sweep = shader;
        src.toShader = back;
    } else {
        src.pixels = shaderPicture(cv, *shader, box, filterBitmap);
        if (!src.pixels) return;
    }
    compose(*target, box, src, cover, paint.blend);
    ++G().composed;
}

/// The stroke's style for a paint, when it strokes.
void inkStroke(Ink& ink, const megler_gfx_paint& paint) {
    ink.style = paint.style;
    ink.smooth = (paint.flags & MEGLER_GFX_ANTI_ALIAS) != 0;
    ink.strokeWidth = paint.stroke_width > 0 ? paint.stroke_width : 0;
    if (paint.style != MEGLER_GFX_FILL) {
        ink.stroke = strokeStyle(paint.cap, paint.join, paint.miter_limit, !(paint.stroke_width > 0));
        // A miter reaches the limit times half the width from the corner, a square cap half the width times the root of two.
        const float furthest = paint.join == MEGLER_GFX_JOIN_MITER ? std::max(1.5f, paint.miter_limit) : 1.5f;
        ink.reach = ink.strokeWidth * 0.5f * furthest + 1.0f;
    }
}

/// What an entry point does, kept from ending the app: this file's own code
/// can run out of memory, and a C caller cannot be thrown through.
// MARK: The calls profiled (the flag gfx-profile)

/*
 * With the flag gfx-profile (a file of that name in the app's LocalState\flags, GfxHost::setProfiling) every call through
 * guarded is timed, and the context it drew with is flushed after it and that is timed too. Otherwise Direct2D does a frame's
 * work in its EndDraw, all of it at once (Spotify's window on the Lumia 650 spent 33 ms of the 58 a frame took there, 659),
 * and no call can be told from another. Flushed call by call the drawing is slower, and each call's share of it shows.
 * Every five seconds the log says the calls by the time they took, those on the thread that shows the window apart from the
 * others', with how many path numbers, characters and bitmap pixels they drew.
 */
struct ProfiledCall {
    const char* name = nullptr;
    bool shows = false; // on the thread that shows the window's pictures
    std::atomic<uint64_t> calls{0}, ticks{0}, flushTicks{0}, amount{0};
    uint64_t lastCalls = 0, lastTicks = 0, lastFlushTicks = 0, lastAmount = 0; // the log's (statsMutex)
};
constexpr int profiledMost = 96;
ProfiledCall gProfiled[profiledMost];
std::atomic<int> gProfiledCount{0};
std::mutex gProfiledMutex;

ProfiledCall* profiledCall(const char* name, bool shows) {
    const int n = gProfiledCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++)
        if (gProfiled[i].name == name && gProfiled[i].shows == shows) return &gProfiled[i];
    std::lock_guard<std::mutex> lock(gProfiledMutex);
    const int m = gProfiledCount.load(std::memory_order_relaxed);
    for (int i = n; i < m; i++)
        if (gProfiled[i].name == name && gProfiled[i].shows == shows) return &gProfiled[i];
    if (m >= profiledMost) return nullptr;
    gProfiled[m].name = name;
    gProfiled[m].shows = shows;
    gProfiledCount.store(m + 1, std::memory_order_release);
    return &gProfiled[m];
}

/// After a call, with the flag: its time, and its drawing flushed and timed.
void profiled(const char* what, uint64_t from) {
    const uint64_t worked = ticksNow() - from;
    uint64_t flushed = 0;
    GpuContext* gc = tlProfileContext;
    tlProfileContext = nullptr;
    if (gc && gc->inDraw && gpuCurrent(gc->dev)) {
        const uint64_t flushing = ticksNow();
        gc->dc->Flush();
        flushed = ticksNow() - flushing;
    }
    ProfiledCall* p = profiledCall(what, GetCurrentThreadId() == G().presentThread.load(std::memory_order_relaxed));
    const uint64_t amount = tlProfileAmount;
    tlProfileAmount = 0;
    if (!p) return;
    p->calls++;
    p->ticks += worked;
    p->flushTicks += flushed;
    p->amount += amount;
}

template <class Work> void guarded(const char* what, Work&& work) {
    const bool profiling = G().profiling.load(std::memory_order_relaxed);
    uint64_t from = 0;
    if (profiling) {
        tlProfileContext = nullptr;
        tlProfileAmount = 0;
        from = ticksNow();
    }
    GFX_TRY {
        work();
    } GFX_CATCH(const std::bad_alloc&) {
        note("memory", "out of memory in %s: the call draws or answers nothing (said once)", what);
    } GFX_CATCH(...) {
        note("exception", "an exception in %s: the call draws or answers nothing (said once)", what);
    }
    if (profiling) profiled(what, from);
}

/// A coordinate Direct2D can be given: a number, and not so large that arithmetic on it stops being one.
inline bool sane(float v) { return std::isfinite(v) && std::fabs(v) < 1.0e9f; }
inline bool sane(float a, float b, float c, float d) { return sane(a) && sane(b) && sane(c) && sane(d); }

/// A transfer mode's number as megler.h has it; any other is drawn as SRC_OVER, and the log says so once.
int knownBlend(int blend) {
    if (blend >= MEGLER_GFX_BLEND_CLEAR && blend <= MEGLER_GFX_BLEND_MULTIPLY) return blend;
    note("blend-number", "a transfer mode numbered %d is not one of megler.h's nineteen: it is drawn as SRC_OVER (said once)", blend);
    return MEGLER_GFX_BLEND_SRC_OVER;
}

/// The paint of a call with whatever is out of range put right. The core has
/// checked it (megler.h, "THE PAINT"); this is so that a paint from anywhere
/// else cannot take Direct2D somewhere it does not come back from.
megler_gfx_paint checked(const megler_gfx_paint& given) {
    megler_gfx_paint p = given;
    p.blend = knownBlend(p.blend);
    if (p.style < MEGLER_GFX_FILL || p.style > MEGLER_GFX_FILL_AND_STROKE) p.style = MEGLER_GFX_FILL;
    if (!(p.stroke_width >= 0) || !std::isfinite(p.stroke_width)) p.stroke_width = 0;
    if (p.cap < MEGLER_GFX_CAP_BUTT || p.cap > MEGLER_GFX_CAP_SQUARE) p.cap = MEGLER_GFX_CAP_BUTT;
    if (p.join < MEGLER_GFX_JOIN_MITER || p.join > MEGLER_GFX_JOIN_BEVEL) p.join = MEGLER_GFX_JOIN_MITER;
    if (!(p.miter_limit > 0) || !std::isfinite(p.miter_limit)) p.miter_limit = 4;
    if (p.miter_limit > 1000) p.miter_limit = 1000;
    if (!(p.text_size > 0) || !std::isfinite(p.text_size)) p.text_size = 12;
    if (!(p.text_scale_x > 0) || !std::isfinite(p.text_scale_x)) p.text_scale_x = 1;
    if (!std::isfinite(p.text_skew_x)) p.text_skew_x = 0;
    if (!std::isfinite(p.letter_spacing)) p.letter_spacing = 0;
    if (p.text_align < MEGLER_GFX_ALIGN_LEFT || p.text_align > MEGLER_GFX_ALIGN_RIGHT) p.text_align = MEGLER_GFX_ALIGN_LEFT;
    if (p.filter_mode > MEGLER_GFX_BLEND_MULTIPLY) {
        note("filter-number", "a colour filter by a mode numbered %d, which is not one of megler.h's nineteen, is left out (said once)", p.filter_mode);
        p.filter_mode = -1;
    }
    if (p.filter_mode < 0) p.filter_mode = -1;
    if (!(p.shadow_radius > 0) || !std::isfinite(p.shadow_radius) || !sane(p.shadow_dx) || !sane(p.shadow_dy)) p.shadow_radius = 0;
    // (A blur as wide as the screen would take as long as it sounds.)
    if (p.shadow_radius > 150) p.shadow_radius = 150;
    return p;
}

// MARK: megler_gfx_host: canvases

void* canvasNew(void*, void* pixels, int width, int height, int stride) {
    Canvas* cv = nullptr;
    guarded("canvas_new", [&] {
        if (!started() || !pixels || width <= 0 || height <= 0 || stride < width * 4) return;
        maybeRecover();
        std::unique_ptr<Canvas> made(new Canvas());
        made->memory = static_cast<uint8_t*>(pixels);
        made->memoryW = width;
        made->memoryH = height;
        made->memoryStride = stride;
        made->base.px = made->memory;
        made->base.w = width;
        made->base.h = height;
        made->base.stride = stride;
        State& s = G();
        if (s.gpu && !gpuGone()) {
            // On the graphics processor: a context and a target of the canvas's size; the memory goes up before the first
            // drawing that does not replace it. (A canvas too large for the device's bitmaps is drawn in memory.)
            GpuDevice* d = gpuDev();
            made->triedDev = d;
            made->enterGpu(d);
        } else if (s.gpu && !s.gaveUp.load()) {
            // (Made while the device is lost: on the graphics processor once a new one is.)
            made->wantsGpu = true;
        }
        if (!made->base.make()) return;
        made->levels.emplace_back();
        made->levels[0].clip.box = made->base.bounds();
        touchClip(made->levels[0].clip);
        ++G().canvases;
        cv = made.release();
    });
    return cv;
}

void restoreLevel(Canvas& cv);

void releaseCanvas(void* canvas, bool preserveMemory) {
    Canvas* cv = canvasOf(canvas);
    if (!cv) return;
    guarded("canvas_free", [&] {
        // (Every save has been restored by now, and the canvas flushed: megler.h. Should one not have been, its layers are still joined to the picture.)
        while (cv->levels.size() > 1) restoreLevel(*cv);
        cv->base.end();
        if (cv->gc) {
            // (And should it not have been flushed, the memory gets what was drawn now, before the memory is the core's again.)
            if (preserveMemory) cv->base.pull(cv->base.bounds());
            cv->base.giveBackGpu();
            for (Surface& s : cv->work) {
                s.unbind();
                s.forgetGpu();
            }
            giveContext(cv->gc);
            cv->gc = nullptr;
        }
    });
    cv->magic = 0;
    delete cv;
}

void canvasFree(void*, void* canvas) { releaseCanvas(canvas, true); }
void canvasDiscard(void*, void* canvas) { releaseCanvas(canvas, false); }

/// With the flag gfx-profile, in noteDrawing's line (statsMutex): the calls since the last line by the time they took, on the
/// thread that shows the window and on the others.
void sayProfile(double seconds) {
    typedef unsigned long long ull;
    struct Row {
        const ProfiledCall* call;
        uint64_t calls, ticks, flushTicks, amount;
    };
    std::vector<Row> rows;
    const int n = gProfiledCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++) {
        ProfiledCall& p = gProfiled[i];
        const uint64_t calls = p.calls.load(), ticks = p.ticks.load(), flushTicks = p.flushTicks.load(), amount = p.amount.load();
        Row r = {&p, calls - p.lastCalls, ticks - p.lastTicks, flushTicks - p.lastFlushTicks, amount - p.lastAmount};
        p.lastCalls = calls;
        p.lastTicks = ticks;
        p.lastFlushTicks = flushTicks;
        p.lastAmount = amount;
        if (r.calls) rows.push_back(r);
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ticks + a.flushTicks > b.ticks + b.flushTicks; });
    for (int shows = 1; shows >= 0; shows--) {
        char text[1500];
        size_t used = 0;
        int listed = 0;
        for (const Row& r : rows) {
            if (r.call->shows != bool(shows) || listed >= 10 || used + 160 > sizeof(text)) continue;
            const char* name = r.call->name;
            const char* unit = !strcmp(name, "draw_path") || !strcmp(name, "clip_path") ? " path numbers"
                               : !strcmp(name, "draw_text")                            ? " characters"
                               : !strcmp(name, "draw_bitmap")                          ? " pixels"
                                                                                       : "";
            used += size_t(snprintf(text + used, sizeof(text) - used, "%s%s %llu (%.1f ms in them, %.1f ms flushing what they drew", used ? "; " : "", name,
                                    ull(r.calls), ticksToMs(r.ticks), ticksToMs(r.flushTicks)));
            if (*unit) used += size_t(snprintf(text + used, sizeof(text) - used, ", %llu%s", ull(r.amount), unit));
            used += size_t(snprintf(text + used, sizeof(text) - used, ")"));
            listed++;
        }
        if (used) say("gfx-profile, %.1f s, the calls %s by their time: %s", seconds, shows ? "on the thread that shows the window" : "on other threads", text);
    }
}

/// Addresses short: what the graphics processor keeps cut, or kept again (below, after the kept bitmaps).
void trimGraphicsCaches(bool scanAddresses);

/// Every 5 s while canvases are flushed: where the drawing's time went since the last line. Direct2D's own drawing
/// is what remains of the core's "the shell's drawing" after these.
void noteDrawing() {
    State& s = G();
    const uint64_t now = ticksNow();
    std::lock_guard<std::mutex> lock(s.statsMutex);
    const bool report = !s.statsAt || ticksToMs(now - s.statsAt) >= 5000.0;
#ifdef MG_WP81
    if (now >= s.nextBudgetCheck || (s.trimmed < 4 && now < s.oomUntil)) {
        s.nextBudgetCheck = now + msToTicks(250);
        if (!report) trimGraphicsCaches(false);
    }
#endif
    if (!report) return;
    State::Totals t;
    t.sessions = s.sessions;
    t.direct = s.direct;
    t.composed = s.composed;
    t.layers = s.layers;
    t.layerBlurs = s.layerBlurs;
    t.layerPixels = s.layerPixels;
    t.partTargets = s.partTargets;
    t.targetsMade = s.targetsMade;
    t.makeTicks = s.makeTicks;
    t.endTicks = s.endTicks;
    t.composeTicks = s.composeTicks;
    t.composedPixels = s.composedPixels;
    t.sessionPixels = s.sessionPixels;
    t.uploads = s.uploads;
    t.uploadPixels = s.uploadPixels;
    t.uploadTicks = s.uploadTicks;
    t.readBacks = s.readBacks;
    t.readBackPixels = s.readBackPixels;
    t.readBackTicks = s.readBackTicks;
    t.byEffects = s.byEffects;
    t.throughMemory = s.throughMemory;
    t.keptMade = s.keptMade;
    t.keptReused = s.keptReused;
    t.shown = s.shown;
    t.showTicks = s.showTicks;
    t.windowReadBacks = s.windowReadBacks;
    t.windowReadBackPixels = s.windowReadBackPixels;
    t.windowReadBackTicks = s.windowReadBackTicks;
    t.glFrames = s.glFrames;
    t.glWaitTicks = s.glWaitTicks;
    t.glTurnWaited = s.glTurnWaited;
    t.glTurnLate = s.glTurnLate;
    for (int k = 0; k < State::endWhys; k++) {
        t.endsBy[k] = s.endsBy[k];
        t.endTicksBy[k] = s.endTicksBy[k];
    }
    for (int k = 0; k < State::effectsWhys; k++) t.effectsBy[k] = s.effectsBy[k];
    for (int k = 0; k < State::blendModes; k++) t.effectsMode[k] = s.effectsMode[k];
    const State::Totals& l = s.statsLast;
    typedef unsigned long long ull;
    if (s.statsAt && t.sessions != l.sessions && s.gpu && !gpuGone()) {
        // On the graphics processor: what went up and came back, which is where the time goes now, the window's pictures
        // shown without the memory, and what is kept there. A read-back of a window shown so comes only when something read
        // its memory; those of other canvases are the contract's (the memory holds the picture when flush returns).
        const double seconds = ticksToMs(now - s.statsAt) / 1000.0;
        size_t keptCount;
        uint64_t keptBytes;
        {
            std::lock_guard<std::mutex> lock(s.keptMutex);
            keptCount = s.kept.size() + s.tinted.size();
            keptBytes = s.keptBytes;
        }
        uint64_t spareBytes = 0;
        {
            std::lock_guard<std::mutex> lock(s.gpuMutex);
            spareBytes = s.freeBytes;
        }
        const uint64_t windowBacks = t.windowReadBacks - l.windowReadBacks;
        say("%.1f s (graphics processor): %llu drawings begun and ended (%.1f ms ending them), %llu calls drawn by Direct2D, %llu by its effects, %llu "
            "through memory (%.1f ms), %llu layers of %.1f Mpx (%llu of them blurred); %llu pictures shown without the memory (%.1f ms), %llu OpenGL ES frames composed under them (%.1f "
            "ms waiting for their copies; %llu in turn from Mesa's textures, the copy of the frame before waited for, %llu of those not done by then); %llu uploads of %.2f Mpx (%.1f ms); read-backs "
            "(the wait for the processor in them): %llu of other canvases, %.2f Mpx (%.1f ms), %llu of the shown window's, %.2f Mpx (%.1f ms); bitmaps: "
            "%llu uploaded, %llu drawn from those kept, %zu kept in %.1f MB; canvases' bitmaps there now: %lld in %.1f MB (%.1f MB of them spare)",
            seconds, ull(t.sessions - l.sessions), ticksToMs(t.endTicks - l.endTicks), ull(t.direct - l.direct), ull(t.byEffects - l.byEffects),
            ull(t.throughMemory - l.throughMemory), ticksToMs(t.composeTicks - l.composeTicks), ull(t.layers - l.layers),
            double(t.layerPixels - l.layerPixels) / 1e6, ull(t.layerBlurs - l.layerBlurs), ull(t.shown - l.shown),
            ticksToMs(t.showTicks - l.showTicks), ull(t.glFrames - l.glFrames), ticksToMs(t.glWaitTicks - l.glWaitTicks),
            ull(t.glTurnWaited - l.glTurnWaited), ull(t.glTurnLate - l.glTurnLate), ull(t.uploads - l.uploads),
            double(t.uploadPixels - l.uploadPixels) / 1e6,
            ticksToMs(t.uploadTicks - l.uploadTicks), ull(t.readBacks - l.readBacks - windowBacks),
            double((t.readBackPixels - l.readBackPixels) - (t.windowReadBackPixels - l.windowReadBackPixels)) / 1e6,
            ticksToMs((t.readBackTicks - l.readBackTicks) - (t.windowReadBackTicks - l.windowReadBackTicks)), ull(windowBacks),
            double(t.windowReadBackPixels - l.windowReadBackPixels) / 1e6, ticksToMs(t.windowReadBackTicks - l.windowReadBackTicks),
            ull(t.keptMade - l.keptMade), ull(t.keptReused - l.keptReused), keptCount, double(keptBytes) / 1048576.0,
            static_cast<long long>(s.targetsLive.load()), double(s.targetBytesLive.load()) / 1048576.0, double(spareBytes) / 1048576.0);
        static const char* const whys[State::endWhys] = {"the window's picture shown", "a canvas flushed", "a call drawn by the effects",
                                                         "the picture copied for the effects", "an upload", "a read-back",
                                                         "a layer put on by a mode", "a layer put on blurred", "a sweep's colours",
                                                         "OpenGL ES frames composed", "other"};
        char ends[700];
        size_t used = 0;
        for (int k = 0; k < State::endWhys && used + 100 < sizeof(ends); k++) {
            const uint64_t n = t.endsBy[k] - l.endsBy[k];
            if (!n) continue;
            used += size_t(snprintf(ends + used, sizeof(ends) - used, "%s%s %llu (%.1f ms)", used ? ", " : "", whys[k], ull(n),
                                    ticksToMs(t.endTicksBy[k] - l.endTicksBy[k])));
        }
        if (used) say("the drawings ended, by what ended them: %s", ends);
        static const char* const effectsWhys[State::effectsWhys] = {"a shape or text in another mode", "a shader with a colour filter",
                                                                   "a sweep", "a fill and stroke", "a bitmap in another mode",
                                                                   "a colour", "a path's shadow", "an outline's shadow, not a path's",
                                                                   "another shape's shadow", "a shadow over a million pixels",
                                                                   "a shadow in another mode", "a layer in another mode",
                                                                   "a blurred layer", "a canvas in another mode", "other"};
        static const char* const modes[State::blendModes] = {"CLEAR", "SRC", "DST", "SRC_OVER", "DST_OVER", "SRC_IN", "DST_IN",
                                                            "SRC_OUT", "DST_OUT", "SRC_ATOP", "DST_ATOP", "XOR", "PLUS", "MODULATE",
                                                            "SCREEN", "OVERLAY", "DARKEN", "LIGHTEN", "MULTIPLY"};
        char why[700];
        used = 0;
        for (int k = 0; k < State::effectsWhys && used + 100 < sizeof(why); k++) {
            const uint64_t n = t.effectsBy[k] - l.effectsBy[k];
            if (n) used += size_t(snprintf(why + used, sizeof(why) - used, "%s%s %llu", used ? ", " : "", effectsWhys[k], ull(n)));
        }
        for (int k = 0; k < State::blendModes && used + 40 < sizeof(why); k++) {
            const uint64_t n = t.effectsMode[k] - l.effectsMode[k];
            if (n) used += size_t(snprintf(why + used, sizeof(why) - used, "%s%s %llu", used ? "; " : "", modes[k], ull(n)));
        }
        if (used) say("the calls put on by the effects, by why and by mode: %s", why);
        if (s.shadowsMade || s.shadowsReused) {
            std::lock_guard<std::mutex> lock(s.shadowMutex);
            say("shadows, in all: %llu made and kept, %llu laid from those kept; %zu kept in %.1f MB", ull(s.shadowsMade.load()),
                ull(s.shadowsReused.load()), s.shadows.size(), double(s.shadowBytes) / 1048576.0);
        }
        if (s.roundClips.load())
            say("clips that are one rounded rectangle, in all: %llu; the drawings under them: %llu with the box alone, %llu filled through the "
                "rectangle; %llu layers pushed for them",
                ull(s.roundClips.load()), ull(s.roundUses[0].load()), ull(s.roundUses[1].load()), ull(s.roundUses[2].load()));
        if (s.profiling.load()) sayProfile(seconds);
    } else if (s.statsAt && t.sessions != l.sessions) {
        const double seconds = ticksToMs(now - s.statsAt) / 1000.0;
        const uint64_t sessions = t.sessions - l.sessions;
        say("%.1f s: %llu drawings begun and ended over %.1f Mpx in all (%.1f ms ending them), %llu calls drawn by Direct2D, %llu by the host's arithmetic over "
            "%.1f Mpx (%.1f ms), %llu layers, %llu render targets made (%.1f ms), a target moved to a part %llu times",
            seconds, ull(sessions), double(t.sessionPixels - l.sessionPixels) / 1e6, ticksToMs(t.endTicks - l.endTicks), ull(t.direct - l.direct),
            ull(t.composed - l.composed), double(t.composedPixels - l.composedPixels) / 1e6, ticksToMs(t.composeTicks - l.composeTicks), ull(t.layers - l.layers),
            ull(t.targetsMade - l.targetsMade), ticksToMs(t.makeTicks - l.makeTicks), ull(t.partTargets - l.partTargets));
    }
    // And the videos laid under the views (drawTexture, GfxHost::showVideoFrame): a picture composed so cost no drawing. And
    // what else became of them, which is where a picture of a video shown wrong would come from: composed while a drawing of
    // the views had the video elsewhere, moved, given up, shown with no picture, or drawn among the views, and why.
    uint64_t v[State::videoCounts];
    bool changed = false;
    for (int k = 0; k < State::videoCounts; k++) {
        const uint64_t count = s.videoCount[k].load();
        v[k] = count - s.videoSaid[k];
        s.videoSaid[k] = count;
        changed = changed || v[k];
    }
    if (s.statsAt && changed)
        say("%.1f s: videos under the views: %llu places taken as the views were drawn, %llu pictures composed with the views as they were last shown and "
            "shown, nothing of the views drawn for them (%llu of them while a drawing of the views had the video elsewhere, composed where the views "
            "shown had it); as drawings were shown %llu places moved or grew and %llu videos were given up, the views drawn where they were without "
            "them; %llu let go with their textures; %llu pictures of videos not under the views, left to their views; %llu holes composed with no "
            "picture in them; a decoder's pictures drawn among the views: %llu on another canvas, %llu in a layer, %llu translucent, %llu through a "
            "shaped clip, %llu turned, %llu by the flag",
            ticksToMs(now - s.statsAt) / 1000.0, ull(v[State::videoPlaced]), ull(v[State::videoComposed]), ull(v[State::videoAhead]),
            ull(v[State::videoMoved]), ull(v[State::videoGone]), ull(v[State::videoForgotten]), ull(v[State::videoLeft]), ull(v[State::videoEmpty]),
            ull(v[State::videoAmongOther]), ull(v[State::videoAmongLayer]), ull(v[State::videoAmongAlpha]), ull(v[State::videoAmongShape]),
            ull(v[State::videoAmongTurned]), ull(v[State::videoAmongFlag]));
    s.statsLast = t;
    s.statsAt = now;
    // (And whether what the graphics processor keeps is to be cut for the addresses, or kept again.)
    trimGraphicsCaches(true);
}

void flush(void*, void* canvas) {
    Canvas* cv = canvasOf(canvas);
    if (!cv) return;
    noteDrawing();
    // What is drawn into a layer that is still open is in the layer's picture, and reaches the memory at the layer's restore.
    guarded("flush", [&] {
        cv->base.end();
        // On the graphics processor: what was drawn outside the layers since the last flush is read back.
        if (cv->base.gc) cv->base.pull(cv->base.bounds());
        // The memory a composed drawing was put together in is kept for the next one, unless it is large: a phone has little.
        for (Surface* scratch : {&cv->cover, &cv->source, &cv->extra})
            if (scratch->own.capacity() > scratchKept) scratch->release();
        // So are the work surfaces on the graphics processor.
        for (Surface& s : cv->work)
            if (s.gpu) {
                const D2D1_SIZE_U size = s.gpu->GetPixelSize();
                if (uint64_t(size.width) * size.height > scratchKept * 4) {
                    s.unbind();
                    s.forgetGpu();
                }
            }
        if (cv->tint.capacity() > scratchKept) std::vector<uint32_t>().swap(cv->tint);
        if (cv->blurA.capacity() > scratchKept * 4) {
            std::vector<uint8_t>().swap(cv->blurA);
            std::vector<uint8_t>().swap(cv->blurB);
        }
    });
}

void touched(void*, void* canvas) {
    // In memory nothing is to be done: Direct2D reads the memory when it draws on it, and nothing drawn is waiting (the
    // core has flushed). On the graphics processor the memory is uploaded before the next drawing (Surface::beginGpu).
    Canvas* cv = canvasOf(canvas);
    if (!cv || !cv->base.gc) return;
    if (G().traceTextGpu.load(std::memory_order_relaxed) && !cv->base.gpuAhead.empty() && textGpuLine())
        say("canvas %llu touched: what the processor drew in %d,%d to %d,%d and nothing read back is given up for the memory",
            static_cast<unsigned long long>(cv->serial), cv->base.gpuAhead.l, cv->base.gpuAhead.t, cv->base.gpuAhead.r, cv->base.gpuAhead.b);
    cv->base.gpuAhead = Box();
    cv->base.memAhead = cv->base.bounds();
}

/// Whether `texture` is of the device `d`: a texture of another device's (the window host's of a device lost and replaced,
/// before it has made its own again) is not for d's contexts, which Direct3D does not always refuse.
bool textureOf(ID3D11Texture2D* texture, const GpuDevice* d) {
    if (!texture || !d || !d->d3d) return false;
    Ref<ID3D11Device> owner;
    texture->GetDevice(owner.put());
    return owner.get() == d->d3d.get();
}

/// A target bitmap over a texture of the window host's on the device `d`, kept in `bitmap` for
/// the texture it was made for (`kept`, and the device `keptDev`), under windowMutex, and made again
/// when it gives another texture (`fresh`: it did, and what that holds is
/// not known). (The bitmap holds the texture, so a new one is never at the
/// address of the old while the old is kept.) Null for a texture of another device's.
Ref<ID2D1Bitmap1> targetBitmapFor(const GpuDevice* d, ID3D11Texture2D* texture, bool* fresh, Ref<ID2D1Bitmap1>& bitmap, ID3D11Texture2D*& kept,
                                  const GpuDevice*& keptDev) {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.windowMutex);
    *fresh = false;
    if (texture == kept && bitmap && keptDev == d) return bitmap;
    *fresh = true;
    bitmap.reset();
    kept = nullptr;
    keptDev = nullptr;
    if (!textureOf(texture, d)) {
        note("window-device", "the window host gave a texture of another device than the one drawn with (one lost and replaced): its picture goes through "
                              "the memory until it gives one of the new device (said once)");
        return bitmap;
    }
    Ref<IDXGISurface> surface;
    HRESULT hr = texture->QueryInterface(__uuidof(IDXGISurface), reinterpret_cast<void**>(surface.put()));
    if (SUCCEEDED(hr))
        hr = d->resource->CreateBitmapFromDxgiSurface(
            surface.get(),
            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW),
                                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f),
            bitmap.put());
    if (FAILED(hr)) {
        gpuFailed("ID2D1DeviceContext::CreateBitmapFromDxgiSurface", hr, d);
        bitmap.reset();
        return bitmap;
    }
    kept = texture;
    keptDev = d;
    return bitmap;
}

/// The one over the window host's target texture.
Ref<ID2D1Bitmap1> windowBitmapFor(const GpuDevice* d, ID3D11Texture2D* texture, bool* fresh) {
    State& s = G();
    return targetBitmapFor(d, texture, fresh, s.windowBitmap, s.windowTexture, s.windowDev);
}

/// ... and the one over the swap chain's back buffer.
Ref<ID2D1Bitmap1> backBitmapFor(const GpuDevice* d, ID3D11Texture2D* texture, bool* fresh) {
    State& s = G();
    return targetBitmapFor(d, texture, fresh, s.backBitmap, s.backTexture, s.backDev);
}

/// The parts the last two pictures that went straight into the swap chain's buffers changed, newest first (present's).
Box gDirectParts[2];

/// The bitmap over the swap chain's back buffer let go of (no context keeps it as its target between pictures, present):
/// resizing the buffers wants every reference to them gone.
void releaseBack() {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.windowMutex);
    s.backBitmap.reset();
    s.backTexture = nullptr;
    s.backDev = nullptr;
}

// MARK: The window composed of OpenGL ES frames and the views (megler_gfx_host.gl_frame, gl_place)

/// What the window is composed of once an app draws with EGL on a view and
/// the core leaves the composing to the shell: each layer's place and last
/// frame, and the views' picture as present last showed it. All of it under
/// `mutex`, on the app's main thread (present, gl_place) and the GL threads
/// (gl_frame, gl_place).
/// A TextureView's frames that an app makes with OpenGL ES, kept here by the texture's id: the last one copied out of ANGLE's
/// texture into one of the id's own, as gl_frame copies a layer's, which a canvas draws among the views (drawTexture), nothing
/// read back. Under `mutex`, on the GL threads (textureFrame) and the canvases' (drawTexture).
struct KeptTextures {
    struct Texture {
        void* handle = nullptr;      // the shared handle ANGLE's texture was opened by
        int width = 0, height = 0;   // the frames' size as the core said it then (sameTexture)
        Ref<ID3D11Texture2D> shared; // ANGLE's texture, opened on this device
        Ref<IDXGIKeyedMutex> mutex;  // its keyed mutex, where ANGLE shares it with one
        Ref<ID3D11Texture2D> copy;   // its last frame, copied out of it
        Ref<ID2D1Bitmap1> frame;     // the copy as Direct2D draws it: rows bottom first
        bool have = false;           // a frame has been copied
        bool topFirst = false;       // the frames are a decoder's (GfxHost::showVideoFrame): rows top first, no shared handle
    };
    std::mutex mutex;
    std::unordered_map<int, Texture> byId;
    Ref<ID3D11Query> copied;         // signalled when a copy is done, for a texture without a keyed mutex
    const GpuDevice* dev = nullptr;  // the device all of it is of (keptOn)
};

KeptTextures& keptTextures() {
    // Never destroyed, as State is not.
    static KeptTextures* const k = new KeptTextures();
    return *k;
}

struct Composition {
    struct Layer {
        Box rect;                    // where its frames go, in the window's (the views') pixels; empty: nowhere
        int flags = 0;               // gl_place's MEGLER_GL_*: over the views, translucent, a media overlay
        void* handle = nullptr;      // the shared handle its surface's texture was opened by
        int width = 0, height = 0;   // the frames' size as the core said it then (sameTexture)
        Ref<ID3D11Texture2D> shared; // ANGLE's texture of the surface, opened on this device
        Ref<IDXGIKeyedMutex> mutex;  // its keyed mutex, where ANGLE shares it with one (gecko-w10m's does)
        Ref<ID3D11Texture2D> copy;   // its last frame, copied out of it
        Ref<ID2D1Bitmap1> frame;     // the copy as Direct2D draws it: rows bottom first, alpha ignored (a frame is opaque)
        Ref<ID2D1Bitmap1> translucent; // the same copy with its alpha, premultiplied, for a layer over the views that keeps it
        /// The textures of a surface whose frames come in turn from several (the core's ring, on Mesa): each opened once, by its
        /// handle. Such a texture is drawn into again one frame after it came: mg_java_gl.c's ring of three hands the frame in
        /// texture k over at swap k+1 and has the app draw into texture k again right after swap k+2. So its copy is not waited
        /// for as it is made but at the layer's next frame (turnCopied), before the core gives the texture back to the app.
        std::vector<std::pair<void*, Ref<ID3D11Texture2D>>> opened;
        /// The queries that end the copies out of the ring's textures in turn, taken in turn; turnPending: the other one
        /// (turnCopied[turnNext ^ 1]) ends a copy not waited for yet.
        Ref<ID3D11Query> turnCopied[2];
        int turnNext = 0;
        bool turnPending = false;
        int srcW = 0, srcH = 0;      // the part of the frames the app draws in (gl_content), at their bottom left; 0: all
        /// The copy's bitmap (`frame` is it, or one of `direct`).
        Ref<ID2D1Bitmap1> copied;
        /// Mesa's ring textures drawn from as they are, with no copy (takeFrame, directFrame): a bitmap over each, by its handle.
        std::vector<std::pair<void*, Ref<ID2D1Bitmap1>>> direct;
        std::vector<void*> seen;     // handles that have come before (the last eight)
        void* last = nullptr;        // the handle of the frame before
#ifdef MG_WP81
        bool sampling = false;
        Ref<ID3D11Query> sampled;
        bool fenced = false;
#endif
        bool noDirect = false;       // a texture could not be drawn from as it is: copied from then on
    };
    /// A layer started again for another texture: its place and flags kept, all else let go.
    static void reset(Layer& l) {
        const Box rect = l.rect;
        const int flags = l.flags;
        const int srcW = l.srcW, srcH = l.srcH;
        const bool noDirect = l.noDirect;
        l = Layer();
        l.rect = rect;
        l.flags = flags;
        l.srcW = srcW;
        l.srcH = srcH;
        l.noDirect = noDirect;
    }
    /// A TextureView's or a SurfaceView's video under the views (drawTexture on the window's canvas): its picture is the id's
    /// newest in KeptTextures, rows top first, scaled to `rect`, shown where the views left `clip` open for it.
    struct Video {
        int id = 0;
        Box rect, clip;              // in the window's (the views') pixels
        uint64_t order = 0;          // later ones over earlier ones: the order the views last drew them in
    };
    std::mutex mutex;
    bool layered = false;            // frames or places have come: present keeps the views and composes the window here
    Layer layers[8];
    /// The videos as the views were last shown (present): where `views` has their holes, and what the window is composed of.
    std::vector<Video> videos;
    /// The places the drawing of the views going on now took (drawTexture), the videos' from that drawing's present on. Not
    /// before: a picture that comes meanwhile (showVideoFrame) is composed with the views as they were last shown, which have
    /// the holes where `videos` has the places.
    std::vector<Video> placing;
    uint64_t videoOrder = 0;
    Ref<ID2D1Bitmap1> views;         // the views' picture as present last showed it, rows top first
    int width = 0, height = 0;
    bool haveViews = false;
    Box pending;                     // composed again at the next showing: where a layer was, or is now
    Ref<ID2D1DeviceContext> dc;      // what composes, on any of those threads
    Ref<ID3D11Query> copied;         // signalled when a frame's copy is done
    const GpuDevice* dev = nullptr;  // the device all of it is of (compositionOn)
    /// Whether the views' picture has anything over a layer's frame (showStraight): one more each time present copies them
    /// in; and what the last look at its alpha found, for which picture and rectangle (viewsClearIn).
    uint64_t viewsVersion = 1;
    struct Probe {
        Ref<ID2D1Bitmap1> bitmap;    // the views' part copied out, to be read (CPU_READ)
        Ref<ID3D11Query> done;       // signalled once the copy is
        bool busy = false;
        uint64_t version = 0;
        Box rect;
        uint64_t started = 0;        // ticksNow() at the copy
    } probe;
    uint64_t clearVersion = 0;       // 0: nothing found yet
    Box clearRect;
    bool clear = false;
    bool straight = false;           // the last showing put the frame straight into the swap chain's buffer
    int turnsSaid = 0;               // lines the log has had of the way changing (the first twenty)
    std::atomic<uint64_t> straightShown{0}, composedShown{0};
};

/// The window of an app whose whole window is one OpenGL ES surface of native code's on Mesa (megler_gfx_host.window_frame):
/// its last frame, copied out of the shared texture as a layer's is, and what draws it into the window. Under `mutex`, on
/// the thread that swaps.
struct NativeWindow {
    std::mutex mutex;
    Composition::Layer layer;
    Ref<ID2D1DeviceContext> dc;
    Ref<ID3D11Query> copied;
    uint64_t frames = 0, straight = 0;
    const GpuDevice* dev = nullptr;  // the device all of it is of (nativeWindowOn)
};

NativeWindow& nativeWindow() {
    // Never destroyed, as State is not.
    static NativeWindow* const n = new NativeWindow();
    return *n;
}

Box boxOf(int l, int t, int r, int b) {
    Box x;
    x.l = l;
    x.t = t;
    x.r = r;
    x.b = b;
    return x;
}

bool sameBox(const Box& a, const Box& b) { return a.l == b.l && a.t == b.t && a.r == b.r && a.b == b.b; }

Composition& composition() {
    // Never destroyed, as State is not.
    static Composition* const c = new Composition();
    return *c;
}

/// With the composition's lock held: what it has of a device other than `d` (one lost and replaced) let go of -- the
/// layers' textures, copies and queries, the views' picture as present last showed it, what composes -- and `d` the one
/// for what is made from now on. The layers' places and flags and the videos' places stay, and the window is composed
/// whole once the views are shown again. False where `d` is not the device drawn with now.
bool compositionOn(Composition& c, const GpuDevice* d) {
    if (!gpuCurrent(d)) return false;
    if (c.dev == d) return true;
    for (Composition::Layer& l : c.layers) Composition::reset(l);
    c.views.reset();
    c.haveViews = false;
    c.dc.reset();
    c.copied.reset();
    c.probe = Composition::Probe();
    c.clearVersion = 0;
    c.clear = false;
    c.straight = false;
    c.pending = boxOf(0, 0, c.width, c.height);
    c.dev = d;
    return true;
}

/// The same for the native window's (window_frame), with its lock held.
bool nativeWindowOn(NativeWindow& n, const GpuDevice* d) {
    if (!gpuCurrent(d)) return false;
    if (n.dev == d) return true;
    Composition::reset(n.layer);
    n.dc.reset();
    n.copied.reset();
    n.dev = d;
    return true;
}

/// And for the pictures kept for views to draw (texture_frame, a decoder's), with their lock held: every id's let go of,
/// and its next frame kept on `d`.
bool keptOn(KeptTextures& k, const GpuDevice* d) {
    if (!gpuCurrent(d)) return false;
    if (k.dev == d) return true;
    k.byId.clear();
    k.copied.reset();
    k.dev = d;
    return true;
}

/// A video no longer under the views (its texture is gone): what it covered is composed again at the next showing.
void forgetVideo(int id) {
    Composition& c = composition();
    std::lock_guard<std::mutex> lock(c.mutex);
    for (size_t i = c.videos.size(); i-- > 0;) {
        if (c.videos[i].id != id) continue;
        c.pending.include(c.videos[i].clip);
        c.videos.erase(c.videos.begin() + std::ptrdiff_t(i));
        ++G().videoCount[State::videoForgotten];
    }
    for (size_t i = c.placing.size(); i-- > 0;)
        if (c.placing[i].id == id) c.placing.erase(c.placing.begin() + std::ptrdiff_t(i));
}

/// With the composition's lock held, as present shows a drawing of the views that changed `part`: the places that drawing
/// took (drawTexture) are the videos' from now on, and what they covered and cover now is composed again. Drawn again where
/// it was, a place keeps what the views left open for it before too: a drawing of a part of the window (a small view's
/// animation over the video) clips the list to that part, and what it did not draw keeps the hole it had. Drawn elsewhere
/// (moved), it is where it is now. And a video the drawing did not place where it drew is no longer under the views (its
/// view scrolled away, was hidden, or draws it among them now): every view in a part drawn again is drawn again, the video's
/// view too. It no longer goes under them, nor over another video put there since.
/// Only here, with the views that have the holes. Taken at once, a picture that came while the views were being drawn with
/// the video moved was composed with the views as last shown and the video at its new place, where they have no hole yet:
/// the video hidden, and its old hole shown empty, black -- for a picture, whenever one came so while the video moved or
/// grew (suspected of the flicker of YouTube's Shorts, swiped from one to the next, on an HP Elite x3, 748).
void takePlaces(Composition& c, const Box& part) {
    for (size_t i = c.videos.size(); i-- > 0;) {
        const Composition::Video& v = c.videos[i];
        bool placed = false;
        for (const Composition::Video& p : c.placing) placed = placed || p.id == v.id;
        Box both = v.clip;
        both.intersect(part);
        if (placed || both.empty()) continue;
        c.pending.include(v.clip);
        c.videos.erase(c.videos.begin() + std::ptrdiff_t(i));
        ++G().videoCount[State::videoGone];
    }
    for (Composition::Video& p : c.placing) {
        bool known = false;
        for (Composition::Video& w : c.videos) {
            if (w.id != p.id) continue;
            if (w.rect.l == p.rect.l && w.rect.t == p.rect.t && w.rect.r == p.rect.r && w.rect.b == p.rect.b) {
                p.clip.include(w.clip);
            } else {
                c.pending.include(w.clip);
                ++G().videoCount[State::videoMoved];
            }
            w = p;
            known = true;
        }
        if (!known) c.videos.push_back(p);
        c.pending.include(p.clip);
    }
    c.placing.clear();
}

/// The flag gl-copy-frames (GfxHost::setCopyFrames): every OpenGL ES frame copied out of its texture (no drawing from Mesa's
/// as it is, directFrame) and the copy waited for, a ring's too -- to tell a frame the shell read too early from one the
/// driver drew wrong.
bool glCopyFrames() { return G().copyFrames; }

/// Whether the OpenGL ES frames' shared textures hold their rows top first: Mesa's (freedreno over D3DKMT), which renders into
/// the D3D11 texture as Direct3D lays it out, where ANGLE's keep OpenGL's order, the bottom row first, which the composing
/// here is made for. GTA: Vice City's frames came out upside down on Mesa. Which of the two the app draws with is its setting
/// Graphics, or ANGLE where Mesa could not be had: the core says which it came to (megler_gles) once the app has used EGL,
/// before any frame comes. (Not whether Mesa's DLLs are in the package: a phone's package carries both.)
bool glFramesTopFirst() {
    const char* gles = megler_gles();
    return gles && strcmp(gles, "mesa") == 0;
}

/// The part of an OpenGL ES frame's copy that holds the frame of width x height the core said: the copy's first rows and
/// columns where Mesa's texture is larger, NULL (the whole) where it is not. Mesa makes a shared pbuffer's texture with its
/// height rounded up to 32, the rows past the pbuffer's left to the GPU (drivers/mesa-arm32, megler-0028: an exact one hung
/// it at Asphalt 9's windows of 888x499 and 1142x642), and its rows come top first, so the frame is the texture's first rows.
/// ANGLE's textures are the frame whole: one of another size is drawn whole, as ever (noteOtherSize).
const D2D1_RECT_F* glFramePart(ID2D1Bitmap* bitmap, int width, int height, D2D1_RECT_F& part) {
    if (!bitmap || width <= 0 || height <= 0 || !glFramesTopFirst()) return nullptr;
    const D2D1_SIZE_U have = bitmap->GetPixelSize();
    if (int(have.width) <= width && int(have.height) <= height) return nullptr;
    part = D2D1::RectF(0.0f, 0.0f, float(std::min(width, int(have.width))), float(std::min(height, int(have.height))));
    return &part;
}

/// The part of a layer's frame to draw, in its bitmap `bitmap`; NULL: the whole bitmap, which is the frame. Mesa's texture
/// has rows to spare below the frame (glFramePart: the frame is its first rows and columns, layer.width x layer.height as
/// the core said them). And where the app draws in less than its surface (gl_content: ANativeWindow_setBuffersGeometry
/// asked for less than the view's size, which the surface keeps), the part shown is the app's, srcW x srcH at the bottom
/// left of the frame as OpenGL has it: the frame's last rows where its rows are the top first (Mesa's), its first where
/// they are the bottom first (ANGLE's). `smooth`: the app's part is scaled up, to be drawn smoothly.
const D2D1_RECT_F* framePart(const Composition::Layer& layer, ID2D1Bitmap* bitmap, D2D1_RECT_F& part, bool* smooth = nullptr) {
    if (smooth) *smooth = false;
    if (!bitmap) return nullptr;
    const D2D1_SIZE_U size = bitmap->GetPixelSize();
    D2D1_RECT_F frame = D2D1::RectF(0.0f, 0.0f, float(size.width), float(size.height));
    const D2D1_RECT_F* spare = glFramePart(bitmap, layer.width, layer.height, frame);
    if (layer.srcW <= 0 || layer.srcH <= 0 || (float(layer.srcW) >= frame.right && float(layer.srcH) >= frame.bottom)) {
        if (!spare) return nullptr;
        part = frame;
        return &part;
    }
    const float w = std::min(float(layer.srcW), frame.right), h = std::min(float(layer.srcH), frame.bottom);
    part = glFramesTopFirst() ? D2D1::RectF(0.0f, frame.bottom - h, w, frame.bottom) : D2D1::RectF(0.0f, 0.0f, w, h);
    if (smooth) *smooth = true;
    return &part;
}

/// The premultiplied picture of a translucent layer's last frame (the same
/// copy, its alpha kept): made at its first use; NULL when it cannot be.
ID2D1Bitmap1* translucentFrame(Composition::Layer& layer, const GpuDevice* d) {
    if (layer.translucent) return layer.translucent.get();
    if (!layer.copy || !d) return nullptr;
    D3D11_TEXTURE2D_DESC desc = {};
    layer.copy->GetDesc(&desc);
    Ref<IDXGISurface> surface;
    HRESULT hr = layer.copy->QueryInterface(__uuidof(IDXGISurface), reinterpret_cast<void**>(surface.put()));
    if (SUCCEEDED(hr))
        hr = d->resource->CreateBitmapFromDxgiSurface(
            surface.get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f),
            layer.translucent.put());
    if (FAILED(hr)) {
        note("gl-translucent", "an OpenGL ES frame of format %u cannot be drawn with its alpha (0x%08lX): it is drawn opaque", unsigned(desc.Format),
             static_cast<unsigned long>(hr));
        layer.translucent.reset();
        return nullptr;
    }
    return layer.translucent.get();
}

#ifdef MG_WP81
Matrix3x2F phoneTransform(const GfxHost::Window& window, int w, int h, bool bottomFirst) {
    const auto m = phone::pictureMatrix(window.phoneTurn ? window.phoneTurn() : 0, float(w), float(h), bottomFirst);
    return Matrix3x2F(m.xx, m.xy, m.yx, m.yy, m.x, m.y);
}
#endif

/// With the composition's lock held: `part` of the window (the views'
/// pixels, rows top first) composed into the window host's texture, whose
/// rows are bottom first except on the upright WP8.1 target. In each
/// rectangle of a layer under the views that has a frame (those without
/// MEGLER_GL_OVERLAY first), the frame -- bottom row first already, so put
/// in as it is, scaled to the rectangle, opaque -- with the views over it;
/// then the videos under the views; then the frames of the layers over the
/// views (MEGLER_GL_ABOVE), opaque or, with MEGLER_GL_TRANSLUCENT, their
/// premultiplied colours over what is there, as Android's compositor puts a
/// surface on top of the window. An unchanged frame costs this and nothing else.
bool composeWindow(ID2D1Bitmap1* onto, Box part, const GfxHost::Window& window, bool clearViews = false) {
    State& s = G();
    Composition& c = composition();
    Box all;
    all.r = c.width;
    all.b = c.height;
    part.intersect(all);
    if (part.empty() || !c.views) return true;
    if (!c.dev) return false;
    if (!c.dc) {
        const HRESULT hr = c.dev->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, c.dc.put());
        if (FAILED(hr)) {
            gpuFailed("ID2D1Device::CreateDeviceContext", hr, c.dev);
            c.dc.reset();
            return false;
        }
    }
    ID2D1DeviceContext* dc = c.dc.get();
    const float h = float(c.height);
#ifdef MG_WP81
    const auto turned = phoneTransform(window, c.width, c.height, false);
    const auto glTransform = phoneTransform(window, c.width, c.height, true);
#else
    (void)window;
    const Matrix3x2F turned(1, 0, 0, -1, 0, h);
    const auto glTransform = Matrix3x2F::Identity();
#endif
    dc->SetTarget(onto);
    dc->BeginDraw();
    dc->SetTransform(turned);
    dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
    const D2D1_RECT_F whole = D2D1::RectF(float(part.l), float(part.t), float(part.r), float(part.b));
    // A layer under the views replaces its whole rectangle with
    // COPY, then draws the views on top. Skip the redundant screen-sized
    // draw when that rectangle covers the damage, even for a cropped game.
    bool drawBackground = true;
#ifdef MG_WP81
    for (const auto& layer : c.layers) {
        if (layer.frame && !(layer.flags & MEGLER_GL_ABOVE) && layer.rect.covers(part)) {
            drawBackground = false;
            break;
        }
    }
#endif
    if (drawBackground)
        dc->DrawBitmap(c.views.get(), &whole, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &whole, nullptr);
    for (int pass = 0; pass < 2; pass++)
        for (Composition::Layer& layer : c.layers) {
            if (!layer.frame || layer.rect.empty() || (layer.flags & MEGLER_GL_ABOVE) || ((layer.flags & MEGLER_GL_OVERLAY) != 0) != (pass == 1)) continue;
            Box b = layer.rect;
            b.intersect(part);
            if (b.empty()) continue;
            dc->SetTransform(glTransform);
            dc->PushAxisAlignedClip(D2D1::RectF(float(b.l), h - float(b.b), float(b.r), h - float(b.t)), D2D1_ANTIALIAS_MODE_ALIASED);
            const D2D1_RECT_F at = D2D1::RectF(float(layer.rect.l), h - float(layer.rect.b), float(layer.rect.r), h - float(layer.rect.t));
            if (glFramesTopFirst()) dc->SetTransform(Matrix3x2F(1, 0, 0, -1, 0, at.top + at.bottom) * glTransform);
            D2D1_RECT_F src;
            bool smooth = false;
            const D2D1_RECT_F* from = framePart(layer, layer.frame.get(), src, &smooth);
            dc->DrawBitmap(layer.frame.get(), &at, 1.0f, smooth ? D2D1_INTERPOLATION_MODE_LINEAR : D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, from, nullptr);
            dc->PopAxisAlignedClip();
            if (clearViews) continue;
            dc->SetTransform(turned);
            const D2D1_RECT_F over = D2D1::RectF(float(b.l), float(b.t), float(b.r), float(b.b));
            dc->PushAxisAlignedClip(over, D2D1_ANTIALIAS_MODE_ALIASED);
            dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
            dc->DrawBitmap(c.views.get(), &over, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &over, nullptr);
            dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
            dc->PopAxisAlignedClip();
        }
    // And the videos under the views: each newest picture (rows top first, so drawn turned as the views are), smoothly
    // scaled to its rectangle, in the part the views left open, then the views over it there.
    if (!c.videos.empty()) {
        std::vector<Composition::Video> videos = c.videos;
        std::sort(videos.begin(), videos.end(), [](const Composition::Video& a, const Composition::Video& b) { return a.order < b.order; });
        for (const Composition::Video& v : videos) {
            Box b = v.clip;
            b.intersect(part);
            if (b.empty()) continue;
            Ref<ID2D1Bitmap1> frame;
            {
                KeptTextures& k = keptTextures();
                std::lock_guard<std::mutex> lock(k.mutex);
                const auto found = k.byId.find(v.id);
                if (k.dev == c.dev && found != k.byId.end() && found->second.have && found->second.topFirst) frame = found->second.frame;
            }
            if (!frame) {
                ++s.videoCount[State::videoEmpty];
                continue;
            }
            dc->SetTransform(turned);
            const D2D1_RECT_F open = D2D1::RectF(float(b.l), float(b.t), float(b.r), float(b.b));
            dc->PushAxisAlignedClip(open, D2D1_ANTIALIAS_MODE_ALIASED);
            const D2D1_RECT_F at = D2D1::RectF(float(v.rect.l), float(v.rect.t), float(v.rect.r), float(v.rect.b));
            dc->DrawBitmap(frame.get(), &at, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
            dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
            dc->DrawBitmap(c.views.get(), &open, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &open, nullptr);
            dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
            dc->PopAxisAlignedClip();
        }
    }
    // And the layers over the views, in their order: a surface on top of the window (Flutter's whole interface, over a map).
    for (Composition::Layer& layer : c.layers) {
        if (!layer.frame || layer.rect.empty() || !(layer.flags & MEGLER_GL_ABOVE)) continue;
        Box b = layer.rect;
        b.intersect(part);
        if (b.empty()) continue;
        ID2D1Bitmap1* frame = (layer.flags & MEGLER_GL_TRANSLUCENT) ? translucentFrame(layer, c.dev) : nullptr;
        dc->SetTransform(glTransform);
        dc->SetPrimitiveBlend(frame ? D2D1_PRIMITIVE_BLEND_SOURCE_OVER : D2D1_PRIMITIVE_BLEND_COPY);
        dc->PushAxisAlignedClip(D2D1::RectF(float(b.l), h - float(b.b), float(b.r), h - float(b.t)), D2D1_ANTIALIAS_MODE_ALIASED);
        const D2D1_RECT_F at = D2D1::RectF(float(layer.rect.l), h - float(layer.rect.b), float(layer.rect.r), h - float(layer.rect.t));
        if (glFramesTopFirst()) dc->SetTransform(Matrix3x2F(1, 0, 0, -1, 0, at.top + at.bottom) * glTransform);
        ID2D1Bitmap1* const drawn = frame ? frame : layer.frame.get();
        D2D1_RECT_F src;
        bool smooth = false;
        const D2D1_RECT_F* from = framePart(layer, drawn, src, &smooth);
        dc->DrawBitmap(drawn, &at, 1.0f, smooth ? D2D1_INTERPOLATION_MODE_LINEAR : D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, from, nullptr);
        dc->PopAxisAlignedClip();
        dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
    }
    dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    const HRESULT hr = dc->EndDraw();
    if (FAILED(hr)) {
        gpuFailed("ID2D1DeviceContext::EndDraw", hr, c.dev);
        return false;
    }
    return true;
}

/// A layer's frame drawn into `at` (the window's pixels, rows top first) of a texture whose rows are the bottom first (the
/// window host's target, or the swap chain's buffer), `height` pixels high, opaque, with the context's target set and drawing.
void drawFrameAt(ID2D1DeviceContext* dc, ID2D1Bitmap1* frame, const Box& at, int height, const D2D1_RECT_F* from = nullptr) {
    const float h = float(height);
    const D2D1_RECT_F to = D2D1::RectF(float(at.l), h - float(at.b), float(at.r), h - float(at.t));
    dc->SetTransform(glFramesTopFirst() ? Matrix3x2F(1, 0, 0, -1, 0, to.top + to.bottom) : Matrix3x2F::Identity());
    dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
    dc->DrawBitmap(frame, &to, 1.0f, from ? D2D1_INTERPOLATION_MODE_LINEAR : D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, from, nullptr);
    dc->SetTransform(Matrix3x2F::Identity());
}

/// With the composition's lock held: whether the views' picture, as present last showed it, is clear -- every pixel's
/// alpha 0 -- in `in`, so that nothing of theirs lies over a frame there. What is known for this picture and rectangle;
/// else false, and a look started: the part copied, on the graphics processor, into a bitmap the processor can read, and
/// read once its copy is done, at a later showing (nothing waits for it). One look a fifth of a second at the most, so a
/// window whose views change at every frame costs a copy and a read five times a second, and is composed as before.
bool viewsClearIn(const Box& in) {
    Composition& c = composition();
    if (c.clearVersion == c.viewsVersion && sameBox(c.clearRect, in)) return c.clear;
    if (!c.dev) return false;
    Composition::Probe& p = c.probe;
    Ref<ID3D11DeviceContext> context;
    c.dev->d3d->GetImmediateContext(context.put());
    GfxHost& host = GfxHost::shared();
    if (p.busy) {
#if MG_MOBILE_GRAPHICS && !defined(MG_WP81)
        HRESULT hr = S_OK;
        if (p.done) {
            host.lockDevice();
            hr = context->GetData(p.done.get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
            host.unlockDevice();
        }
        // (Not done: asked again at the next showing; after a second, read anyway, the map waiting for it.)
        if (hr == S_FALSE && ticksToMs(ticksNow() - p.started) < 1000.0) return false;
        p.busy = false;
        bool clear = false;
        D2D1_MAPPED_RECT mapped = {};
        if (SUCCEEDED(p.bitmap->Map(D2D1_MAP_OPTIONS_READ, &mapped))) {
#else
        host.lockDevice();
        const HRESULT hr = context->GetData(p.done.get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        host.unlockDevice();
        if (hr == S_FALSE && ticksToMs(ticksNow() - p.started) < 1000.0) return false;
        p.busy = false;
        if (hr != S_OK) {
            // Mapping a pending copy can block composition. Release both objects before trying again.
            p.bitmap.reset();
            p.done.reset();
            p.started = ticksNow();
            if (FAILED(hr)) gpuFailed("checking whether the views cover an OpenGL ES layer", hr, c.dev);
            return false;
        }
        bool clear = false;
        D2D1_MAPPED_RECT mapped = {};
        const HRESULT mappedResult = p.bitmap->Map(D2D1_MAP_OPTIONS_READ, &mapped);
        if (SUCCEEDED(mappedResult)) {
#endif
            clear = true;
            const int w = p.rect.width(), rows = p.rect.height();
            for (int y = 0; y < rows && clear; y++) {
                const uint32_t* row = reinterpret_cast<const uint32_t*>(mapped.bits + size_t(y) * mapped.pitch);
                uint32_t any = 0;
                for (int x = 0; x < w; x++) any |= row[x];
                if (any & 0xFF000000u) clear = false;
            }
            p.bitmap->Unmap();
#if !MG_MOBILE_GRAPHICS || defined(MG_WP81)
        } else {
            gpuFailed("reading whether the views cover an OpenGL ES layer", mappedResult, c.dev);
#endif
        }
#ifdef MG_WP81
        // Keep the answer, not a screen-sized readback for a static overlay.
        if (p.version == c.viewsVersion) p.bitmap.reset();
#endif
        c.clearVersion = p.version;
        c.clearRect = p.rect;
        c.clear = clear;
        if (c.clearVersion == c.viewsVersion && sameBox(c.clearRect, in)) return c.clear;
    }
    if (p.started && ticksToMs(ticksNow() - p.started) < 200.0) return false;
    D2D1_SIZE_U have = p.bitmap ? p.bitmap->GetPixelSize() : D2D1::SizeU(0, 0);
    if (!p.bitmap || int(have.width) != in.width() || int(have.height) != in.height()) {
        p.bitmap = gpuBitmap(c.dev, in.width(), in.height(), readableOptions);
        if (!p.bitmap) return false;
    }
#if MG_MOBILE_GRAPHICS && !defined(MG_WP81)
    const D2D1_POINT_2U origin = D2D1::Point2U(0, 0);
    const D2D1_RECT_U source = D2D1::RectU(UINT32(in.l), UINT32(in.t), UINT32(in.r), UINT32(in.b));
    if (FAILED(p.bitmap->CopyFromBitmap(&origin, c.views.get(), &source))) {
        p.bitmap.reset();
        return false;
    }
    if (!p.done) {
        D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
        if (FAILED(c.dev->d3d->CreateQuery(&query, p.done.put()))) p.done.reset();
    }
    if (p.done) {
        host.lockDevice();
        context->End(p.done.get());
        context->Flush();
        host.unlockDevice();
    }
#else
    if (!p.done) {
        D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
        const HRESULT hr = c.dev->d3d->CreateQuery(&query, p.done.put());
        if (FAILED(hr) || !p.done) {
            p.done.reset();
            p.started = ticksNow();
            if (FAILED(hr)) gpuFailed("creating the query for a copy of the views", hr, c.dev);
            return false;
        }
    }
    const D2D1_POINT_2U origin = D2D1::Point2U(0, 0);
    const D2D1_RECT_U source = D2D1::RectU(UINT32(in.l), UINT32(in.t), UINT32(in.r), UINT32(in.b));
    if (FAILED(p.bitmap->CopyFromBitmap(&origin, c.views.get(), &source))) {
        p.bitmap.reset();
        return false;
    }
    host.lockDevice();
    context->End(p.done.get());
    context->Flush();
    host.unlockDevice();
#endif
    p.busy = true;
    p.version = c.viewsVersion;
    p.rect = in;
    p.started = ticksNow();
    return false;
}

/// With the composition's lock held: the window shown with its one OpenGL ES frame put straight into the swap chain's back
/// buffer, without the composing: where a single layer has a frame, no video is under the views, and the
/// views have nothing over that frame -- the layer is over them and opaque, or they are clear where it is (viewsClearIn,
/// which a SurfaceView's hole is). The frame goes into its rectangle, scaled, and the views only into what of the window
/// the rectangle leaves (a navigation bar's strip); nothing is copied from the target afterwards. False: not now, and the
/// window is composed as ever. The flag gfx-window-copy (WindowHost: no back buffer is given) keeps the composing.
bool showStraight(const GfxHost::Window& window) {
    State& s = G();
    Composition& c = composition();
    if (!window.back || !window.showBack || !c.views || !c.videos.empty() || !c.dev) return false;
    Composition::Layer* only = nullptr;
    for (Composition::Layer& l : c.layers) {
        if (!l.frame || l.rect.empty()) continue;
        if (only) return false;
        only = &l;
    }
    if (!only || ((only->flags & MEGLER_GL_ABOVE) && (only->flags & MEGLER_GL_TRANSLUCENT))) return false;
    const Box all = boxOf(0, 0, c.width, c.height);
    Box in = only->rect;
    in.intersect(all);
    if (in.empty() || (!(only->flags & MEGLER_GL_ABOVE) && !viewsClearIn(in))) return false;
    int age = 0;
    ID3D11Texture2D* back = window.back(window.user, c.width, c.height, &age);
    if (!back) {
        releaseBack();
        return false;
    }
    bool fresh = false;
    Ref<ID2D1Bitmap1> onto = backBitmapFor(c.dev, back, &fresh);
    if (!onto) return false;
    if (!c.dc) {
        const HRESULT hr = c.dev->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, c.dc.put());
        if (FAILED(hr)) {
            gpuFailed("ID2D1Device::CreateDeviceContext", hr, c.dev);
            c.dc.reset();
            return false;
        }
    }
    ID2D1DeviceContext* dc = c.dc.get();
    dc->SetTarget(onto.get());
    dc->BeginDraw();
    // What of the window the frame leaves: the views there, turned over as the target has them.
    const Box around[4] = {boxOf(0, 0, c.width, in.t), boxOf(0, in.b, c.width, c.height), boxOf(0, in.t, in.l, in.b), boxOf(in.r, in.t, c.width, in.b)};
    dc->SetTransform(Matrix3x2F(1, 0, 0, -1, 0, float(c.height)));
    dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
    for (const Box& b : around) {
        if (b.empty()) continue;
        const D2D1_RECT_F rect = D2D1::RectF(float(b.l), float(b.t), float(b.r), float(b.b));
        dc->DrawBitmap(c.views.get(), &rect, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &rect, nullptr);
    }
    // (The frame is drawn at its whole rectangle and clipped to the window, as the composing scales it.)
    dc->SetTransform(Matrix3x2F::Identity());
    dc->PushAxisAlignedClip(D2D1::RectF(float(in.l), float(c.height - in.b), float(in.r), float(c.height - in.t)), D2D1_ANTIALIAS_MODE_ALIASED);
    D2D1_RECT_F src;
    drawFrameAt(dc, only->frame.get(), only->rect, c.height, framePart(*only, only->frame.get(), src));
    dc->PopAxisAlignedClip();
    dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    const HRESULT hr = dc->EndDraw();
    // (No context keeps the buffer as its target between pictures: resizing the swap chain's buffers wants every reference gone.)
    dc->SetTarget(nullptr);
    if (FAILED(hr)) {
        gpuFailed("ID2D1DeviceContext::EndDraw", hr, c.dev);
        return false;
    }
    s.windowDirect = true;
    c.pending = Box();
    if (!c.straight) {
        c.straight = true;
        if (c.turnsSaid++ < 20) say("the OpenGL ES frame (%dx%d at %d,%d) goes straight into the swap chain's buffer: nothing of the views over it, "
            "the window not composed (%llu shown straight, %llu composed before)",
            only->rect.width(), only->rect.height(), only->rect.l, only->rect.t, (unsigned long long)c.straightShown.load(), (unsigned long long)c.composedShown.load());
    }
    ++c.straightShown;
    window.showBack(window.user);
    return true;
}

#ifdef MG_WP81
// End the read immediately after composition, before the UI queues its
// copy and Present. A retained overlay can sample the same texture again.
// Mark every such read under the composition lock, even without a GL swap.
void fenceSamples(Composition& c) {
    Ref<ID3D11DeviceContext> context;
    GfxHost& host = GfxHost::shared();
    for (auto& layer : c.layers) {
        if (!layer.sampling) continue;
        if (!layer.sampled) {
            D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
            if (FAILED(c.dev->d3d->CreateQuery(&query, layer.sampled.put()))) continue;
        }
        if (!context) {
            c.dev->d3d->GetImmediateContext(context.put());
            host.lockDevice();
        }
        context->End(layer.sampled.get());
        layer.fenced = true;
    }
    if (context) {
        context->Flush();
        host.unlockDevice();
    }
}
#endif

/// With the composition's lock held: the window shown again, `part` of it
/// composed (all of it on a texture or a canvas not composed into before).
bool showComposed(Box part, bool fresh) {
    State& s = G();
    Composition& c = composition();
    GfxHost::Window window;
    {
        std::lock_guard<std::mutex> lock(s.windowMutex);
        window = s.window;
    }
    if (!window.target || !window.show || !c.views || !c.dev) return false;
#ifdef MG_WP81
    // Fall back to a fresh fence at handoff if composition fails.
    for (auto& layer : c.layers) layer.fenced = false;
    // Phone panels are upright. Draw the full picture using the phone
    // transform, including cropped games and any Android overlay. Never
    // depend on a flipped buffer containing an earlier frame.
    bool clearGame = false;
    if (window.phoneBack && window.phoneFlipped && c.videos.empty()) {
        const Box all = boxOf(0, 0, c.width, c.height);
        const Composition::Layer* game = nullptr;
        for (const auto& layer : c.layers) {
            if (!layer.frame || layer.rect.empty()) continue;
            if (game || (layer.flags & (MEGLER_GL_ABOVE | MEGLER_GL_TRANSLUCENT))) {
                game = nullptr;
                break;
            }
            game = &layer;
        }
        if (game) {
            // A status bar can leave a strip of views outside the game.
            // Always draw that strip on a new back buffer. Only skip the
            // overlay inside the layer for a verified clear view version.
            Box in = game->rect;
            in.intersect(all);
            clearGame = c.clear && c.clearVersion == c.viewsVersion && sameBox(c.clearRect, in);
            if (auto back = window.phoneBack(c.width, c.height)) {
                clearGame = !in.empty() && viewsClearIn(in);
                bool created = false;
                auto target = backBitmapFor(c.dev, back, &created);
                if (target && composeWindow(target.get(), all, window, clearGame)) {
                    c.dc->SetTarget(nullptr);
                    fenceSamples(c);
                    c.pending = Box();
                    s.windowDirect = true;
                    ++c.straightShown;
                    window.phoneFlipped();
                    return true;
                }
                if (c.dc) c.dc->SetTarget(nullptr);
            }
        }
    }
#endif
    if (showStraight(window)) return true;
    if (c.straight) {
        c.straight = false;
        if (c.turnsSaid++ < 20) say("the window with OpenGL ES frames is composed again (%s; %llu shown straight so far)",
            !c.videos.empty() ? "a video under the views" : c.clearVersion != c.viewsVersion ? "the views were drawn again" : "something lies over the frame",
            (unsigned long long)c.straightShown.load());
    }
    ++c.composedShown;
#if MG_MOBILE_GRAPHICS
    ID3D11Texture2D* texture = window.target(window.user, c.width, c.height);
    if (!texture) return false;
    bool newTexture = false;
    Ref<ID2D1Bitmap1> onto = windowBitmapFor(c.dev, texture, &newTexture);
#else
    Ref<ID3D11Texture2D> texture;
    texture.attach(window.target(window.user, c.width, c.height));
    if (!texture) return false;
    bool newTexture = false;
    Ref<ID2D1Bitmap1> onto = windowBitmapFor(c.dev, texture.get(), &newTexture);
#endif
    if (!onto) return false;
    // (Pictures that went straight into the swap chain's buffers are not in the target: it is composed whole.)
    if (s.windowDirect.exchange(false)) newTexture = true;
#ifdef MG_WP81
    if (window.phoneRefresh && window.phoneRefresh()) fresh = true;
#endif
    if (fresh || newTexture) {
        part.l = part.t = 0;
        part.r = c.width;
        part.b = c.height;
    }
    part.include(c.pending);
    c.pending = Box();
#ifdef MG_WP81
    if (!composeWindow(onto.get(), part, window, clearGame)) return false;
    fenceSamples(c);
#else
    if (!composeWindow(onto.get(), part, window)) return false;
#endif
#if MG_MOBILE_GRAPHICS
    window.show(window.user);
#else
    window.show(window.user, texture.get());
#endif
    return true;
}

/// Whether a frame handed over by `handle` at width x height is in the texture
/// opened for the last one, so that the copy made for that one takes it: the
/// same handle, and the same size. A texture's size never changes, so a frame
/// of another size under a handle opened before is in another texture, which
/// the handle names now; and CopyResource between textures that differ in size
/// or format does nothing at all, so a copy of the old size would keep the
/// frame before for good (issue #26 suspected it of a libGDX game whose
/// surface grew after its first frames). Opened again, its copy is made after
/// its own size and format. The handles Megler is given are ANGLE's
/// pbuffers', and a pbuffer has one size, so a surface of another size comes
/// with another handle (mg_java_gl.c makes a new pbuffer); this is the guard
/// for a handle given again.
bool sameTexture(void* had, int hadWidth, int hadHeight, void* handle, int width, int height) {
    return had == handle && hadWidth == width && hadHeight == height;
}

/// A texture opened by its shared handle for frames said to be width x height: said once in the log when it is of another
/// size, which the copy then follows (the frame is scaled to its place in any case).
void noteOtherSize(const char* what, const D3D11_TEXTURE2D_DESC& desc, int width, int height) {
    if (int(desc.Width) != width || int(desc.Height) != height)
        note("gl-size", "%s's frames said to be %dx%d come in a texture of %ux%u: the copies are of the texture's size (said once)", what, width, height,
             unsigned(desc.Width), unsigned(desc.Height));
}

/// megler_gfx_host.gl_content: the part of a layer's frames the app draws in, from the next frame on (framePart).
void glContent(void*, int layer, int width, int height) {
    if (layer < 0 || layer >= 8) return;
    guarded("gl_content", [&] {
        Composition& c = composition();
        std::lock_guard<std::mutex> lock(c.mutex);
        Composition::Layer& l = c.layers[layer];
        l.srcW = width > 0 && height > 0 ? width : 0;
        l.srcH = width > 0 && height > 0 ? height : 0;
    });
}

/// A frame of Mesa's ring drawn from its texture as it is: a bitmap over the texture, made once for its handle, is the layer's
/// frame, and nothing is copied or waited for -- the core's ring draws into it again only two frames later (the copy cost
/// the graphics processor, which is what holds the frames back, 2 MB read and written a frame at 960x540). False
/// where Direct2D cannot draw from it (a keyed mutex, no shader resource, a typeless or other format): the layer's frames are
/// copied from then on.
bool directFrame(const GpuDevice* d, Composition::Layer& l, void* handle) {
    State& s = G();
    for (auto& d : l.direct)
        if (d.first == handle) {
            l.frame = d.second;
            l.handle = handle;
            ++s.glFrames;
            return true;
        }
    Ref<ID3D11Texture2D> texture;
    HRESULT hr = d->d3d->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(texture.put()));
    D3D11_TEXTURE2D_DESC desc = {};
    if (SUCCEEDED(hr)) texture->GetDesc(&desc);
    const bool usable = SUCCEEDED(hr) &&
#ifdef MG_WP81
                        desc.Width == UINT(l.width) && desc.Height == UINT(l.height) && desc.SampleDesc.Count == 1 &&
#endif
                        !(desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) && (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) &&
                        (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
    Ref<ID2D1Bitmap1> bitmap;
    Ref<IDXGISurface> surface;
    if (usable) hr = texture->QueryInterface(__uuidof(IDXGISurface), reinterpret_cast<void**>(surface.put()));
    if (usable && SUCCEEDED(hr))
        hr = d->resource->CreateBitmapFromDxgiSurface(
            surface.get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f),
            bitmap.put());
    if (!usable || FAILED(hr) || !bitmap) {
        note("gl-direct", "an OpenGL ES frame cannot be drawn from the shared texture (format %u, bind 0x%X, misc 0x%X, 0x%08lX): copied, as before",
             unsigned(desc.Format), unsigned(desc.BindFlags), unsigned(desc.MiscFlags), static_cast<unsigned long>(hr));
        l.noDirect = true;
        return false;
    }
    // (A new surface's ring: the textures of the one before let go of once there are more than its three and the next's.)
    if (l.direct.size() >= 6) l.direct.erase(l.direct.begin(), l.direct.begin() + 3);
    l.direct.emplace_back(handle, bitmap);
    l.frame = bitmap;
    l.handle = handle;
    note("gl-direct-on", "OpenGL ES frames are drawn from shared textures directly (format %u, %ux%u): nothing copied", unsigned(desc.Format),
         unsigned(desc.Width), unsigned(desc.Height));
    ++s.glFrames;
    return true;
}

/// A layer's new frame (gl_frame, window_frame), in the texture `handle` names, of width x height as the core said: drawn from
/// that texture as it is where it is one of Mesa's ring that came again (directFrame), else -- ANGLE's, a texture new to the
/// layer, a translucent layer's (translucentFrame), the flag gl-copy-frames -- opened by its shared handle, once, or once for
/// each of a ring's textures, and copied into the layer's own (`copied`; `frame` draws whichever it is). The copy waited for
/// where nothing else orders it, a ring's at the layer's next frame (turnCopied); with the flag gl-copy-frames at once.
/// `copied`: the caller's query for the copies waited for at once. With the lock of whoever keeps `l`. False: it cannot be
/// (said in the log).
#if MG_MOBILE_GRAPHICS
bool takeFrame(const GpuDevice* d, Composition::Layer& l, void* handle, int width, int height, Ref<ID3D11Query>& copied) {
    State& s = G();
#else
bool takeFrame(const GpuDevice* d, Composition::Layer& l, void* handle, int width, int height, Ref<ID3D11Query>& copied, bool nativeRing) {
    State& s = G();
    const bool xbox = s.xboxSharedFrames;
#endif
    // Mesa's ring: its textures drawn from as they are (directFrame). A handle counts as the ring's once it has come before
    // and another came between: a texture drawn into again at once (one surface's only texture, a new surface's first frame)
    // never does, and is copied as ever. ANGLE's textures, and a translucent layer's (translucentFrame), are copied.
    const bool turned = l.last && l.last != handle && std::find(l.seen.begin(), l.seen.end(), handle) != l.seen.end();
    if (std::find(l.seen.begin(), l.seen.end(), handle) == l.seen.end()) {
        if (l.seen.size() >= 8) l.seen.erase(l.seen.begin());
        l.seen.push_back(handle);
    }
    l.last = handle;
#if MG_MOBILE_GRAPHICS
#ifdef MG_WP81
    // A retained view may have redrawn since the last swap. Finish all
    // reads of the outgoing texture before ANGLE reuses it. The frame
    // lock excludes another composition until its replacement is bound.
    if (l.sampling) {
        Ref<ID3D11DeviceContext> context;
        d->d3d->GetImmediateContext(context.put());
        GfxHost& host = GfxHost::shared();
        ID3D11Query* done = l.fenced ? l.sampled.get() : copied.get();
        if (!done) return false;
        if (!l.fenced) {
            host.lockDevice();
            context->End(done);
            context->Flush();
            host.unlockDevice();
        }
        const auto start = ticksNow();
        // End was explicitly flushed. Allow one driver progress flush
        // on the second probe, then only check the query's completion.
        unsigned probe = 0;
        for (;;) {
            host.lockDevice();
            UINT flags = probe++ == 1 ? 0 : D3D11_ASYNC_GETDATA_DONOTFLUSH;
            HRESULT status = context->GetData(done, nullptr, 0, flags);
            host.unlockDevice();
            if (status == S_OK) break;
            const double elapsed = ticksToMs(ticksNow() - start);
            if (status != S_FALSE || elapsed > 500) {
                if (FAILED(status)) gpuFailed("shared texture read query", status, d);
                return false;
            }
            if (elapsed < 0.25) SwitchToThread();
            else Sleep(1);
        }
        l.fenced = false;
        l.sampling = false;
        // The last direct handle need not match the cached copy source.
        // Force selection of a fresh source if we go back to copying.
        l.handle = nullptr;
    }
    const bool direct = copied && mg_wp81_ring_frame(handle) && !l.mutex;
#else
    const bool direct = glFramesTopFirst();
#endif
    if (turned && direct && !glCopyFrames() && !l.noDirect && !(l.flags & MEGLER_GL_TRANSLUCENT) && l.width == width &&
#else
    if (!xbox && turned && glFramesTopFirst() && !glCopyFrames() && !l.noDirect && !(l.flags & MEGLER_GL_TRANSLUCENT) && l.width == width &&
#endif
        l.height == height && directFrame(d, l, handle)) {
#ifdef MG_WP81
        l.sampling = true;
#endif
        // (A copy of the ring's before this one, not waited for yet: waited for now, before the core draws into its texture.)
        if (l.turnPending) {
            Ref<ID3D11DeviceContext> context;
            d->d3d->GetImmediateContext(context.put());
            const uint64_t from = ticksNow();
            GfxHost& host = GfxHost::shared();
            ID3D11Query* const before = l.turnCopied[l.turnNext ^ 1].get();
            while (before) {
                host.lockDevice();
#if MG_MOBILE_GRAPHICS
                const HRESULT hr = context->GetData(before, nullptr, 0, 0);
#else
                const HRESULT hr = context->GetData(before, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
#endif
                host.unlockDevice();
                if (hr != S_FALSE || ticksToMs(ticksNow() - from) > 500.0) break;
                SwitchToThread();
            }
            l.turnPending = false;
        }
        return true;
    }
    // Whether this frame's texture is one of the surface's that came before and comes again, in turn (the core's ring):
    // only then is its copy not waited for. A texture new to the layer is waited for as ever -- ANGLE's of a surface made
    // again at the same size among them, which ANGLE's device draws into again as soon as this returns.
    bool inTurn = false;
    if (l.handle != handle && l.shared && l.copied && l.copy && l.width == width && l.height == height) {
        // Another of the same surface's textures, in turn: the one opened before, or opened now if it is of the same size.
        Ref<ID3D11Texture2D> other;
        for (auto& o : l.opened)
            if (o.first == handle) other = o.second;
#if MG_MOBILE_GRAPHICS
        inTurn = bool(other);
#else
        inTurn = bool(other) && !xbox;
#endif
        if (!other) {
            D3D11_TEXTURE2D_DESC have = {}, desc = {};
            l.copy->GetDesc(&have);
            if (SUCCEEDED(d->d3d->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(other.put())))) {
                other->GetDesc(&desc);
                // (Of the copy's format too, a typeless one taken as the copy was made of it: CopyResource between formats
                // does nothing.)
                if (desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                if (desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                if (desc.Width != have.Width || desc.Height != have.Height || desc.Format != have.Format ||
                    (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) || l.mutex || l.opened.size() >= 4)
                    other.reset();
                else
                    l.opened.emplace_back(handle, other);
            }
        }
        if (other) {
            l.shared = other;
            l.handle = handle;
        }
    }
    if (!sameTexture(l.handle, l.width, l.height, handle, width, height) || !l.shared || !l.copied) {
        Composition::reset(l);
        HRESULT hr = d->d3d->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(l.shared.put()));
        if (FAILED(hr)) {
            note("gl-shared", "an OpenGL ES surface's texture could not be opened by its shared handle (0x%08lX): the core composes the window",
                 static_cast<unsigned long>(hr));
            Composition::reset(l);
            return false;
        }
        D3D11_TEXTURE2D_DESC desc = {};
        l.shared->GetDesc(&desc);
        noteOtherSize("an OpenGL ES surface", desc, width, height);
#if MG_MOBILE_GRAPHICS
        if (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)
            l.shared->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(l.mutex.put()));
#else
        if (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) {
            hr = l.shared->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(l.mutex.put()));
            if (FAILED(hr)) {
                gpuFailed("querying an OpenGL ES texture's keyed mutex", hr, d);
                Composition::reset(l);
                return false;
            }
        }
#endif
        // (A texture made typeless, to be seen in more than one format, is copied into one of the format it is drawn in.)
        if (desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;
        hr = d->d3d->CreateTexture2D(&desc, nullptr, l.copy.put());
        Ref<IDXGISurface> surface;
        if (SUCCEEDED(hr)) hr = l.copy->QueryInterface(__uuidof(IDXGISurface), reinterpret_cast<void**>(surface.put()));
        if (SUCCEEDED(hr))
            hr = d->resource->CreateBitmapFromDxgiSurface(
                surface.get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f),
                l.copied.put());
        if (FAILED(hr)) {
            note("gl-frame", "an OpenGL ES frame of format %u cannot be drawn here (0x%08lX): the core composes the window", unsigned(desc.Format),
                 static_cast<unsigned long>(hr));
            Composition::reset(l);
            return false;
        }
        l.handle = handle;
        l.width = width;
        l.height = height;
        l.opened.emplace_back(handle, l.shared);
    }
#if MG_MOBILE_GRAPHICS
    if (!copied) {
        D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
        if (FAILED(d->d3d->CreateQuery(&query, copied.put()))) copied.reset();
    }
    // The query that ends this copy: the caller's (the composition's, the native window's), waited for below; for a texture
    // of the ring in turn, the layer's own of the two in turn, waited for at its next frame. (Without one to be had, waited
    // for at once as any other.)
    ID3D11Query* ending = copied.get();
#else
    // Java can resume drawing into the same texture on return. Without a mutex, a
    // timed-out copy would still be reading it. The native ring can retire that texture.
    if (xbox && !l.mutex && !nativeRing) {
        note("gl-xbox-share", "an Xbox OpenGL ES layer uses readback because its texture has no keyed mutex");
        return false;
    }
    if (!copied && !l.mutex) {
        D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
        if (FAILED(d->d3d->CreateQuery(&query, copied.put()))) copied.reset();
    }
    // The query that ends this copy: the caller's (the composition's, the native window's), waited for below; for a texture
    // of the ring in turn, the layer's own of the two in turn, waited for at its next frame. (Without one to be had, waited
    // for at once as any other.)
    ID3D11Query* ending = l.mutex ? nullptr : copied.get();
#endif
    if (inTurn) {
        Ref<ID3D11Query>& q = l.turnCopied[l.turnNext];
        if (!q) {
            D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
            if (FAILED(d->d3d->CreateQuery(&query, q.put()))) q.reset();
        }
        if (q) ending = q.get();
        else inTurn = false;
    }
#if MG_MOBILE_GRAPHICS
    Ref<ID3D11DeviceContext> context;
    d->d3d->GetImmediateContext(context.put());
    const uint64_t from = ticksNow();
    GfxHost& host = GfxHost::shared();
    host.lockDevice();
    if (l.mutex) {
        // (Half a second at the most: the core has released it before calling, so it is there at once.)
        const HRESULT got = l.mutex->AcquireSync(0, 500);
        if (got != S_OK) {
            host.unlockDevice();
            note("gl-mutex", "an OpenGL ES surface's keyed mutex was not to be had (0x%08lX): its frame is not taken", static_cast<unsigned long>(got));
            return false;
        }
    }
    context->CopyResource(l.copy.get(), l.shared.get());
    if (ending) context->End(ending);
    if (l.mutex) l.mutex->ReleaseSync(0);
    context->Flush();
    host.unlockDevice();
    // A query waited for, half a second at the most; whether it was done when first asked.
    const auto wait = [&](ID3D11Query* query) {
        bool first = true, done = false;
        while (query) {
            host.lockDevice();
            const HRESULT hr = context->GetData(query, nullptr, 0, 0);
            host.unlockDevice();
            if (hr != S_FALSE) {
                done = first;
                break;
            }
            first = false;
            if (ticksToMs(ticksNow() - from) > 500.0) {
                note("gl-wait", "a copy of an OpenGL ES frame was not done after half a second: not waited for any longer (said once)");
                break;
            }
            SwitchToThread();
        }
        return done;
#else
    if (xbox && !l.mutex && !ending) {
        note("gl-xbox-query", "an Xbox OpenGL ES frame uses readback because no copy query could be created");
        return false;
    }
    Ref<ID3D11DeviceContext> context;
    d->d3d->GetImmediateContext(context.put());
    const uint64_t from = ticksNow();
    GfxHost& host = GfxHost::shared();
    // Direct2D only draws from l.copy. Wait for ownership of l.shared before locking the drawing device.
    if (l.mutex) {
        const HRESULT got = l.mutex->AcquireSync(0, 500);
        if (got != S_OK) {
            note("gl-mutex", "an OpenGL ES surface's keyed mutex was not to be had (0x%08lX): its frame is not taken", static_cast<unsigned long>(got));
            // An abandoned mutex invalidates the resource. A timeout leaves the previous copy valid.
            if (got == WAIT_ABANDONED) Composition::reset(l);
            if (FAILED(got)) gpuFailed("acquiring an OpenGL ES texture's keyed mutex", got, d);
            return false;
        }
    }
    host.lockDevice();
    context->CopyResource(l.copy.get(), l.shared.get());
    if (ending) context->End(ending);
    context->Flush();
    const HRESULT released = l.mutex ? l.mutex->ReleaseSync(0) : S_OK;
    host.unlockDevice();
    if (released != S_OK) {
        // The queued copy may already have overwritten the bitmap another present would draw.
        Composition::reset(l);
        gpuFailed("releasing an OpenGL ES texture's keyed mutex", released, d);
        return false;
    }
    // Poll without keeping the device locked between attempts.
    const auto wait = [&](ID3D11Query* query, bool* immediate = nullptr) {
        if (immediate) *immediate = true;
        while (query) {
            host.lockDevice();
            const HRESULT hr = context->GetData(query, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
            host.unlockDevice();
            if (hr == S_OK) return true;
            if (hr != S_FALSE) {
                gpuFailed("checking an OpenGL ES frame copy", hr, d);
                return false;
            }
            if (immediate) *immediate = false;
            if (ticksToMs(ticksNow() - from) > 500.0) {
                note("gl-wait", "a copy of an OpenGL ES frame was not done after half a second: not waited for any longer (said once)");
                break;
            }
            SwitchToThread();
        }
        return false;
#endif
    };
    // Without a mutex, the copy waited for: ANGLE's device may draw into its texture as soon as this returns. Not for a
    // texture of the core's ring that came again (inTurn), drawn into again only one frame from now; but the copy out of
    // the ring's texture of the frame before, which the core makes the one its GL thread draws into next as this returns
    // (ring_frame). Mesa's device and this one share no keyed mutex nor fence, and a copy queued behind this device's busy
    // context -- the graphics processor not done with the picture before at most of the HP Elite x3's showings -- could
    // read a texture Mesa was already drawing the next frame into. Done by then as a rule, when the wait costs nothing; how
    // often it was not, the gfx line says (glTurnLate).
#if MG_MOBILE_GRAPHICS
    if (!l.mutex && (!inTurn || glCopyFrames())) wait(ending);
    if (l.turnPending) {
        // (After a copy waited for at once, the one before it on the same context is done too.)
        if (inTurn) {
            ++s.glTurnWaited;
            if (!wait(l.turnCopied[l.turnNext ^ 1].get())) ++s.glTurnLate;
#else
    if (!l.mutex && (!inTurn || glCopyFrames()) && !wait(ending) && xbox) {
        // The queued copy can still overwrite the layer's published bitmap. Drop it and its event query.
        Composition::reset(l);
        copied.reset();
        return false;
    }
    if (l.turnPending) {
        // (After a copy waited for at once, the one before it on the same context is done too.)
        if (inTurn) {
            ++s.glTurnWaited;
            bool immediate;
            if (!wait(l.turnCopied[l.turnNext ^ 1].get(), &immediate) || !immediate) ++s.glTurnLate;
#endif
        }
        l.turnPending = false;
    }
    if (inTurn) {
        l.turnPending = true;
        l.turnNext ^= 1;
    }
    s.glWaitTicks += ticksNow() - from;
    ++s.glFrames;
    l.frame = l.copied;
    return true;
}

/// An OpenGL ES frame handed over while the device is lost (gl_frame, window_frame): dropped, and said to be taken, so that
/// the core goes on handing them here -- refused once, it composes the window itself for good, the frames read back --
/// until a new device is made ("A lost device"). Refused once the device is given up on: the core's way is the one then.
bool lostFrame() {
    if (G().gaveUp.load()) return false;
    note("gl-lost", "OpenGL ES frames that come while the graphics processor's device is lost are dropped until a new device is made (said once)");
    return true;
}

/// megler_gfx_host.gl_frame: a GL view's new frame, in ANGLE's texture of its
/// surface, opened here by its shared handle and copied into a texture of
/// the layer's own. The copy is waited for (an event query: this is the GL
/// thread, which may wait; ANGLE draws the next frame into the same texture
/// when this returns); then the layer's rectangle is composed again, when
/// the views have been shown and it has one. Where ANGLE shares the texture
/// with a keyed mutex (gecko-w10m's ANGLE shares every pbuffer so), the copy
/// is made holding it: the core lets go of it on ANGLE's side for the call,
/// and Direct3D drops a copy made without it (the frame was then nothing).
/// The mutex also orders the two devices' work: ANGLE's device takes it
/// back before it draws the next frame, which therefore lands after this
/// copy on the graphics processor; so the copy is not waited for then (nor
/// has the core finished the frame: it only flushed it).
/// A frame of a texture that comes again in turn (the core's ring of Mesa's
/// textures, which have no mutex) has its copy waited for at the layer's next
/// frame instead, before the core lets the app draw into that texture again --
/// where it is copied at all: on Mesa such a texture is drawn from as it is,
/// nothing copied (takeFrame, directFrame; the flag gl-copy-frames copies it).
/// The first frame may come before any view has been drawn: Direct2D and the
/// graphics processor are started for it then, as for a canvas (refused, the
/// core composes the window for good, the frames read back).
bool glFrame(void*, int layer, void* handle, int width, int height) {
    State& s = G();
    if (layer < 0 || layer >= 8 || !handle || width <= 0 || height <= 0 || !started() || !s.gpu) return false;
    if (gpuGone()) return lostFrame();
    bool taken = false;
    guarded("gl_frame", [&] {
        Composition& c = composition();
        std::lock_guard<std::mutex> lock(c.mutex);
        if (!compositionOn(c, gpuDev())) {
            taken = gpuGone() && lostFrame();
            return;
        }
        c.layered = true;
        Composition::Layer& l = c.layers[layer];
#if MG_MOBILE_GRAPHICS
        if (!takeFrame(c.dev, l, handle, width, height, c.copied)) return;
#else
        if (!takeFrame(c.dev, l, handle, width, height, c.copied, false)) return;
#endif
        taken = true;
        if (c.haveViews && !l.rect.empty()) {
            Box part = l.rect;
#ifdef MG_WP81
            // A failed draw must fall back on this swap, even if the
            // shared handle opened successfully.
            taken = showComposed(part, false);
#else
            showComposed(part, false);
#endif
        }
    });
    return taken;
}

/// megler_gfx_host.window_frame: a frame of a window that is native code's OpenGL ES surface alone (a NativeActivity's, on
/// Mesa), in the shared texture of one of the core's pbuffers, which take turns. Copied out as a layer's frame is
/// (takeFrame: Mesa's texture is R8G8B8A8, the swap chain's buffers B8G8R8A8, so it is drawn, not copied, into them), and
/// drawn, scaled to the whole window and turned over as the window host has its pictures, into the swap chain's back buffer
/// -- or, before there is one of this size (the first frame, which makes the swap chain), into the window host's target --
#if MG_MOBILE_GRAPHICS
/// and shown. Nothing read back, nothing waited for but the copy where no ring orders it. False: the core reads its frames
/// back and hands them to present_pixels, as without this.
#else
/// and shown. On Xbox the copy must complete before the frame is accepted. False: the core reads its frames back and
/// hands them to present_pixels.
#endif
bool windowFrame(void*, void* handle, int width, int height) {
    State& s = G();
    if (!handle || width <= 0 || height <= 0 || !started() || !s.gpu) return false;
    if (gpuGone()) return lostFrame();
    bool shown = false;
    guarded("window_frame", [&] {
        NativeWindow& n = nativeWindow();
        std::lock_guard<std::mutex> lock(n.mutex);
        if (!nativeWindowOn(n, gpuDev())) {
            shown = gpuGone() && lostFrame();
            return;
        }
        const GpuDevice* const d = n.dev;
        GfxHost::Window window;
        {
            std::lock_guard<std::mutex> windowLock(s.windowMutex);
            window = s.window;
        }
        if (!window.target || !window.show) return;
        s.presentThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        const uint64_t from = ticksNow();
#if MG_MOBILE_GRAPHICS
        if (!takeFrame(d, n.layer, handle, width, height, n.copied)) return;
        int age = 0;
        ID3D11Texture2D* back = window.back && window.showBack ? window.back(window.user, width, height, &age) : nullptr;
        if (!back) releaseBack();
        bool fresh = false;
        Ref<ID2D1Bitmap1> onto;
        if (back) {
            onto = backBitmapFor(d, back, &fresh);
        } else {
            ID3D11Texture2D* texture = window.target(window.user, width, height);
            if (!texture) return;
            onto = windowBitmapFor(d, texture, &fresh);
#else
        if (!takeFrame(d, n.layer, handle, width, height, n.copied, true)) return;
        int age = 0;
        ID3D11Texture2D* back = window.back && window.showBack ? window.back(window.user, width, height, &age) : nullptr;
        if (!back) releaseBack();
        bool fresh = false;
        Ref<ID3D11Texture2D> texture;
        Ref<ID2D1Bitmap1> onto;
        if (back) {
            onto = backBitmapFor(d, back, &fresh);
        } else {
            texture.attach(window.target(window.user, width, height));
            if (!texture) return;
            onto = windowBitmapFor(d, texture.get(), &fresh);
#endif
        }
        if (!onto || !gpuCurrent(d)) return;
        if (!n.dc) {
            const HRESULT hr = d->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, n.dc.put());
            if (FAILED(hr)) {
                gpuFailed("ID2D1Device::CreateDeviceContext", hr, d);
                n.dc.reset();
                return;
            }
        }
        ID2D1DeviceContext* dc = n.dc.get();
        dc->SetTarget(onto.get());
        dc->BeginDraw();
        D2D1_RECT_F src;
        drawFrameAt(dc, n.layer.frame.get(), boxOf(0, 0, width, height), height, framePart(n.layer, n.layer.frame.get(), src));
        dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
        const HRESULT hr = dc->EndDraw();
        dc->SetTarget(nullptr);
        if (FAILED(hr)) {
            gpuFailed("ID2D1DeviceContext::EndDraw", hr, d);
            return;
        }
        if (n.frames++ == 0)
            say("a %dx%d window of native code's OpenGL ES is shown from its shared textures (window_frame): nothing read back", width, height);
        if (back) {
            if (n.straight++ == 0) say("its frames go straight into the swap chain's buffers");
            s.windowDirect = true;
            window.showBack(window.user);
        } else {
#if MG_MOBILE_GRAPHICS
            window.show(window.user);
#else
            window.show(window.user, texture.get());
#endif
        }
        ++s.shown;
        s.showTicks += ticksNow() - from;
        shown = true;
    });
    return shown;
}

// MARK: Pictures kept on the graphics processor for views to draw (megler_gfx_host.texture_frame, draw_texture)


/// megler_gfx_host.texture_frame: the id's new frame, in ANGLE's texture, opened here by its shared handle and copied into the
/// id's own (holding the keyed mutex the core let go of for the call, as gl_frame does; without one, the copy waited for);
/// a NULL handle: the id let go. False: the frame is read back by the core instead.
bool textureFrame(void*, int id, void* handle, int width, int height) {
    State& s = G();
    KeptTextures& k = keptTextures();
    if (!handle) {
        {
            std::lock_guard<std::mutex> lock(k.mutex);
            k.byId.erase(id);
        }
        forgetVideo(id);
        return true;
    }
    if (id <= 0 || width <= 0 || height <= 0 || !started() || !s.gpu || gpuGone()) return false;
    bool taken = false;
    guarded("texture_frame", [&] {
        std::lock_guard<std::mutex> lock(k.mutex);
        if (!keptOn(k, gpuDev())) return;
        const GpuDevice* const d = k.dev;
        KeptTextures::Texture& t = k.byId[id];
        if (!sameTexture(t.handle, t.width, t.height, handle, width, height) || !t.shared || !t.frame || t.topFirst) {
            t = KeptTextures::Texture{};
            HRESULT hr = d->d3d->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(t.shared.put()));
            if (FAILED(hr)) {
                note("texture-shared", "a TextureView's OpenGL ES texture could not be opened by its shared handle (0x%08lX): its frames are read back",
                     static_cast<unsigned long>(hr));
                k.byId.erase(id);
                return;
            }
            D3D11_TEXTURE2D_DESC desc = {};
            t.shared->GetDesc(&desc);
            noteOtherSize("a TextureView", desc, width, height);
#if MG_MOBILE_GRAPHICS
            if (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)
                t.shared->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(t.mutex.put()));
#else
            if (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) {
                hr = t.shared->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(t.mutex.put()));
                if (FAILED(hr)) {
                    gpuFailed("querying a TextureView's keyed mutex", hr, d);
                    k.byId.erase(id);
                    return;
                }
            }
            if (s.xboxSharedFrames && !t.mutex) {
                note("texture-xbox-share", "an Xbox TextureView uses readback because its texture has no keyed mutex");
                k.byId.erase(id);
                return;
            }
#endif
            if (desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            if (desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = 0;
            desc.MiscFlags = 0;
            hr = d->d3d->CreateTexture2D(&desc, nullptr, t.copy.put());
            Ref<IDXGISurface> surface;
            if (SUCCEEDED(hr)) hr = t.copy->QueryInterface(__uuidof(IDXGISurface), reinterpret_cast<void**>(surface.put()));
            if (SUCCEEDED(hr))
                hr = d->resource->CreateBitmapFromDxgiSurface(
                    surface.get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f),
                    t.frame.put());
            if (FAILED(hr)) {
                note("texture-frame", "a TextureView's OpenGL ES frame of format %u cannot be drawn here (0x%08lX): its frames are read back",
                     unsigned(desc.Format), static_cast<unsigned long>(hr));
                k.byId.erase(id);
                return;
            }
            t.handle = handle;
            t.width = width;
            t.height = height;
        }
        if (!t.mutex && !k.copied) {
            D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
            if (FAILED(d->d3d->CreateQuery(&query, k.copied.put()))) k.copied.reset();
        }
        Ref<ID3D11DeviceContext> context;
        d->d3d->GetImmediateContext(context.put());
        GfxHost& host = GfxHost::shared();
        const uint64_t from = ticksNow();
#if MG_MOBILE_GRAPHICS
        host.lockDevice();
        if (t.mutex) {
            const HRESULT got = t.mutex->AcquireSync(0, 500);
            if (got != S_OK) {
                host.unlockDevice();
                note("texture-mutex", "a TextureView's OpenGL ES texture's keyed mutex was not to be had (0x%08lX): its frame is not taken",
                     static_cast<unsigned long>(got));
                return;
            }
        }
        context->CopyResource(t.copy.get(), t.shared.get());
        if (!t.mutex && k.copied) context->End(k.copied.get());
        if (t.mutex) t.mutex->ReleaseSync(0);
        context->Flush();
        host.unlockDevice();
        // Without a mutex, the copy waited for, half a second at the most: ANGLE may draw into its texture as soon as this returns.
        while (!t.mutex && k.copied) {
            host.lockDevice();
            const HRESULT hr = context->GetData(k.copied.get(), nullptr, 0, 0);
#else
        // Direct2D only draws from t.copy. Wait for ownership of t.shared before locking the drawing device.
        if (t.mutex) {
            const HRESULT got = t.mutex->AcquireSync(0, 500);
            if (got != S_OK) {
                note("texture-mutex", "a TextureView's OpenGL ES texture's keyed mutex was not to be had (0x%08lX): its frame is not taken",
                     static_cast<unsigned long>(got));
                if (got == WAIT_ABANDONED) k.byId.erase(id);
                if (FAILED(got)) gpuFailed("acquiring a TextureView's keyed mutex", got, d);
                return;
            }
        }
        host.lockDevice();
        context->CopyResource(t.copy.get(), t.shared.get());
        if (!t.mutex && k.copied) context->End(k.copied.get());
        context->Flush();
        const HRESULT released = t.mutex ? t.mutex->ReleaseSync(0) : S_OK;
        host.unlockDevice();
        if (released != S_OK) {
            // A later draw must not use the bitmap that this failed handoff just wrote to.
            k.byId.erase(id);
            gpuFailed("releasing a TextureView's keyed mutex", released, d);
            return;
        }
        // Without a mutex, the copy waited for, half a second at the most: ANGLE may draw into its texture as soon as this returns.
        while (!t.mutex && k.copied) {
            host.lockDevice();
            const HRESULT hr = context->GetData(k.copied.get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
#endif
            host.unlockDevice();
            if (hr != S_FALSE || ticksToMs(ticksNow() - from) > 500.0) break;
            SwitchToThread();
        }
        t.have = true;
        taken = true;
    });
    return taken;
}

/// megler_gfx_host.draw_texture: the id's last frame drawn into the canvas, into (l, t, r, b) under its matrix and clip, the
/// right way up (its rows are bottom first; top first for a video's and for Mesa's), smoothly, at `alpha`. On a canvas drawn
/// in memory nothing is drawn (said once).
void drawTexture(void*, void* canvas, int id, float l, float t, float r, float b, int alpha) {
    Canvas* cv = canvasOf(canvas);
    if (!cv || id <= 0 || !sane(l, t, r, b) || !(r > l) || !(b > t)) return;
    guarded("draw_texture", [&] {
        Ref<ID2D1Bitmap1> frame;
        bool topFirst = false;
        int frameWidth = 0, frameHeight = 0; // an OpenGL ES frame's size as the core said it (glFramePart), not a video's
        {
            KeptTextures& k = keptTextures();
            std::lock_guard<std::mutex> lock(k.mutex);
            const auto found = k.byId.find(id);
            // (Only what is kept on the device the canvas draws with: one lost and replaced has nothing for the other's contexts.)
            if (found != k.byId.end() && found->second.have && (!cv->gc || k.dev == cv->gc->dev)) {
                frame = found->second.frame;
                topFirst = found->second.topFirst;
                if (!topFirst) {
                    frameWidth = found->second.width;
                    frameHeight = found->second.height;
                }
            }
        }
        if (!frame) return;
        Surface* target = cv->target();
        if (!target || cv->clip().box.empty()) return;
        if (!target->gc) {
            note("texture-memory", "a TextureView's frame on the graphics processor is not drawn on a canvas drawn in memory (said once)");
            return;
        }
        if (!target->begin()) return;
        State& s = G();
        const Matrix3x2F& m = cv->matrix;
        bool windowCanvas = false;
        {
            std::lock_guard<std::mutex> lock(s.windowMutex);
            windowCanvas = s.windowCanvas == cv->serial && s.window.target;
        }
        // A video's picture drawn upright and whole onto the window's own canvas (not into a layer of it, no shape of a clip,
        // no turn): the window is composed of the picture and the views over it, as of an OpenGL ES view's frames, and here
        // the views get a hole where it shows. A new picture then needs the views neither drawn again nor shown from them,
        // only the composition (GfxHost::showVideoFrame), as a SurfaceView's surface on Android or a video's layer in
        // Chromium. Its place is taken as the list is drawn, so it follows the view through a scroll that only moves it; it is
        // the window's once this drawing of the views is shown (present), whose hole it is.
        const bool straight = m._12 == 0.0f && m._21 == 0.0f && m._11 > 0.0f && m._22 > 0.0f;
        if (topFirst && alpha >= 255 && s.videoUnder && windowCanvas && target == &cv->base && !cv->clip().g && straight) {
            Composition::Video v;
            v.id = id;
            v.rect.l = int(std::lround(l * m._11 + m._31));
            v.rect.t = int(std::lround(t * m._22 + m._32));
            v.rect.r = int(std::lround(r * m._11 + m._31));
            v.rect.b = int(std::lround(b * m._22 + m._32));
            v.clip = v.rect;
            v.clip.intersect(cv->clip().box);
            v.clip.intersect(target->bounds());
            if (v.clip.empty()) return;
            target->wipe(v.clip, D2D1::ColorF(0, 0, 0, 0));
            target->setMatrix(cv->matrix);
            Composition& c = composition();
            std::lock_guard<std::mutex> lock(c.mutex);
            c.layered = true;
            // Taken for this drawing; present makes it the window's (takePlaces). Drawn twice in it, the place keeps what both
            // left open where they are the same; else the later one's. Either way it is over what the views drew before it.
            v.order = ++c.videoOrder;
            bool known = false;
            for (Composition::Video& w : c.placing) {
                if (w.id != id) continue;
                if (w.rect.l == v.rect.l && w.rect.t == v.rect.t && w.rect.r == v.rect.r && w.rect.b == v.rect.b) v.clip.include(w.clip);
                w = v;
                known = true;
            }
            if (!known) c.placing.push_back(v);
            ++s.videoCount[State::videoPlaced];
            return;
        }
        // Drawn among the views. On the window's canvas the video is no longer under them once this drawing is shown: present
        // gives up a video the drawing did not place where it drew. Not before, as the views shown until then have its hole.
        // On another canvas nothing of the window changes: a bitmap an app draws a view into (a snapshot for an animation,
        // TextureView.getBitmap's) while the view itself draws the video under the window's views. That drawing once took
        // the video from under them at once, and the window composed before its view drew it again showed the hole empty.
        if (topFirst)
            ++s.videoCount[!s.videoUnder ? State::videoAmongFlag : !windowCanvas ? State::videoAmongOther : target != &cv->base ? State::videoAmongLayer
                           : alpha < 255 ? State::videoAmongAlpha : cv->clip().g ? State::videoAmongShape : State::videoAmongTurned];
        target->useClip(cv->clip());
        // An OpenGL ES picture is turned over, its rows bottom first -- but Mesa's, whose rows come top first as a video's do
        // (glFramesTopFirst): a TextureView's frames and the WebView's pages of an app set to Mesa.
        const bool upright = topFirst || glFramesTopFirst();
        const Matrix3x2F turned = upright ? cv->matrix : Matrix3x2F::Scale(1.0f, -1.0f, D2D1::Point2F(0.0f, (t + b) / 2.0f)) * cv->matrix;
        target->setMatrix(turned);
        target->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        const D2D1_RECT_F onto = D2D1::RectF(l, t, r, b);
        D2D1_RECT_F framePart;
        target->rt->DrawBitmap(frame.get(), &onto, float(std::max(0, std::min(255, alpha))) / 255.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                               glFramePart(frame.get(), frameWidth, frameHeight, framePart));
        target->setMatrix(cv->matrix);
        Ink ink;
        ink.kind = Ink::rectangle;
        ink.box = onto;
        ink.l = l;
        ink.t = t;
        ink.r = r;
        ink.b = b;
        ink.smooth = true;
        Box drawn = inkCover(ink, cv->matrix);
        drawn.intersect(cv->clip().box);
        target->drew(drawn);
        ++G().direct;
    });
}

/// megler_gfx_host.gl_place: where a layer's frames go, and how (MEGLER_GL_*:
/// under the views or over them, opaque or translucent); nowhere, and its
/// frame dropped, for width 0. What it covered and covers now is composed
/// again at the next showing.
void glPlace(void*, int layer, int x, int y, int width, int height, int flags) {
    if (layer < 0 || layer >= 8) return;
    guarded("gl_place", [&] {
        Composition& c = composition();
        std::lock_guard<std::mutex> lock(c.mutex);
        c.layered = true;
        Composition::Layer& l = c.layers[layer];
        c.pending.include(l.rect);
        if (width > 0 && height > 0) {
            l.rect.l = x;
            l.rect.t = y;
            l.rect.r = x + width;
            l.rect.b = y + height;
            l.flags = flags;
            c.pending.include(l.rect);
        } else {
            l = Composition::Layer();
        }
    });
}

/// megler_gfx_host.present: the canvas's picture on the graphics processor,
/// the part that changed, drawn into the window host's texture -- bottom row
/// first, as the panel shows it flipped, and copied as it is, alpha and all,
/// as present_pixels takes the memory -- and shown. No read-back and no
/// wait: the processor is handed the copy and the frame as it is handed the
/// drawing, and the swap chain's own frame latency is what holds the app's
/// thread back.
bool present(void*, void* canvas, int x, int y, int width, int height) {
    Canvas* cv = canvasOf(canvas);
    if (!cv || !cv->gc || !cv->base.gc || !gpuCurrent(cv->gc->dev)) return false;
    noteDrawing();
    bool shown = false;
    guarded("present", [&] {
        State& s = G();
        const GpuDevice* const d = cv->gc->dev;
        s.presentThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        GfxHost::Window window;
        {
            std::lock_guard<std::mutex> lock(s.windowMutex);
            window = s.window;
        }
        if (!window.target || !window.show) return;
        const uint64_t from = ticksNow();
        Surface& base = cv->base;
        // What the memory has and the processor not yet (nothing drawn since canvas_new or touched) goes up first.
        if (!base.memAhead.empty()) {
            base.upload(base.memAhead);
            base.memAhead = Box();
        }
        if (s.traceTextGpu.load(std::memory_order_relaxed)) watchedPresent(*cv);
        Box part;
        part.l = x;
        part.t = y;
        part.r = x + width;
        part.b = y + height;
        if (width <= 0 || height <= 0) part = base.bounds();
        part.intersect(base.bounds());
        {
            // OpenGL ES views under the views: the views' part kept as the composition's picture of them, and the window
            // composed of that and the layers' frames.
            Composition& comp = composition();
            std::lock_guard<std::mutex> lock(comp.mutex);
            if (comp.layered) {
                if (!compositionOn(comp, d)) return;
                cv->gc->finish(State::endCompose);
                bool fresh = false;
                if (!comp.views || comp.width != cv->memoryW || comp.height != cv->memoryH) {
                    comp.views = gpuBitmap(d, cv->memoryW, cv->memoryH, D2D1_BITMAP_OPTIONS_NONE);
                    comp.width = cv->memoryW;
                    comp.height = cv->memoryH;
                    fresh = true;
                }
                if (!comp.views) return;
                {
                    std::lock_guard<std::mutex> windowLock(s.windowMutex);
                    if (s.windowCanvas != cv->serial) fresh = true;
                    s.windowCanvas = cv->serial;
                }
                if (fresh) part = base.bounds();
                // The videos under the views where this drawing of them put them, as the views get their holes.
                takePlaces(comp, part);
                const D2D1_POINT_2U at = D2D1::Point2U(UINT32(part.l), UINT32(part.t));
                const D2D1_RECT_U source = D2D1::RectU(UINT32(part.l), UINT32(part.t), UINT32(part.r), UINT32(part.b));
                const HRESULT hr = comp.views->CopyFromBitmap(&at, base.gpu.get(), &source);
                if (FAILED(hr)) {
                    gpuFailed("ID2D1Bitmap::CopyFromBitmap", hr, d);
                    return;
                }
                comp.haveViews = true;
                // (What was found of the views' alpha over a frame is of the picture before: looked at again, showStraight.)
                comp.viewsVersion++;
                if (!showComposed(part, fresh)) return;
                base.window = true;
                ++s.shown;
                s.showTicks += ticksNow() - from;
                shown = true;
                return;
            }
        }
        // Straight into the swap chain's back buffer, where the window host has one of this size (WindowHost::backTarget): no
        // copy of the whole picture from the target into it at every frame. On the Lumia 650 a frame of Spotify's spent
        // 22 to 28 ms ending its drawing, with the screen off too (657).
        int age = 0;
        ID3D11Texture2D* back = window.back && window.showBack ? window.back(window.user, cv->memoryW, cv->memoryH, &age) : nullptr;
        // (None now: nothing of the buffers is kept, for the swap chain's buffers may be resized next.)
        if (!back) releaseBack();
        const bool direct = back != nullptr;
        bool fresh = false;
#if MG_MOBILE_GRAPHICS
        Ref<ID2D1Bitmap1> onto;
        if (direct) {
            onto = backBitmapFor(d, back, &fresh);
        } else {
            ID3D11Texture2D* texture = window.target(window.user, cv->memoryW, cv->memoryH);
            if (!texture) return;
            onto = windowBitmapFor(d, texture, &fresh);
#else
        Ref<ID3D11Texture2D> texture;
        Ref<ID2D1Bitmap1> onto;
        if (direct) {
            onto = backBitmapFor(d, back, &fresh);
        } else {
            texture.attach(window.target(window.user, cv->memoryW, cv->memoryH));
            if (!texture) return;
            onto = windowBitmapFor(d, texture.get(), &fresh);
#endif
            // (Pictures that went straight into the swap chain's buffers are not in the target: it gets the whole picture.)
            if (s.windowDirect.exchange(false)) fresh = true;
        }
        if (!onto || !gpuCurrent(d)) return;
        // A texture not drawn into before (the first picture, another size, a window made again), or another canvas than the
        // one shown last (a new bitmap for the screen), gets the whole picture.
        {
            std::lock_guard<std::mutex> lock(s.windowMutex);
            if (s.windowCanvas != cv->serial) fresh = true;
            s.windowCanvas = cv->serial;
        }
        if (fresh) part = base.bounds();
        Box draw = part;
        if (direct) {
            // What the buffer lacks. The swap chain's three buffers take turns, so this one has the picture three back once
            // three in a row have gone straight in (age): the parts the two since changed are drawn with this one's. Before
            // that, or after anything else was shown, the whole picture.
            if (age < 3 || fresh || !s.windowDirect.load()) {
                draw = base.bounds();
            } else {
                draw.include(gDirectParts[0]);
                draw.include(gDirectParts[1]);
            }
            gDirectParts[1] = gDirectParts[0];
            gDirectParts[0] = part;
        }
        GpuContext& g = *cv->gc;
        // The copy joins the frame's own drawing (a context's target can change while it draws), which is ended once, here.
        if (g.owner) g.owner->detach();
        g.dc->SetTarget(onto.get());
        g.target = onto.get();
        if (!g.inDraw) {
            g.dc->BeginDraw();
            g.inDraw = true;
        }
        if (!draw.empty()) {
#ifdef MG_WP81
            g.dc->SetTransform(phoneTransform(window, cv->memoryW, cv->memoryH, false));
#else
            // Row y of the picture is row height - 1 - y of the texture; with nearest sampling every pixel lands whole.
            g.dc->SetTransform(Matrix3x2F(1, 0, 0, -1, 0, float(cv->memoryH)));
#endif
            g.dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
            const D2D1_RECT_F rect = D2D1::RectF(float(draw.l), float(draw.t), float(draw.r), float(draw.b));
            g.dc->DrawBitmap(base.gpu.get(), &rect, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &rect, nullptr);
            g.dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
        }
        g.inDraw = false;
        const uint64_t ending = ticksNow();
        const HRESULT hr = g.dc->EndDraw();
        const uint64_t took = ticksNow() - ending;
        s.endTicks += took;
        s.endsBy[State::endPresent]++;
        s.endTicksBy[State::endPresent] += took;
        // The layers this frame restored were laid from in what that handed over: their bitmaps go to be kept for the next
        // ones now. They stayed in the context before, which finish then found not drawing, so every layer of every frame
        // shown so held a bitmap of its own for good: Top Reader's pages, a few dozen layers each 5 s as they were turned,
        // came to 1358 such bitmaps in 647 MB on a Lumia 550 in seven minutes, and Windows ended the app at its 390 MB
        // limit (0.1.0.734).
        g.handedOver();
        if (direct) {
            // No context keeps the buffer as its target between pictures: resizing the swap chain's buffers wants every
            // reference to them gone.
            g.dc->SetTarget(nullptr);
            g.target = nullptr;
        }
        if (FAILED(hr)) {
            gpuFailed("ID2D1DeviceContext::EndDraw", hr, d);
            return;
        }
        if (direct) {
            s.windowDirect = true;
            window.showBack(window.user);
        } else {
#if MG_MOBILE_GRAPHICS
            window.show(window.user);
#else
            window.show(window.user, texture.get());
#endif
        }
        base.window = true;
        ++s.shown;
        s.showTicks += ticksNow() - from;
        shown = true;
    });
    return shown;
}

void save(void*, void* canvas) {
    Canvas* cv = canvasOf(canvas);
    if (!cv) return;
    guarded("save", [&] {
        Level level;
        level.clip = cv->clip();
        cv->levels.push_back(std::move(level));
    });
}

/// save_layer, and save_layer_blur's layer, which restore puts onto the picture blurred (`sigma` in pixels, 0 for none).
void beginLayer(Canvas* cv, const float* bounds, int alpha, int blend, float sigma, bool clamp) {
        Surface* outer = cv->target();
        Level level;
        level.clip = cv->clip();
        level.isLayer = true;
        level.alpha = alpha < 0 ? 0 : alpha > 255 ? 255 : alpha;
        level.blend = knownBlend(blend);
        level.blurSigma = sigma;
        level.blurClamp = clamp;
        if (bounds && !sane(bounds[0], bounds[1], bounds[2], bounds[3])) bounds = nullptr;
        if (bounds) {
            double x0, y0, x1, y1;
            mappedBounds(cv->matrix, bounds[0], bounds[1], bounds[2], bounds[3], &x0, &y0, &x1, &y1);
            Box box;
            box.l = pixelEdge(x0);
            box.t = pixelEdge(y0);
            box.r = pixelEdge(x1);
            box.b = pixelEdge(y1);
            level.clip.box.intersect(box);
            touchClip(level.clip);
        }
        // The layer's extent: the clip at the save, within the bounds, and no more than the picture it will be put onto.
        Box extent = level.clip.box;
        if (outer) extent.intersect(outer->bounds());
        else extent.r = extent.l;
        if (!extent.empty()) {
            std::unique_ptr<Surface> layer(new Surface());
            // On the graphics processor where the canvas is: a target of the extent's size, cleared.
            if (cv->gc ? layer->allocateGpu(extent, cv->gc) : layer->allocate(extent)) level.layer = std::move(layer);
            G().layerPixels += uint64_t(extent.width()) * uint64_t(extent.height());
        }
        ++G().layers;
        cv->levels.push_back(std::move(level));
}

void saveLayer(void*, void* canvas, const float* bounds, int alpha, int blend) {
    Canvas* cv = canvasOf(canvas);
    if (!cv) return;
    guarded("save_layer", [&] { beginLayer(cv, bounds, alpha, blend, 0, false); });
}

/// The widest blur a layer is given: Direct2D's GaussianBlur takes no more than 250.
constexpr float maxLayerSigma = 250.0f;

/// save_layer_blur: a source-over layer blurred at its restore by Android's radii (as Skia: a standard deviation of
/// 0.57735 * radius + 0.5), grown with the matrix's scale as a shadow's blur is; the two radii's mean, as one blur.
void saveLayerBlur(void*, void* canvas, const float* bounds, int alpha, float radiusX, float radiusY, bool clamp) {
    Canvas* cv = canvasOf(canvas);
    if (!cv) return;
    guarded("save_layer_blur", [&] {
        const float radius = (std::max(radiusX, 0.0f) + std::max(radiusY, 0.0f)) / 2;
        float sigma = radius > 0 && std::isfinite(radius) ? (0.57735f * radius + 0.5f) * meanScale(cv->matrix) : 0.0f;
        if (!(sigma > 0)) sigma = 0;
        beginLayer(cv, bounds, alpha, MEGLER_GFX_BLEND_SRC_OVER, std::min(sigma, maxLayerSigma), clamp);
    });
}

/// The widths of three box blurs that together make a Gaussian of `sigma` (each odd), as the standard approximation has them.
void boxesForGauss(float sigma, int widths[3]) {
    const float ideal = std::sqrt(12.0f * sigma * sigma / 3 + 1);
    int low = std::max(1, int(std::floor(ideal)));
    if (low % 2 == 0) low--;
    const int high = low + 2;
    const float lowCount = (12.0f * sigma * sigma - 3.0f * low * low - 12.0f * low - 9.0f) / (-4.0f * low - 4);
    const long m = std::lround(lowCount);
    for (int i = 0; i < 3; i++) widths[i] = i < m ? low : high;
}

/// One box blur of `radius` along a line of `n` pixels `step` apart, `in` to `out`, each byte of a pixel by itself: what lies
/// beyond the line's ends is transparent, or with `clamp` the end's own pixel.
void boxLine(const uint32_t* in, uint32_t* out, int n, size_t step, int radius, bool clamp) {
    const int width = 2 * radius + 1;
    int sum[4] = {0, 0, 0, 0};
    auto pixel = [&](int i) -> uint32_t {
        if (i < 0) return clamp ? in[0] : 0u;
        if (i >= n) return clamp ? in[size_t(n - 1) * step] : 0u;
        return in[size_t(i) * step];
    };
    auto add = [&](uint32_t v, int sign) {
        for (int c = 0; c < 4; c++) sum[c] += sign * int((v >> (8 * c)) & 255u);
    };
    for (int i = -radius; i <= radius; i++) add(pixel(i), 1);
    for (int i = 0; i < n; i++) {
        uint32_t v = 0;
        for (int c = 0; c < 4; c++) v |= uint32_t(std::min(255, (sum[c] + width / 2) / width)) << (8 * c);
        out[size_t(i) * step] = v;
        add(pixel(i + radius + 1), 1);
        add(pixel(i - radius), -1);
    }
}

/// A blurred layer's picture in memory, in place, for a canvas with no graphics processor: three box blurs each way, which
/// make a Gaussian of `sigma` whatever its width costs the same, what lies beyond the layer transparent or (clamp) its edge.
void blurPicture(Surface& s, float sigma, bool clamp) {
    if (s.w <= 0 || s.h <= 0 || !s.px || !(sigma > 0)) return;
    int widths[3];
    boxesForGauss(sigma, widths);
    const size_t w = size_t(s.w), h = size_t(s.h);
    std::vector<uint32_t> a(w * h), b(w * h);
    for (size_t y = 0; y < h; y++) std::memcpy(&a[y * w], s.row(s.oy + int(y)), w * 4);
    for (int pass = 0; pass < 3; pass++) {
        for (size_t y = 0; y < h; y++) boxLine(&a[y * w], &b[y * w], s.w, 1, (widths[pass] - 1) / 2, clamp);
        a.swap(b);
    }
    for (int pass = 0; pass < 3; pass++) {
        for (size_t x = 0; x < w; x++) boxLine(&a[x], &b[x], s.h, w, (widths[pass] - 1) / 2, clamp);
        a.swap(b);
    }
    for (size_t y = 0; y < h; y++) std::memcpy(s.row(s.oy + int(y)), &a[y * w], w * 4);
}

/// The innermost save undone: its clip goes, and a layer it began is put onto what was there before.
void restoreLevel(Canvas& cv) {
    if (cv.levels.size() <= 1) return;
    Level top = std::move(cv.levels.back());
    cv.levels.pop_back();
    if (!top.isLayer || !top.layer) return;
    struct GiveBack {
        Surface* layer;
        ~GiveBack() { layer->giveBackGpu(); }
    } giveBack{top.layer.get()};
    // On the graphics processor what was drawn into the layer stays in the context's batch, and what lays the layer below
    // comes after it there; its bitmap is kept for another when the batch is handed over (giveBackGpu). An EndDraw for
    // the layer and another for its bitmap were a sixth of TikTok Lite's frame, four layers a frame. (Read back below,
    // it is handed over then: pull.)
    if (top.layer->gc) top.layer->detach();
    else top.layer->end();
    Surface* outer = cv.target();
    // A DST layer leaves the picture as it was: it is thrown away.
    if (!outer || top.blend == MEGLER_GFX_BLEND_DST) return;
    // The blend takes in the layer's whole extent, as far as the clip at the save lets it.
    Box box = top.layer->bounds();
    box.intersect(cv.clip().box);
    if (box.empty()) return;
    // A blurred layer: on the graphics processor; else its picture blurred in memory (below) and put on as any other.
    if (top.blurSigma > 0 && top.layer->gc && outer->gc &&
        gpuBlurRestore(cv, *outer, *top.layer, box, top.alpha, top.blurSigma, top.blurClamp))
        return;
    if (top.layer->gc && outer->gc && top.blend == MEGLER_GFX_BLEND_SRC_OVER) {
        // On the graphics processor, laid over the picture at the layer's alpha, under the clip at the save.
        if (!outer->begin()) return;
        outer->useClip(cv.clip());
        outer->rt->SetTransform(Matrix3x2F::Identity());
        outer->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        const Surface& layer = *top.layer;
        const D2D1_RECT_F onto = D2D1::RectF(float(layer.ox - outer->ox), float(layer.oy - outer->oy), float(layer.ox + layer.w - outer->ox),
                                             float(layer.oy + layer.h - outer->oy));
        outer->rt->DrawBitmap(layer.gpu.get(), onto, float(top.alpha) / 255.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr);
        outer->drew(box);
        return;
    }
    // Another mode: by Direct2D's effects.
    if (top.layer->gc && outer->gc && gpuRestore(cv, *outer, *top.layer, box, top.alpha, top.blend)) return;
    outer->end();
    if (top.layer->gc && !top.layer->pull(top.layer->bounds())) return;
    if (top.blurSigma > 0) {
        blurPicture(*top.layer, top.blurSigma, top.blurClamp);
        ++G().layerBlurs;
    }
    Source src;
    src.pixels = top.layer.get();
    src.alpha = uint32_t(top.alpha);
    compose(*outer, box, src, clipCover(cv, box), top.blend);
}

void restore(void*, void* canvas) {
    Canvas* cv = canvasOf(canvas);
    if (!cv) return;
    guarded("restore", [&] { restoreLevel(*cv); });
}

void setMatrix(void*, void* canvas, const float* m) {
    Canvas* cv = canvasOf(canvas);
    if (!cv || !m) return;
    for (int i = 0; i < 6; i++)
        if (!std::isfinite(m[i])) return;
    cv->matrix = Matrix3x2F(m[0], m[3], m[1], m[4], m[2], m[5]);
}

void clipRect(void*, void* canvas, float left, float top, float right, float bottom, int op) {
    Canvas* cv = canvasOf(canvas);
    if (!cv) return;
    guarded("clip_rect", [&] {
        Clip& clip = cv->clip();
        if (clip.box.empty() || !sane(left, top, right, bottom)) return;
        if (left > right) std::swap(left, right);
        if (top > bottom) std::swap(top, bottom);
        if (keepsUpright(cv->matrix)) {
            // Whole pixels: those whose centres are in the rectangle.
            double x0, y0, x1, y1;
            mappedBounds(cv->matrix, left, top, right, bottom, &x0, &y0, &x1, &y1);
            Box box;
            box.l = pixelEdge(x0);
            box.t = pixelEdge(y0);
            box.r = pixelEdge(x1);
            box.b = pixelEdge(y1);
            if (op == MEGLER_GFX_CLIP_INTERSECT) {
                clip.box.intersect(box);
                touchClip(clip);
                return;
            }
            Box common = box;
            common.intersect(clip.box);
            if (common.empty()) return;
            Ref<ID2D1Geometry> cut = rectangleGeometry(box);
            clipByGeometry(clip, cut.get(), box, op, false);
            return;
        }
        Ref<ID2D1RectangleGeometry> rect;
        if (FAILED(G().d2d->CreateRectangleGeometry(D2D1::RectF(left, top, right, bottom), rect.put()))) return;
        Ref<ID2D1Geometry> turned = transformed(rect.get(), cv->matrix);
        if (!turned) return;
        clipByGeometry(clip, turned.get(), coverOf(cv->matrix, left, top, right, bottom, 0), op, true);
    });
}

/*
 * Whether a path (megler.h's stream) is one rounded rectangle -- straight edges along its box and one curve in each corner,
 * as the core's path_round_rect makes a view's outline -- with the same radii at its four corners: its box and radii in the
 * path's own coordinates. Each corner's radii are how far its curve reaches from the corner along each side.
 */
bool roundRectOf(const float* path, int count, D2D1_ROUNDED_RECT* out) {
    struct Curve {
        float l, t, r, b;
    } curves[4];
    float px[256], py[256];
    int npts = 0, ncurves = 0, i = 0, moves = 0;
    float cx = 0, cy = 0, sx = 0, sy = 0;
    // The straight edges, to be checked against the box once it is known: from (x0, y0) to (x1, y1).
    float lines[8][4];
    int nlines = 0;
    auto point = [&](float x, float y) {
        if (npts < 256) {
            px[npts] = x;
            py[npts] = y;
            npts++;
        }
    };
    if (!path || count < 3) return false;
    while (i < count) {
        if (!(path[i] >= 0 && path[i] <= 4)) return false;
        const int verb = int(path[i++]);
        const int need = verb == MEGLER_GFX_PATH_QUAD ? 4 : verb == MEGLER_GFX_PATH_CUBIC ? 6 : verb == MEGLER_GFX_PATH_CLOSE ? 0 : 2;
        if (i + need > count) return false;
        for (int k = 0; k < need; k++)
            if (!sane(path[i + k])) return false;
        if (verb == MEGLER_GFX_PATH_MOVE) {
            // One figure: a move only at the start.
            if (moves++ || npts) return false;
            cx = sx = path[i];
            cy = sy = path[i + 1];
            point(cx, cy);
        } else if (verb == MEGLER_GFX_PATH_LINE || verb == MEGLER_GFX_PATH_CLOSE) {
            const float x = verb == MEGLER_GFX_PATH_CLOSE ? sx : path[i], y = verb == MEGLER_GFX_PATH_CLOSE ? sy : path[i + 1];
            if (!moves || nlines == 8) return false;
            lines[nlines][0] = cx;
            lines[nlines][1] = cy;
            lines[nlines][2] = x;
            lines[nlines][3] = y;
            nlines++;
            cx = x;
            cy = y;
            point(cx, cy);
            if (verb == MEGLER_GFX_PATH_CLOSE && i < count) return false;  /* (nothing after the close) */
        } else {
            if (!moves || ncurves == 4) return false;
            Curve& c = curves[ncurves++];
            c.l = c.r = cx;
            c.t = c.b = cy;
            for (int k = 0; k < need; k += 2) {
                c.l = std::min(c.l, path[i + k]);
                c.r = std::max(c.r, path[i + k]);
                c.t = std::min(c.t, path[i + k + 1]);
                c.b = std::max(c.b, path[i + k + 1]);
                point(path[i + k], path[i + k + 1]);
            }
            cx = path[i + need - 2];
            cy = path[i + need - 1];
        }
        i += need;
    }
    if (ncurves != 4 || npts < 4) return false;
    float L = px[0], T = py[0], R = px[0], B = py[0];
    for (int k = 1; k < npts; k++) {
        L = std::min(L, px[k]);
        R = std::max(R, px[k]);
        T = std::min(T, py[k]);
        B = std::max(B, py[k]);
    }
    const float w = R - L, h = B - T, eps = 0.01f + 0.0005f * std::max(w, h);
    if (!(w > 0 && h > 0)) return false;
    auto alike = [eps](float a, float b) { return std::fabs(a - b) <= eps; };
    // The straight edges on the box's sides.
    for (int k = 0; k < nlines; k++) {
        const float x0 = lines[k][0], y0 = lines[k][1], x1 = lines[k][2], y1 = lines[k][3];
        const bool flat = alike(y0, y1) && (alike(y0, T) || alike(y0, B)), upright = alike(x0, x1) && (alike(x0, L) || alike(x0, R));
        if (!flat && !upright && !(alike(x0, x1) && alike(y0, y1))) return false;
    }
    // A curve in each corner, reaching the same distances from it.
    bool seen[4] = {};
    float rx = -1, ry = -1;
    for (int k = 0; k < 4; k++) {
        const Curve& c = curves[k];
        const bool right = c.l + c.r > L + R, bottom = c.t + c.b > T + B;
        const int corner = (bottom ? 2 : 0) + (right ? 1 : 0);
        if (seen[corner]) return false;
        seen[corner] = true;
        // (It touches both sides of its corner.)
        if (!alike(right ? c.r : c.l, right ? R : L) || !alike(bottom ? c.b : c.t, bottom ? B : T)) return false;
        const float cw = c.r - c.l, ch = c.b - c.t;
        if (rx < 0) {
            rx = cw;
            ry = ch;
        } else if (!alike(cw, rx) || !alike(ch, ry)) {
            return false;
        }
    }
    if (!(rx > 0 && ry > 0) || rx > w / 2 + eps || ry > h / 2 + eps) return false;
    out->rect = D2D1::RectF(L, T, R, B);
    out->radiusX = rx;
    out->radiusY = ry;
    return true;
}

void clipPath(void*, void* canvas, const float* path, int count, int fill, int op) {
    Canvas* cv = canvasOf(canvas);
    if (!cv) return;
    guarded("clip_path", [&] {
        tlProfileAmount += uint64_t(std::max(count, 0)); // (gfx-profile's: the path's numbers)
        Clip& clip = cv->clip();
        if (clip.box.empty()) return;
        Ref<ID2D1PathGeometry> shape = pathGeometry(path, count, fill);
        if (!shape) {
            clipByGeometry(clip, nullptr, Box(), op, true);
            return;
        }
        Ref<ID2D1Geometry> placed = transformed(shape.get(), cv->matrix);
        D2D1_RECT_F bounds = {};
        if (!placed || FAILED(placed->GetBounds(nullptr, &bounds))) return;
        Box cover;
        if (bounds.right > bounds.left && bounds.bottom > bounds.top) {
            cover.l = floorPixel(bounds.left);
            cover.t = floorPixel(bounds.top);
            cover.r = ceilPixel(bounds.right);
            cover.b = ceilPixel(bounds.bottom);
        }
        const bool first = !clip.g;
        clipByGeometry(clip, cover.empty() ? nullptr : placed.get(), cover, op, true);
        // The first geometry of the clip, one rounded rectangle under no rotation: known as that (Clip::round).
        D2D1_ROUNDED_RECT local;
        if (first && clip.g && op == MEGLER_GFX_CLIP_INTERSECT && scalesOnly(cv->matrix) && roundRectOf(path, count, &local)) {
            const Matrix3x2F& m = cv->matrix;
            const D2D1_POINT_2F a = m.TransformPoint(D2D1::Point2F(local.rect.left, local.rect.top));
            const D2D1_POINT_2F b = m.TransformPoint(D2D1::Point2F(local.rect.right, local.rect.bottom));
            clip.rr.rect = D2D1::RectF(std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y));
            clip.rr.radiusX = local.radiusX * std::fabs(m._11);
            clip.rr.radiusY = local.radiusY * std::fabs(m._22);
            clip.round = true;
            ++G().roundClips;
        }
    });
}

// MARK: megler_gfx_host: drawing

void drawColor(void*, void* canvas, uint32_t color, int blend) {
    Canvas* cv = canvasOf(canvas);
    if (!cv) return;
    blend = knownBlend(blend);
    if (blend == MEGLER_GFX_BLEND_DST) return;
    guarded("draw_color", [&] {
        Surface* target = cv->target();
        if (!target) return;
        Box box = cv->clip().box;
        box.intersect(target->bounds());
        if (box.empty()) return;
        if (target->gc) {
            const Clip& clip = cv->clip();
            const bool replaces = blend == MEGLER_GFX_BLEND_SRC || blend == MEGLER_GFX_BLEND_CLEAR || (blend == MEGLER_GFX_BLEND_SRC_OVER && (color >> 24) == 255);
            if (replaces && !clip.g) {
                // Every pixel of the box gets the colour: what the memory had there need not go up first (a window's frame
                // begins so), and Direct2D's Clear, which an axis-aligned clip bounds, is the whole of it.
                if (box.covers(target->memAhead)) target->memAhead = Box();
                if (!target->begin()) return;
                target->wipe(box, blend == MEGLER_GFX_BLEND_CLEAR ? D2D1::ColorF(0, 0, 0, 0) : colorOf(color));
                ++G().direct;
                return;
            }
            if (blend == MEGLER_GFX_BLEND_SRC_OVER) {
                // Over what is there, as far as the clip lets it: a rectangle filled through the clip -- through a rounded
                // rectangle's with no layer (fillThroughRound: a card's background).
                if (!target->begin()) return;
                target->brush->SetColor(colorOf(color));
                if (clip.round && fillThroughRound(*target, clip, Matrix3x2F::Identity(), D2D1::RectF(float(box.l), float(box.t), float(box.r), float(box.b)),
                                                   target->brush.get())) {
                    target->drew(box);
                    ++G().direct;
                    return;
                }
                target->useClip(clip);
                target->rt->SetTransform(Matrix3x2F::Identity());
                target->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
                target->brush->SetColor(colorOf(color));
                target->rt->FillRectangle(D2D1::RectF(float(box.l - target->ox), float(box.t - target->oy), float(box.r - target->ox), float(box.b - target->oy)),
                                          target->brush.get());
                target->drew(box);
                ++G().direct;
                return;
            }
            if (gpuDrawColor(*cv, *target, box, color, blend)) return;
        }
        target->end();
        Source src;
        src.solid = premultiplied(color);
        compose(*target, box, src, clipCover(*cv, box), blend);
        ++G().composed;
    });
}

// Clip to pixel bounds. Fractional antialiased edges need the normal path.
bool wholePixels(float a, float b, int lo, int hi, bool smooth, int* from, int* to) {
    const auto edge = [&](float at, int* pixel) {
        if (at <= float(lo)) {
            *pixel = lo;
        } else if (at >= float(hi)) {
            *pixel = hi;
        } else if (smooth) {
            const float whole = std::round(at);
            if (std::fabs(at - whole) > 1.0f / 256) return false;
            *pixel = int(whole);
        } else {
            *pixel = int(std::ceil(at - 0.5f)); // (not smoothed, a pixel is in where its middle is)
        }
        return true;
    };
    return edge(a, from) && edge(b, to);
}

// A solid replacement needs no copy of the old pixels or blend surfaces.
bool wipedRect(Canvas& cv, const Ink& ink, const megler_gfx_paint& paint, const Shader* shader) {
    if ((paint.blend != MEGLER_GFX_BLEND_CLEAR && paint.blend != MEGLER_GFX_BLEND_SRC) || ink.style != MEGLER_GFX_FILL) return false;
    if (paint.blend == MEGLER_GFX_BLEND_SRC && (shader || paint.filter_mode >= 0)) return false;
    if (paint.shadow_radius > 0 && (paint.shadow_color >> 24) != 0) return false;
    Surface* target = cv.target();
    const Clip& clip = cv.clip();
    if (!target || !target->gc || clip.g || !scalesOnly(cv.matrix)) return false;
    Box box = clip.box;
    box.intersect(target->bounds());
    if (box.empty()) return true;
    const D2D1_POINT_2F p = cv.matrix.TransformPoint(D2D1::Point2F(ink.box.left, ink.box.top));
    const D2D1_POINT_2F q = cv.matrix.TransformPoint(D2D1::Point2F(ink.box.right, ink.box.bottom));
    const bool smooth = (paint.flags & MEGLER_GFX_ANTI_ALIAS) != 0;
    int l, t, r, b;
    if (!wholePixels(std::min(p.x, q.x), std::max(p.x, q.x), box.l, box.r, smooth, &l, &r) ||
        !wholePixels(std::min(p.y, q.y), std::max(p.y, q.y), box.t, box.b, smooth, &t, &b))
        return false;
    if (l >= r || t >= b) return true;
    box.l = l;
    box.t = t;
    box.r = r;
    box.b = b;
    if (box.covers(target->memAhead)) target->memAhead = Box();
    if (!target->begin()) return true;
    target->wipe(box, paint.blend == MEGLER_GFX_BLEND_CLEAR ? D2D1::ColorF(0, 0, 0, 0) : colorOf(paint.color));
    ++G().direct;
    return true;
}

void drawRect(void*, void* canvas, float left, float top, float right, float bottom, const megler_gfx_paint* given, void* shader) {
    Canvas* cv = canvasOf(canvas);
    if (!cv || !given) return;
    guarded("draw_rect", [&] {
        const megler_gfx_paint fixed = checked(*given);
        const megler_gfx_paint* paint = &fixed;
        if (!sane(left, top, right, bottom)) return;
        Ink ink;
        ink.kind = Ink::rectangle;
        ink.box = D2D1::RectF(left, top, right, bottom);
        ink.l = left;
        ink.t = top;
        ink.r = right;
        ink.b = bottom;
        inkStroke(ink, *paint);
        paintInk(*cv, ink, *paint, shaderOf(shader));
    });
}

void drawRoundRect(void*, void* canvas, float left, float top, float right, float bottom, float rx, float ry, const megler_gfx_paint* given, void* shader) {
    Canvas* cv = canvasOf(canvas);
    if (!cv || !given) return;
    guarded("draw_round_rect", [&] {
        const megler_gfx_paint fixed = checked(*given);
        const megler_gfx_paint* paint = &fixed;
        if (!sane(left, top, right, bottom) || !sane(rx) || !sane(ry)) return;
        Ink ink;
        ink.kind = rx > 0 && ry > 0 ? Ink::rounded : Ink::rectangle;
        ink.box = D2D1::RectF(left, top, right, bottom);
        ink.rx = rx;
        ink.ry = ry;
        ink.l = left;
        ink.t = top;
        ink.r = right;
        ink.b = bottom;
        inkStroke(ink, *paint);
        paintInk(*cv, ink, *paint, shaderOf(shader));
    });
}

void drawOval(void*, void* canvas, float left, float top, float right, float bottom, const megler_gfx_paint* given, void* shader) {
    Canvas* cv = canvasOf(canvas);
    if (!cv || !given) return;
    guarded("draw_oval", [&] {
        const megler_gfx_paint fixed = checked(*given);
        const megler_gfx_paint* paint = &fixed;
        if (!sane(left, top, right, bottom)) return;
        Ink ink;
        ink.kind = Ink::oval;
        ink.box = D2D1::RectF(left, top, right, bottom);
        ink.l = left;
        ink.t = top;
        ink.r = right;
        ink.b = bottom;
        inkStroke(ink, *paint);
        auto* fill = shaderOf(shader);
        if (!wipedRect(*cv, ink, *paint, fill)) paintInk(*cv, ink, *paint, fill);
    });
}

void drawPath(void*, void* canvas, const float* path, int count, int fill, const megler_gfx_paint* given, void* shader) {
    Canvas* cv = canvasOf(canvas);
    if (!cv || !given) return;
    guarded("draw_path", [&] {
        tlProfileAmount += uint64_t(std::max(count, 0)); // (gfx-profile's: the path's numbers)
        const megler_gfx_paint fixed = checked(*given);
        const megler_gfx_paint* paint = &fixed;
        Ref<ID2D1PathGeometry> shape = pathGeometry(path, count, fill);
        D2D1_RECT_F bounds = {};
        if (!shape || FAILED(shape->GetBounds(nullptr, &bounds)) || !(bounds.right >= bounds.left)) return;
        Ink ink;
        ink.kind = Ink::geometry;
        ink.shape = shape.get();
        ink.path = path;
        ink.pathCount = count;
        ink.pathFill = fill;
        ink.l = bounds.left;
        ink.t = bounds.top;
        ink.r = bounds.right;
        ink.b = bounds.bottom;
        inkStroke(ink, *paint);
        paintInk(*cv, ink, *paint, shaderOf(shader));
    });
}

/// A copy of a part of an image as a Direct2D bitmap, each pixel first made
/// what the paint's alpha and colour filter make of it when `paint` is given.
Ref<ID2D1Bitmap> bitmapCopy(Surface& maker, const megler_gfx_image& image, const Box& part, const megler_gfx_paint* paint, std::vector<uint32_t>& scratch) {
    Ref<ID2D1Bitmap> bitmap;
    const D2D1_BITMAP_PROPERTIES properties = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    const uint8_t* first = static_cast<const uint8_t*>(image.pixels) + size_t(part.t) * size_t(image.stride) + size_t(part.l) * 4;
    HRESULT hr;
    if (paint) {
        const uint32_t alpha = paint->color >> 24, filter = premultiplied(paint->filter_color);
        scratch.resize(size_t(part.width()) * size_t(part.height()));
        for (int y = 0; y < part.height(); y++) {
            const uint32_t* in = reinterpret_cast<const uint32_t*>(first + size_t(y) * size_t(image.stride));
            uint32_t* out = scratch.data() + size_t(y) * size_t(part.width());
            for (int x = 0; x < part.width(); x++) out[x] = blended(paint->filter_mode, filter, faded(in[x], alpha));
        }
        hr = maker.rt->CreateBitmap(D2D1::SizeU(UINT32(part.width()), UINT32(part.height())), scratch.data(), UINT32(part.width()) * 4, properties, bitmap.put());
    } else {
        hr = maker.rt->CreateBitmap(D2D1::SizeU(UINT32(part.width()), UINT32(part.height())), first, UINT32(image.stride), properties, bitmap.put());
    }
    if (FAILED(hr)) {
        failed("ID2D1RenderTarget::CreateBitmap", hr);
        bitmap.reset();
    }
    return bitmap;
}

/// From how many pixels on a part of an image is not copied for Direct2D but
/// shared with it, which costs an EndDraw before the call returns (the
/// image's memory is only good during the call).
constexpr int64_t sharedFromPixels = 256 * 256;

/// How many bytes of the core's bitmaps are kept on the graphics processor:
/// an app's icons, backgrounds and pictures of a screen or two. A bitmap
/// larger than half of it (six million pixels) is not kept: the part drawn
/// is copied for each drawing, as in memory.
constexpr uint64_t keptBudget = (phone81 ? 16ull : 48ull) << 20;
/// What they may hold now: keptBudget, or less while the addresses run short (trimGraphicsCaches).
std::atomic<uint64_t> keptBudgetNow{keptBudget};

/// Room for `bytes` more among the kept bitmaps, plain and tinted: the least
/// recently drawn go. Under keptMutex.
void makeRoomForKept(uint64_t bytes) {
    State& s = G();
    const uint64_t budget = keptBudgetNow.load(std::memory_order_relaxed);
    // Small icons cost driver resources too. Bound their count, and
    // spare recently used small textures when a large photo arrives.
    auto age = [&](const Kept& item) {
        const uint64_t n = s.keptClock - item.used;
        return phone81 && item.bytes <= 65536 ? n / 2 : n;
    };
    while ((s.keptBytes + bytes > budget || (phone81 && s.kept.size() + s.tinted.size() >= 512)) &&
           (!s.kept.empty() || !s.tinted.empty())) {
        auto oldest = s.kept.begin();
        for (auto it = s.kept.begin(); it != s.kept.end(); ++it)
            if (age(it->second) > age(oldest->second)) oldest = it;
        auto oldestTint = s.tinted.begin();
        for (auto it = s.tinted.begin(); it != s.tinted.end(); ++it)
            if (age(it->second) > age(oldestTint->second)) oldestTint = it;
        if (oldest != s.kept.end() && (oldestTint == s.tinted.end() || age(oldest->second) >= age(oldestTint->second))) {
            s.keptBytes -= oldest->second.bytes;
            s.kept.erase(oldest);
        } else {
            s.keptBytes -= oldestTint->second.bytes;
            s.tinted.erase(oldestTint);
        }
    }
}

/// The largest stretch of free addresses of the process, in MB.
uint32_t largestFreeMb() {
    MEMORY_BASIC_INFORMATION info;
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    uintptr_t at = uintptr_t(si.lpMinimumApplicationAddress), end = uintptr_t(si.lpMaximumApplicationAddress);
    SIZE_T largest = 0;
    while (at < end && VirtualQuery(reinterpret_cast<LPCVOID>(at), &info, sizeof(info)) == sizeof(info) && info.RegionSize) {
        if (info.State == MEM_FREE && info.RegionSize > largest) largest = info.RegionSize;
        at = uintptr_t(info.BaseAddress) + info.RegionSize;
    }
    return uint32_t(largest >> 20);
}

uint64_t textureBudget(unsigned pressure) {
#ifdef MG_WP81
    return phone::graphicsBudget(pressure).textures;
#else
    return pressure ? (8ull << 20) : keptBudget;
#endif
}

#ifdef MG_WP81
unsigned phonePressure(State& s) {
    if (ticksNow() < s.oomUntil) return 4;
    unsigned (*measure)(unsigned);
    {
        std::lock_guard<std::mutex> lock(s.windowMutex);
        measure = s.window.phoneTrim;
    }
    return measure ? measure(s.trimmed.load()) : 0;
}
#endif

/*
 * Addresses short. Qualcomm's Direct3D driver maps the graphics processor's memory into the process, write-combined, in
 * blocks of 32 MB that it makes as the memory in use grows and never gives back: Facebook on the HP Elite x3 (0.1.0.950)
 * had seven of them, 238 MB of its 2 GB of addresses -- the next made as its videos came on screen -- and a picture of
 * 12 MB found no room once its largest free stretch was 7 MB. Of that memory, what Direct2D keeps of its textures for use
 * again (48 MB at most), the core's bitmaps kept (48 MB) and the canvases' spare bitmaps (12 MB) are what nothing draws
 * with now. While the largest free stretch of a 32-bit process is under 32 MB they are cut -- Direct2D's to 8 MB, the kept
 * bitmaps to 16 MB, no spare ones -- so that what the app draws next finds room in the blocks there are rather than in a
 * new one; as before once the stretch is 128 MB again -- not at 64, which the heap's tail given back makes it at once
 * (core/src/artvm/mg_artvm.c), and whose room is for what found none then. Checked every 5 s while canvases are flushed
 * (noteDrawing). On WP8.1 the process budget can be tighter than the address
 * space, so the phone can also request a trim. The flag no-gpu-trim disables both.
 */
void trimGraphicsCaches(bool scanAddresses) {
    State& s = G();
    if (sizeof(void*) != 4 || !s.addressTrim.load(std::memory_order_relaxed)) return;
    GpuDevice* d = gpuDev();
    if (!d || gpuGone()) return;
    if (scanAddresses) s.largestMb = largestFreeMb();
    const uint32_t largest = s.largestMb;
    unsigned pressure = largest < (s.trimmed ? 128u : 32u);
#ifdef MG_WP81
    pressure = std::max(pressure, phonePressure(s));
#endif
    if (pressure && pressure != s.trimmed) {
#ifdef MG_WP81
        const uint64_t bitmapLimit = phone::graphicsBudget(pressure).bitmaps;
#else
        const uint64_t bitmapLimit = 16ull << 20;
#endif
        const uint64_t textureLimit = textureBudget(pressure);
        uint64_t keptWas, spare;
        {
            std::lock_guard<std::mutex> lock(s.gpuMutex);
            s.trimmed = pressure;
            if (pressure >= 2) {
                for (GpuContext* c : s.freeContexts) delete c;
                s.freeContexts.clear();
            }
            spare = s.freeBytes;
            s.freeTargets.clear();
            s.freeReadables.clear();
            s.freeBytes = 0;
        }
        {
            std::lock_guard<std::mutex> lock(s.keptMutex);
            keptWas = s.keptBytes;
            keptBudgetNow.store(bitmapLimit, std::memory_order_relaxed);
            makeRoomForKept(0);
        }
        if (phone81) {
            std::lock_guard<std::mutex> lock(s.shadowMutex);
            s.shadows.clear();
            s.shadowBytes = 0;
        }
        if (pressure >= 2) {
            std::lock_guard<std::mutex> lock(s.gradientMutex);
            s.gradients.clear();
        }
        if (d->d2dDevice) {
            d->d2dDevice->SetMaximumTextureMemory(textureLimit);
            d->d2dDevice->ClearResources(0);
        }
        say("memory pressure (the largest free stretch %u MB): what the graphics processor keeps for use again is cut -- the kept bitmaps "
            "%.1f MB to %u at most, Direct2D's own textures to %u KB, %.1f MB of spare canvases' bitmaps let go of "
            "(the flag no-gpu-trim keeps them)", unsigned(largest), double(keptWas) / 1048576.0, unsigned(bitmapLimit >> 20), unsigned(textureLimit >> 10),
            double(spare) / 1048576.0);
    } else if (s.trimmed && !pressure) {
        {
            std::lock_guard<std::mutex> lock(s.gpuMutex);
            s.trimmed = 0;
        }
        keptBudgetNow.store(keptBudget, std::memory_order_relaxed);
        if (d->d2dDevice) d->d2dDevice->SetMaximumTextureMemory(keptBudget);
        say("memory pressure eased (the largest free stretch %u MB): the graphics processor keeps as before", unsigned(largest));
    }
}


/// The core's bitmap through a paint's colour filter at the paint's alpha
/// (each pixel what megler.h's filter makes of it, as bitmapCopy makes it), on
/// the graphics processor and kept like the bitmap itself, under its id and
/// what tinted it: an app's tinted icons, drawn every frame, are tinted and
/// uploaded once. Null when it is not to be kept.
Ref<ID2D1Bitmap1> keptTinted(const GpuDevice* d, const megler_gfx_image& image, const megler_gfx_paint& paint) {
    State& s = G();
    Ref<ID2D1Bitmap1> out;
    const uint64_t bytes = uint64_t(image.width) * uint64_t(image.height) * 4;
    if (!d || !d->resource || !image.id || !image.pixels || bytes > (phone81 ? keptBudgetNow.load() : keptBudget) / 8 || UINT32(image.width) > d->maxSize ||
        UINT32(image.height) > d->maxSize)
        return out;
    State::TintKey key = {image.id, paint.filter_color, paint.filter_mode, paint.color >> 24};
    std::lock_guard<std::mutex> lock(s.keptMutex);
    // (Kept, and found, while `d` is the device drawn with: what a loss let go of is not filled again with the lost device's.)
    if (!gpuCurrent(d) || (phone81 && bytes > keptBudgetNow.load() / 8)) return out;
    auto found = s.tinted.find(key);
    if (found != s.tinted.end()) {
        if (found->second.version == image.version && found->second.dev == d) {
            found->second.used = ++s.keptClock;
            ++s.keptReused;
            return found->second.bitmap;
        }
        s.keptBytes -= found->second.bytes;
        s.tinted.erase(found);
    }
    if (phone81) makeRoomForKept(bytes);
    const uint64_t from = ticksNow();
    std::vector<uint32_t> pixels(size_t(image.width) * size_t(image.height));
    const uint32_t alpha = paint.color >> 24, filter = premultiplied(paint.filter_color);
    for (int y = 0; y < image.height; y++) {
        const uint32_t* in = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(image.pixels) + size_t(y) * size_t(image.stride));
        uint32_t* to = pixels.data() + size_t(y) * size_t(image.width);
        for (int x = 0; x < image.width; x++) to[x] = blended(paint.filter_mode, filter, faded(in[x], alpha));
    }
    const HRESULT hr = d->resource->CreateBitmap(
        D2D1::SizeU(UINT32(image.width), UINT32(image.height)), pixels.data(), UINT32(image.width) * 4,
        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f), out.put());
    s.uploadTicks += ticksNow() - from;
    if (FAILED(hr)) {
        gpuFailed("ID2D1DeviceContext::CreateBitmap", hr, d);
        out.reset();
        return out;
    }
    ++s.keptMade;
    ++s.uploads;
    s.uploadPixels += bytes / 4;
    if (!phone81) makeRoomForKept(bytes);
    Kept& entry = s.tinted[key];
    entry.version = image.version;
    entry.bitmap = out;
    entry.bytes = bytes;
    entry.used = ++s.keptClock;
    entry.dev = d;
    s.keptBytes += bytes;
    return out;
}

/// The core's bitmap on the graphics processor, kept under its id: the one
/// kept if its version is the image's, else uploaded now and kept, the least
/// recently drawn going while the kept are over the budget. Null when it is
/// not to be kept, or cannot be made.
Ref<ID2D1Bitmap1> keptBitmap(const GpuDevice* d, const megler_gfx_image& image) {
    State& s = G();
    Ref<ID2D1Bitmap1> out;
    const uint64_t bytes = uint64_t(image.width) * uint64_t(image.height) * 4;
    if (!d || !d->resource || !image.id || !image.pixels || bytes > (phone81 ? keptBudgetNow.load() : keptBudget) / 2 || UINT32(image.width) > d->maxSize ||
        UINT32(image.height) > d->maxSize)
        return out;
    std::lock_guard<std::mutex> lock(s.keptMutex);
    // (Kept, and found, while `d` is the device drawn with: what a loss let go of is not filled again with the lost device's.)
    if (!gpuCurrent(d) || (phone81 && bytes > keptBudgetNow.load() / 2)) return out;
    auto found = s.kept.find(image.id);
    if (found != s.kept.end()) {
        if (found->second.version == image.version && found->second.dev == d) {
            found->second.used = ++s.keptClock;
            ++s.keptReused;
            return found->second.bitmap;
        }
        s.keptBytes -= found->second.bytes;
        s.kept.erase(found);
    }
    if (phone81) makeRoomForKept(bytes);
    const uint64_t from = ticksNow();
    const HRESULT hr = d->resource->CreateBitmap(
        D2D1::SizeU(UINT32(image.width), UINT32(image.height)), image.pixels, UINT32(image.stride),
        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f), out.put());
    s.uploadTicks += ticksNow() - from;
    if (FAILED(hr)) {
        gpuFailed("ID2D1DeviceContext::CreateBitmap", hr, d);
        out.reset();
        return out;
    }
    ++s.keptMade;
    ++s.uploads;
    s.uploadPixels += bytes / 4;
    if (!phone81) makeRoomForKept(bytes);
    Kept& entry = s.kept[image.id];
    entry.version = image.version;
    entry.bitmap = out;
    entry.bytes = bytes;
    entry.used = ++s.keptClock;
    entry.dev = d;
    s.keptBytes += bytes;
    return out;
}

/*
 * The core's bitmap `id` no longer among the kept where what is kept of it is not `version`: a version a canvas's slot has
 * taken over from (bitmapForDrawing), which no drawing asks of the kept again -- one asking for a newer one uploads that. A video's frames come in
 * bitmaps that change as it plays (a SurfaceTexture's three, SurfaceTexture.meglerPostRgba): each was kept as first
 * drawn, then drawn from a slot, and its first frame stayed among the kept, 3.5 MB at 720x1280, until 48 MB of them
 * pushed it out. Facebook keeps a video's SurfaceTexture when its view goes, and the graphics driver's 32 MB blocks of
 * write-combined memory grew 3 -> 5 -> 6 -> 7 as its feed's videos came (0.1.0.950, HP Elite x3), never given back.
 */
void forgetKept(uint32_t id, uint32_t version) {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.keptMutex);
    auto found = s.kept.find(id);
    if (found == s.kept.end() || found->second.version == version) return;
    s.keptBytes -= found->second.bytes;
    s.kept.erase(found);
}

// Repeated versions of one large source should not allocate a GPU texture
// every frame. Keep this texture private to the drawing canvas: global kept
// images may still be referenced by other contexts or long-lived shaders.
Ref<ID2D1Bitmap1> bitmapForDrawing(Canvas& cv, const megler_gfx_image& image) {
    const uint64_t pixels = uint64_t(image.width) * uint64_t(image.height);
    const GpuDevice* const d = cv.gc ? cv.gc->dev : nullptr;
    if (!image.id || pixels < 256 * 256 || pixels > (4u << 20) / 4) return keptBitmap(d, image);
    Canvas::Changing* slot = nullptr;
    for (Canvas::Changing& c : cv.changing)
        if (c.id == image.id && c.w == image.width && c.h == image.height) slot = &c;
    if (!slot) {
        // Not seen here before: the least recently drawn one's place is its, for the versions after this one.
        slot = &cv.changing[0];
        for (Canvas::Changing& c : cv.changing)
            if (c.used < slot->used) slot = &c;
        *slot = Canvas::Changing();
        slot->id = image.id;
        slot->version = image.version;
        slot->w = image.width;
        slot->h = image.height;
        slot->used = ++cv.changingClock;
        return keptBitmap(d, image);
    }
    slot->used = ++cv.changingClock;
    if (slot->bitmap && slot->version == image.version) return slot->bitmap;
    if (!slot->bitmap && slot->version == image.version) return keptBitmap(d, image);
    forgetKept(image.id, image.version);
    const uint64_t started = ticksNow();
    HRESULT hr;
    if (slot->bitmap) {
        // CopyFromMemory flushes a pending batch using this image before its
        // contents change, preserving earlier drawings in this same context.
        hr = slot->bitmap->CopyFromMemory(nullptr, image.pixels, UINT32(image.stride));
    } else {
        hr = cv.gc->dc->CreateBitmap(D2D1::SizeU(UINT32(image.width), UINT32(image.height)), image.pixels, UINT32(image.stride),
            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f),
            slot->bitmap.put());
    }
    G().uploadTicks += ticksNow() - started;
    ++G().uploads;
    G().uploadPixels += pixels;
    if (SUCCEEDED(hr)) {
        slot->version = image.version;
        return slot->bitmap;
    }
    slot->bitmap.reset();
    return keptBitmap(d, image);
}

/// The part `part` (whole pixels) of an image, `src` of it stretched onto
/// `dst` through the canvas's matrix, onto a surface on the graphics
/// processor that is drawing, under the canvas's clip: from the kept bitmap,
/// a part of it through an image brush that is the part alone, its edge
/// pixels going on beyond it, so that nothing outside the part shows; with a
/// colour filter, a copy of the part made what the paint's alpha and the
/// filter make it, as in memory.
/// The context's image brush over the kept bitmap's part `part`, placed so that `src` of the image lands on `dst` (the
/// drawing's coordinates), its edge pixels going on beyond the part. Null when it cannot be made.
ID2D1ImageBrush* keptBrush(GpuContext& gc, ID2D1Bitmap1* kept, const Box& part, const float* src, const float* dst, float opacity,
                           D2D1_INTERPOLATION_MODE interpolation) {
    const D2D1_RECT_F within = D2D1::RectF(float(part.l), float(part.t), float(part.r), float(part.b));
    // (An image brush's own coordinates have the source rectangle's corner at their origin, as a brush over a copy of the
    // part would.)
    const float sx = (dst[2] - dst[0]) / (src[2] - src[0]), sy = (dst[3] - dst[1]) / (src[3] - src[1]);
    const Matrix3x2F placed =
        Matrix3x2F::Translation(float(part.l) - src[0], float(part.t) - src[1]) * Matrix3x2F::Scale(sx, sy) * Matrix3x2F::Translation(dst[0], dst[1]);
    if (!gc.imageBrush) {
        const HRESULT hr = gc.dc->CreateImageBrush(kept, D2D1::ImageBrushProperties(within, D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, interpolation),
                                                   D2D1::BrushProperties(opacity, placed), gc.imageBrush.put());
        if (FAILED(hr)) {
            gpuFailed("ID2D1DeviceContext::CreateImageBrush", hr, gc.dev);
            gc.imageBrush.reset();
            return nullptr;
        }
    } else {
        gc.imageBrush->SetImage(kept);
        gc.imageBrush->SetSourceRectangle(&within);
        gc.imageBrush->SetInterpolationMode(interpolation);
        gc.imageBrush->SetTransform(placed);
        gc.imageBrush->SetOpacity(opacity);
    }
    return gc.imageBrush.get();
}

bool gpuBitmapOn(Surface& s, Canvas& cv, const megler_gfx_image& image, const Box& part, const float* src, const float* dst, const megler_gfx_paint& paint) {
    const bool filtered = paint.filter_mode >= 0, filterBitmap = (paint.flags & MEGLER_GFX_FILTER_BITMAP) != 0;
    const D2D1_RECT_F from = D2D1::RectF(src[0] - float(part.l), src[1] - float(part.t), src[2] - float(part.l), src[3] - float(part.t));
    const D2D1_RECT_F onto = D2D1::RectF(dst[0], dst[1], dst[2], dst[3]);
    const D2D1_BITMAP_INTERPOLATION_MODE sampling = filterBitmap ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
    const D2D1_INTERPOLATION_MODE interpolation = filterBitmap ? D2D1_INTERPOLATION_MODE_LINEAR : D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
    // (Through a filter the kept copy is the tinted one, the paint's alpha in it already.)
    const float opacity = filtered ? 1.0f : float(paint.color >> 24) / 255.0f;
    Ref<ID2D1Bitmap1> kept = filtered ? keptTinted(cv.gc ? cv.gc->dev : nullptr, image, paint) : bitmapForDrawing(cv, image);
    const Clip& clip = cv.clip();
    const Box lands = coverOf(cv.matrix, dst[0], dst[1], dst[2], dst[3], 1);
    // Under a rounded rectangle's clip, a kept bitmap that reaches its corners (an album's cover in a rounded tile) is filled
    // through it with the image brush: no layer (Clip::round, fillThroughRound). Off its corners the box alone clips it.
    if (kept && s.gc && clip.round && !clip.offCorners(lands)) {
        if (ID2D1ImageBrush* brush = keptBrush(*s.gc, kept.get(), part, src, dst, opacity, interpolation)) {
            const bool done = fillThroughRound(s, clip, cv.matrix, onto, brush);
            brush->SetImage(nullptr);
            if (done) return true;
        }
    }
    s.useClip(clip, &lands);
    s.setMatrix(cv.matrix);
    s.rt->SetAntialiasMode((paint.flags & MEGLER_GFX_ANTI_ALIAS) ? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE : D2D1_ANTIALIAS_MODE_ALIASED);
    const bool whole = part.l == 0 && part.t == 0 && part.r == image.width && part.b == image.height;
    // Use explicit texture coordinates for unscaled atlas cells. The
    // WP8.1 image brush can sample a different cell at a nonzero origin.
    if (phone81 && kept && !whole && src[2] - src[0] == dst[2] - dst[0] && src[3] - src[1] == dst[3] - dst[1] &&
        src[0] == part.l && src[1] == part.t && src[2] == part.r && src[3] == part.b) {
        const auto cell = D2D1::RectF(src[0], src[1], src[2], src[3]);
        s.rt->DrawBitmap(kept.get(), &onto, opacity, sampling, &cell);
        return true;
    }
    if (kept && whole) {
        s.rt->DrawBitmap(kept.get(), &onto, opacity, sampling, &from);
        return true;
    }
    if (!kept) {
        // (An upload for this drawing alone, counted with the others in the log's line.)
        const uint64_t started = ticksNow();
        Ref<ID2D1Bitmap> copy = bitmapCopy(s, image, part, filtered ? &paint : nullptr, cv.tint);
        G().uploadTicks += ticksNow() - started;
        ++G().uploads;
        G().uploadPixels += uint64_t(part.width()) * uint64_t(part.height());
        if (!copy) return false;
        s.rt->DrawBitmap(copy.get(), &onto, opacity, sampling, &from);
        return true;
    }
    ID2D1ImageBrush* brush = keptBrush(*s.gc, kept.get(), part, src, dst, opacity, interpolation);
    if (!brush) return false;
    s.rt->FillRectangle(onto, brush);
    // (The brush lets go of the bitmap, which may be dropped from the kept ones: Direct2D holds what it still has to draw.)
    brush->SetImage(nullptr);
    return true;
}

void drawBitmap(void*, void* canvas, const megler_gfx_image* image, const float* src, const float* dst, const megler_gfx_paint* given) {
    Canvas* cv = canvasOf(canvas);
    if (!cv || !image || !image->pixels || !src || !dst || !given || image->width <= 0 || image->height <= 0 || image->stride < image->width * 4) return;
    guarded("draw_bitmap", [&] {
        const megler_gfx_paint fixed = checked(*given);
        const megler_gfx_paint* paint = &fixed;
        if (!sane(src[0], src[1], src[2], src[3]) || !sane(dst[0], dst[1], dst[2], dst[3])) return;
        // (gfx-profile's: the pixels it covers, before the canvas's matrix)
        tlProfileAmount += uint64_t(std::fabs((dst[2] - dst[0]) * (dst[3] - dst[1])));
        Surface* target = cv->target();
        if (!target || cv->clip().box.empty()) return;
        if (!(src[2] > src[0]) || !(src[3] > src[1]) || !(dst[2] > dst[0]) || !(dst[3] > dst[1])) return;
        // The whole pixels of the image the part touches: Direct2D is shown those alone, so nothing outside them can show at an edge.
        Box part;
        part.l = std::max(0, floorPixel(src[0]));
        part.t = std::max(0, floorPixel(src[1]));
        part.r = std::min(image->width, ceilPixel(src[2]));
        part.b = std::min(image->height, ceilPixel(src[3]));
        if (part.empty()) return;
        const D2D1_RECT_F from = D2D1::RectF(src[0] - float(part.l), src[1] - float(part.t), src[2] - float(part.l), src[3] - float(part.t));
        const D2D1_RECT_F onto = D2D1::RectF(dst[0], dst[1], dst[2], dst[3]);
        const bool smoothEdges = (paint->flags & MEGLER_GFX_ANTI_ALIAS) != 0, filterBitmap = (paint->flags & MEGLER_GFX_FILTER_BITMAP) != 0;
        const D2D1_BITMAP_INTERPOLATION_MODE sampling = filterBitmap ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR;

        Ink ink;
        ink.kind = Ink::rectangle;
        ink.box = onto;
        ink.l = dst[0];
        ink.t = dst[1];
        ink.r = dst[2];
        ink.b = dst[3];
        ink.smooth = smoothEdges;
        if (paint->shadow_radius > 0 && (paint->shadow_color >> 24) != 0) {
            note("bitmap-shadow", "a shadow under a bitmap is that of its rectangle, not of its own shape (said once)");
            drawShadow(*cv, *target, ink, *paint);
        }

        if (paint->blend == MEGLER_GFX_BLEND_SRC_OVER && target->gc) {
            if (!target->begin() || !gpuBitmapOn(*target, *cv, *image, part, src, dst, *paint)) return;
            Box drawn = inkCover(ink, cv->matrix);
            drawn.intersect(cv->clip().box);
            target->drew(drawn);
            ++G().direct;
            return;
        }
        if (target->gc) {
            // Another transfer mode, on the graphics processor: the bitmap drawn so into a work surface under the clip (its
            // colours times its rectangle's coverage), the rectangle's coverage in white where the mode needs it, and the two
            // put on by Direct2D's effects.
            Box box = inkCover(ink, cv->matrix);
            box.intersect(cv->clip().box);
            box.intersect(target->bounds());
            if (box.empty()) return;
            const bool keeps = keepsUncovered(paint->blend);
            Surface* c = keeps ? nullptr : gpuCoverage(*cv, ink, box, true, Canvas::workC);
            Surface* s = keeps || c ? workSurface(*cv, Canvas::workA, box) : nullptr;
            ++G().effectsBy[State::whyBitmapMode];
            if (s && gpuBitmapOn(*s, *cv, *image, part, src, dst, *paint) && gpuPut(*cv, *target, box, s->gpu.get(), c ? c->gpu.get() : nullptr, paint->blend))
                return;
        }

        if (paint->blend == MEGLER_GFX_BLEND_SRC_OVER) {
            // Direct2D lays it over the picture. A colour filter is done to the copy's pixels first, the paint's alpha with it.
            const bool filtered = paint->filter_mode >= 0;
            const uint8_t* imageFirst = static_cast<const uint8_t*>(image->pixels);
            const uint8_t* imageLast = imageFirst + size_t(image->height) * size_t(image->stride);
            const bool overlaps = imageFirst < target->px + size_t(target->h) * size_t(target->stride) && target->px < imageLast;
            const bool share = !filtered && !overlaps && !G().copying && int64_t(part.width()) * int64_t(part.height()) >= sharedFromPixels;
            if (!target->begin()) return;
            Ref<ID2D1Bitmap> bitmap;
            if (share) {
                Ref<IWICBitmapLock> lock;
                lock.attach(new MemoryLock(const_cast<uint8_t*>(imageFirst) + size_t(part.t) * size_t(image->stride) + size_t(part.l) * 4, UINT(part.width()),
                                           UINT(part.height()), UINT(image->stride)));
                const D2D1_BITMAP_PROPERTIES properties =
                    D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
                const HRESULT hr = target->rt->CreateSharedBitmap(__uuidof(IWICBitmapLock), lock.get(), &properties, bitmap.put());
                if (FAILED(hr)) {
                    note("shared-bitmap", "Direct2D would not share a bitmap's memory (0x%08lX): large bitmaps are copied for each drawing (said once)",
                         static_cast<unsigned long>(hr));
                    bitmap.reset();
                }
            }
            const bool shared = bool(bitmap);
            if (!bitmap) bitmap = bitmapCopy(*target, *image, part, filtered ? paint : nullptr, cv->tint);
            if (!bitmap) return;
            target->useClip(cv->clip());
            target->setMatrix(cv->matrix);
            target->rt->SetAntialiasMode(smoothEdges ? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE : D2D1_ANTIALIAS_MODE_ALIASED);
            target->rt->DrawBitmap(bitmap.get(), &onto, filtered ? 1.0f : float(paint->color >> 24) / 255.0f, sampling, &from);
            // What was shared is read when Direct2D draws, which is at EndDraw: before the memory is anyone else's again.
            if (shared) target->end();
            ++G().direct;
            return;
        }

        // Another transfer mode: the image's colours over the whole of the pixels the rectangle touches (as a brush, whose
        // edge pixels go on), the rectangle in white for the coverage, and the two put onto the picture here.
        Box box = inkCover(ink, cv->matrix);
        box.intersect(cv->clip().box);
        box.intersect(target->bounds());
        if (box.empty()) return;
        target->end();
        Surface& colours = cv->source;
        if (!colours.allocate(box) || !colours.begin()) return;
        Ref<ID2D1Bitmap> bitmap = bitmapCopy(colours, *image, part, nullptr, cv->tint);
        Ref<ID2D1BitmapBrush> brush;
        if (!bitmap) return;
        HRESULT hr = colours.rt->CreateBitmapBrush(bitmap.get(), D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, sampling), brush.put());
        if (FAILED(hr)) {
            failed("ID2D1RenderTarget::CreateBitmapBrush", hr);
            colours.end();
            return;
        }
        const float sx = (dst[2] - dst[0]) / (src[2] - src[0]), sy = (dst[3] - dst[1]) / (src[3] - src[1]);
        brush->SetTransform(Matrix3x2F::Translation(float(part.l) - src[0], float(part.t) - src[1]) * Matrix3x2F::Scale(sx, sy) *
                            Matrix3x2F::Translation(dst[0], dst[1]) * cv->matrix);
        colours.rt->SetTransform(Matrix3x2F::Translation(float(-box.l), float(-box.t)));
        colours.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        colours.rt->FillRectangle(D2D1::RectF(float(box.l), float(box.t), float(box.r), float(box.b)), brush.get());
        colours.end();
        const Surface* cover = inkCoverage(*cv, ink, box, true);
        if (!cover) return;
        Source source;
        source.pixels = &colours;
        source.alpha = paint->color >> 24;
        source.filterMode = paint->filter_mode;
        source.filter = premultiplied(paint->filter_color);
        compose(*target, box, source, cover, paint->blend);
        ++G().composed;
    });
}

// Draw a current bitmap canvas directly. The source remains dirty in memory:
// only a later CPU reader needs flush/pull. Submit both contexts before either
// canvas can be changed or returned to the pool.
bool drawCanvas(void*, void* canvas, void* source, const float* src, const float* dst, const megler_gfx_paint* given) {
    Canvas* cv = canvasOf(canvas);
    Canvas* from = canvasOf(source);
    if (!cv || !from || cv == from || !src || !dst || !given) return false;
    bool drawn = false;
    guarded("draw_canvas", [&] {
        if (!cv->gc || !from->gc || cv->gc->dev != from->gc->dev || !gpuCurrent(cv->gc->dev) || !from->base.gpu) return;
        for (const Level& level : from->levels) if (level.isLayer) return;
        const bool crop = src[0] != 0 || src[1] != 0 || src[2] != float(from->memoryW) || src[3] != float(from->memoryH);
        // Only a simple unscaled blit can sample this subrectangle directly.
        if (crop && (!phone81 || given->blend != MEGLER_GFX_BLEND_SRC_OVER || given->filter_mode >= 0 ||
                     !sane(src[0], src[1], src[2], src[3]) || src[0] < 0 || src[1] < 0 ||
                     src[2] > from->memoryW || src[3] > from->memoryH ||
                     src[2] - src[0] != dst[2] - dst[0] || src[3] - src[1] != dst[3] - dst[1])) return;
        if (!sane(dst[0], dst[1], dst[2], dst[3]) || !(dst[2] > dst[0]) || !(dst[3] > dst[1])) return;
        const megler_gfx_paint paint = checked(*given);
        if (paint.shadow_radius > 0 && (paint.shadow_color >> 24)) return;
        Surface* target = cv->target();
        if (!target || !target->gc) return;
        Ink ink;
        ink.kind = Ink::rectangle;
        ink.box = D2D1::RectF(dst[0], dst[1], dst[2], dst[3]);
        ink.l = dst[0]; ink.t = dst[1]; ink.r = dst[2]; ink.b = dst[3];
        ink.smooth = (paint.flags & MEGLER_GFX_ANTI_ALIAS) != 0;
        Box box = inkCover(ink, cv->matrix);
        box.intersect(cv->clip().box);
        box.intersect(target->bounds());
        if (box.empty()) { drawn = true; return; }
        from->base.end();
        if (!from->base.memAhead.empty()) {
            from->base.upload(from->base.memAhead);
            from->base.memAhead = Box();
        }
        from->base.unbind();
        GpuContext& g = *cv->gc;
        if (crop) {
            const auto area = D2D1::RectF(src[0], src[1], src[2], src[3]);
            const auto mode = paint.flags & MEGLER_GFX_FILTER_BITMAP ?
                D2D1_BITMAP_INTERPOLATION_MODE_LINEAR : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
            if (!target->begin()) return;
            target->useClip(cv->clip());
            target->setMatrix(cv->matrix);
            target->rt->DrawBitmap(from->base.gpu.get(), &ink.box, float(paint.color >> 24) / 255.0f, mode, &area);
            target->drew(box);
            g.finish(State::endOther);
            ++G().direct;
            drawn = true;
            return;
        }
        Ref<ID2D1Image> image(from->base.gpu);
        const unsigned alpha = paint.color >> 24;
        if (alpha < 255) {
            ID2D1Effect* opacity = g.effect(GpuContext::opacity);
            if (!opacity) return;
            const float k = float(alpha) / 255.0f;
            opacity->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, D2D1::Matrix5x4F(k, 0, 0, 0, 0, k, 0, 0, 0, 0, k, 0, 0, 0, 0, k, 0, 0, 0, 0));
            opacity->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, matrixAsItStands);
            opacity->SetInput(0, image.get());
            image.reset();
            opacity->GetOutput(image.put());
        }
        if (paint.filter_mode >= 0) image = filtered(g, image.get(), paint.filter_mode, paint.filter_color);
        if (!image) return;
        const auto interpolation = (paint.flags & MEGLER_GFX_FILTER_BITMAP) ? D2D1_INTERPOLATION_MODE_LINEAR : D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
        Ref<ID2D1ImageBrush> brush;
        const Matrix3x2F placement = Matrix3x2F::Scale((dst[2] - dst[0]) / src[2], (dst[3] - dst[1]) / src[3]) * Matrix3x2F::Translation(dst[0], dst[1]);
        const HRESULT hr = g.dc->CreateImageBrush(image.get(),
            D2D1::ImageBrushProperties(D2D1::RectF(src[0], src[1], src[2], src[3]), D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, interpolation),
            D2D1::BrushProperties(1.0f, placement), brush.put());
        if (FAILED(hr)) return;
        auto put = [&](Surface& s) {
            if (!s.begin()) return false;
            s.useClip(cv->clip());
            s.setMatrix(cv->matrix);
            s.rt->SetAntialiasMode(ink.smooth ? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE : D2D1_ANTIALIAS_MODE_ALIASED);
            s.rt->FillRectangle(ink.box, brush.get());
            s.drew(box);
            return true;
        };
        if (paint.blend == MEGLER_GFX_BLEND_SRC_OVER) {
            if (!put(*target)) return;
            ++G().direct;
        } else {
            const bool keeps = keepsUncovered(paint.blend);
            Surface* cover = keeps ? nullptr : gpuCoverage(*cv, ink, box, true, Canvas::workC);
            Surface* colours = keeps || cover ? workSurface(*cv, Canvas::workA, box) : nullptr;
            ++G().effectsBy[State::whyCanvas];
            if (!colours || !put(*colours) || !gpuPut(*cv, *target, box, colours->gpu.get(), cover ? cover->gpu.get() : nullptr, paint.blend)) return;
        }
        g.finish(State::endOther);
        drawn = true;
    });
    return drawn;
}

// MARK: megler_gfx_host: shaders

/// Whether canvases are made on the graphics processor now: where a shader's
/// first brush is made, at once, so that one that cannot be is NULL.
inline bool drawingOnGpu() { return G().gpu && !gpuGone(); }

void* shaderLinear(void*, float x0, float y0, float x1, float y1, const uint32_t* colors, const float* positions, int count, int tile) {
    Shader* made = nullptr;
    guarded("shader_linear", [&] {
        if (!started() || !colors || count < 1 || !sane(x0, y0, x1, y1)) return;
        std::unique_ptr<Shader> s(new Shader());
        s->kind = Shader::linear;
        s->stops = stopsOf(colors, positions, count, &s->opaque);
        s->extend = extendOf(tile);
        s->from = D2D1::Point2F(x0, y0);
        s->to = D2D1::Point2F(x1, y1);
        if (!s->brushFor(drawingOnGpu())) return;
        made = s.release();
    });
    return made;
}

void* shaderRadial(void*, float cx, float cy, float radius, const uint32_t* colors, const float* positions, int count, int tile) {
    Shader* made = nullptr;
    guarded("shader_radial", [&] {
        if (!started() || !colors || count < 1 || !sane(cx) || !sane(cy) || !sane(radius)) return;
        std::unique_ptr<Shader> s(new Shader());
        s->kind = Shader::radial;
        s->stops = stopsOf(colors, positions, count, &s->opaque);
        s->extend = extendOf(tile);
        s->from = D2D1::Point2F(cx, cy);
        s->radius = radius > 0 ? radius : 0.001f;
        if (!s->brushFor(drawingOnGpu())) return;
        made = s.release();
    });
    return made;
}

void* shaderSweep(void*, float cx, float cy, const uint32_t* colors, const float* positions, int count) {
    Shader* made = nullptr;
    guarded("shader_sweep", [&] {
        if (!started() || !colors || count < 1 || !sane(cx) || !sane(cy)) return;
        std::unique_ptr<Shader> s(new Shader());
        s->kind = Shader::sweep;
        s->cx = cx;
        s->cy = cy;
        std::vector<float> even;
        if (!positions) {
            for (int i = 0; i < count; i++) even.push_back(count > 1 ? float(i) / float(count - 1) : 0);
            positions = even.data();
        }
        s->table.resize(1024);
        s->opaque = true;
        for (int i = 0; i < 1024; i++) {
            const uint32_t c = gradientAt(colors, positions, count, (float(i) + 0.5f) / 1024.0f);
            if ((c >> 24) != 255) s->opaque = false;
            s->table[size_t(i)] = premultiplied(c);
        }
        made = s.release();
    });
    return made;
}

void* shaderBitmap(void*, const megler_gfx_image* image, int tile) {
    Shader* made = nullptr;
    guarded("shader_bitmap", [&] {
        if (!started() || !image || !image->pixels || image->width <= 0 || image->height <= 0 || image->stride < image->width * 4) return;
        std::unique_ptr<Shader> s(new Shader());
        s->kind = Shader::bitmap;
        s->extend = extendOf(tile);
        // (The copy the shader keeps: it does not follow the bitmap afterwards. On the graphics processor the kept bitmap
        // of this version is it, shared with draw_bitmap and with other shaders of the same bitmap.)
        s->width = image->width;
        s->height = image->height;
        s->pixels.resize(size_t(image->width) * size_t(image->height));
        for (int y = 0; y < image->height; y++)
            memcpy(s->pixels.data() + size_t(y) * size_t(image->width), static_cast<const uint8_t*>(image->pixels) + size_t(y) * size_t(image->stride),
                   size_t(image->width) * 4);
        if (drawingOnGpu()) {
            const GpuDevice* d = gpuDev();
            if (Ref<ID2D1Bitmap1> kept = keptBitmap(d, *image)) {
                const HRESULT hr = d->resource->CreateBitmapBrush(
                    kept.get(), D2D1::BitmapBrushProperties(s->extend, s->extend, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR), s->bitmapBrushes[1].put());
                if (SUCCEEDED(hr)) s->brushes[1] = Ref<ID2D1Brush>(s->bitmapBrushes[1]);
                else s->bitmapBrushes[1].reset();
                s->brushDev = d;
            }
        }
        if (!s->brushFor(drawingOnGpu())) return;
        s->opaque = true;
        for (int y = 0; y < image->height && s->opaque; y++) {
            const uint32_t* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(image->pixels) + size_t(y) * size_t(image->stride));
            for (int x = 0; x < image->width; x++)
                if ((row[x] >> 24) != 255) {
                    s->opaque = false;
                    break;
                }
        }
        made = s.release();
    });
    return made;
}

void shaderMatrix(void*, void* shader, const float* m) {
    Shader* s = shaderOf(shader);
    if (!s) return;
    for (int i = 0; m && i < 6; i++)
        if (!std::isfinite(m[i])) return;
    std::lock_guard<std::mutex> lock(s->mutex);
    s->local = m ? Matrix3x2F(m[0], m[3], m[1], m[4], m[2], m[5]) : Matrix3x2F::Identity();
}

void shaderFree(void*, void* shader) {
    Shader* s = shaderOf(shader);
    if (!s) return;
    s->magic = 0;
    delete s;
}

// MARK: Typefaces

/// A face: a family of a font collection at a weight, upright or italic.
/// DirectWrite picks the family's nearest font and makes up what the family
/// lacks (a bold, a slant). Never freed: megler.Gfx has no call for it.
struct Typeface {
    uint32_t magic = faceMagic;
    Ref<IDWriteFontCollection> collection; // null: the system's
    std::wstring family;
    int weight = 400;
    bool italic = false;
    DWRITE_FONT_STRETCH stretch = DWRITE_FONT_STRETCH_NORMAL;
    Ref<IDWriteTextFormat> format;
    // The face's vertical measures for an em of 1, y down from the baseline (megler.h, text_metrics).
    float top = -1, ascent = -0.8f, descent = 0.2f, bottom = 0.25f, leading = 0;
};

Typeface* faceOf(void* handle) {
    Typeface* f = static_cast<Typeface*>(handle);
    if (f && f->magic == faceMagic) return f;
    return G().defaultFace;
}

bool familyExists(IDWriteFontCollection* collection, const wchar_t* name) {
    UINT32 index = 0;
    BOOL exists = FALSE;
    return collection && SUCCEEDED(collection->FindFamilyName(name, &index, &exists)) && exists;
}

/// A font's ascent, descent and line gap as Android reads them, which is
/// FreeType's way: the 'hhea' table's, unless the font says its typographic
/// ones are to be used (the OS/2 table's fsSelection, bit 7) or 'hhea' has
/// none. DirectWrite's own are Windows': the OS/2 table's winAscent and
/// winDescent, which for Roboto make a line an eighth taller than it is on
/// Android (26.4 for an em of 20, where Android has 23.4). Leaves the face
/// as it is where the font has no such table.
void androidLineMeasures(IDWriteFontFace* fontFace, float em, Typeface& face) {
    struct Table {
        IDWriteFontFace* from;
        const uint8_t* bytes = nullptr;
        UINT32 size = 0;
        void* context = nullptr;
        Table(IDWriteFontFace* fontFace, UINT32 tag) : from(fontFace) {
            const void* data = nullptr;
            BOOL exists = FALSE;
            if (SUCCEEDED(from->TryGetFontTable(tag, &data, &size, &context, &exists)) && exists) bytes = static_cast<const uint8_t*>(data);
            else size = 0;
        }
        ~Table() {
            if (bytes) from->ReleaseFontTable(context);
        }
        int16_t at(UINT32 offset) const { return int16_t(uint16_t(bytes[offset] << 8 | bytes[offset + 1])); }
    };
    {
        const Table os2(fontFace, DWRITE_MAKE_OPENTYPE_TAG('O', 'S', '/', '2'));
        if (os2.size >= 64 && (uint16_t(os2.at(62)) & 0x80)) return; // typographic measures: what DirectWrite has given already
    }
    const Table hhea(fontFace, DWRITE_MAKE_OPENTYPE_TAG('h', 'h', 'e', 'a'));
    if (hhea.size < 10) return;
    const int ascender = hhea.at(4), descender = hhea.at(6), gap = hhea.at(8);
    if (ascender <= 0 || descender > 0 || (ascender == 0 && descender == 0)) return;
    face.ascent = -float(ascender) / em;
    face.descent = -float(descender) / em;
    face.leading = gap > 0 ? float(gap) / em : 0;
}

/// A face of `family` in `collection` (null: the system's), with its text
/// format and its measures. Null when DirectWrite will not make the format.
Typeface* makeFace(IDWriteFontCollection* collection, const std::wstring& family, int weight, bool italic, DWRITE_FONT_STRETCH stretch) {
    State& s = G();
    std::unique_ptr<Typeface> face(new Typeface());
    if (collection) {
        face->collection.attach(collection);
        collection->AddRef();
    }
    face->family = family;
    face->weight = weight < 1 ? 1 : weight > 999 ? 999 : weight;
    face->italic = italic;
    face->stretch = stretch;
    const DWRITE_FONT_STYLE style = italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
    HRESULT hr = s.dwrite->CreateTextFormat(family.c_str(), collection, DWRITE_FONT_WEIGHT(face->weight), style, stretch, 16.0f, s.locale.c_str(), face->format.put());
    if (FAILED(hr)) {
        failed("IDWriteFactory::CreateTextFormat", hr);
        return nullptr;
    }
    face->format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    // The measures of the font DirectWrite will take for it.
    IDWriteFontCollection* from = collection ? collection : s.systemFonts.get();
    UINT32 index = 0;
    BOOL exists = FALSE;
    Ref<IDWriteFontFamily> fontFamily;
    Ref<IDWriteFont> font;
    if (from && SUCCEEDED(from->FindFamilyName(family.c_str(), &index, &exists)) && exists && SUCCEEDED(from->GetFontFamily(index, fontFamily.put())) &&
        SUCCEEDED(fontFamily->GetFirstMatchingFont(DWRITE_FONT_WEIGHT(face->weight), stretch, style, font.put()))) {
        DWRITE_FONT_METRICS m = {};
        font->GetMetrics(&m);
        if (m.designUnitsPerEm) {
            const float em = float(m.designUnitsPerEm);
            face->ascent = -float(m.ascent) / em;
            face->descent = float(m.descent) / em;
            face->leading = m.lineGap > 0 ? float(m.lineGap) / em : 0;
            Ref<IDWriteFontFace> fontFace;
            if (SUCCEEDED(font->CreateFontFace(fontFace.put()))) androidLineMeasures(fontFace.get(), em, *face);
            face->top = face->ascent;
            face->bottom = face->descent;
            // The highest and lowest any glyph reaches: the face's glyph box, where DirectWrite tells it.
            if (Ref<IDWriteFont1> font1 = font.as<IDWriteFont1>()) {
                DWRITE_FONT_METRICS1 m1 = {};
                font1->GetMetrics(&m1);
                if (m1.glyphBoxTop > m1.glyphBoxBottom) {
                    face->top = std::min(face->ascent, -float(m1.glyphBoxTop) / em);
                    face->bottom = std::max(face->descent, -float(m1.glyphBoxBottom) / em);
                }
            }
        }
    }
    return face.release();
}

/// The system's family for one of Android's: the name itself when the phone
/// has a family called that, else the first there is of a few of the kind.
std::wstring systemFamily(const char* family, int generic) {
    State& s = G();
    std::wstring wide;
    for (const char* at = family ? family : ""; *at; at++) wide += wchar_t(static_cast<unsigned char>(*at) < 0x80 ? *at : L'?');
    if (!wide.empty() && familyExists(s.systemFonts.get(), wide.c_str())) return wide;
    static const wchar_t* const sans[] = {L"Segoe UI", L"Segoe WP", L"Arial", L"Verdana", nullptr};
    static const wchar_t* const serif[] = {L"Times New Roman", L"Georgia", L"Cambria", nullptr};
    static const wchar_t* const mono[] = {L"Consolas", L"Courier New", L"Lucida Console", nullptr};
    static const wchar_t* const hand[] = {L"Segoe Script", L"Segoe Print", L"Comic Sans MS", nullptr};
    static const wchar_t* const casual[] = {L"Comic Sans MS", L"Segoe Print", nullptr};
    const std::string name = family ? family : "";
    const wchar_t* const* list = generic == MEGLER_GFX_MONOSPACE ? mono : generic == MEGLER_GFX_SERIF ? serif : sans;
    if (name.find("cursive") != std::string::npos) list = hand;
    else if (name.find("casual") != std::string::npos) list = casual;
    for (int pass = 0; pass < 2; pass++) {
        for (const wchar_t* const* at = list; *at; at++)
            if (familyExists(s.systemFonts.get(), *at)) return *at;
        list = sans;
    }
    return L"Segoe UI";
}

// MARK: Fonts out of an app's bytes

/// A font file that is memory, for DirectWrite: the bytes stay for as long
/// as the process does (typefaces are never freed).
class MemoryFontStream final : public IDWriteFontFileStream, public Counted {
public:
    explicit MemoryFontStream(std::shared_ptr<std::vector<uint8_t>> data) : data_(std::move(data)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteFontFileStream)) {
            *out = static_cast<IDWriteFontFileStream*>(this);
            addRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return addRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return release(); }
    HRESULT STDMETHODCALLTYPE ReadFileFragment(const void** start, UINT64 offset, UINT64 size, void** context) override {
        if (context) *context = nullptr;
        if (!start || offset > data_->size() || size > data_->size() - offset) {
            if (start) *start = nullptr;
            return E_FAIL;
        }
        *start = data_->data() + size_t(offset);
        return S_OK;
    }
    void STDMETHODCALLTYPE ReleaseFileFragment(void*) override {}
    HRESULT STDMETHODCALLTYPE GetFileSize(UINT64* size) override {
        *size = data_->size();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLastWriteTime(UINT64* time) override {
        *time = 0;
        return S_OK;
    }

private:
    std::shared_ptr<std::vector<uint8_t>> data_;
};

/// A font file's key here is the number its bytes were kept under.
class MemoryFontLoader final : public IDWriteFontFileLoader, public Counted {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteFontFileLoader)) {
            *out = static_cast<IDWriteFontFileLoader*>(this);
            addRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return addRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return release(); }
    HRESULT STDMETHODCALLTYPE CreateStreamFromKey(const void* key, UINT32 keySize, IDWriteFontFileStream** stream) override {
        if (!stream) return E_POINTER;
        *stream = nullptr;
        if (!key || keySize != sizeof(uint64_t)) return E_INVALIDARG;
        uint64_t number;
        memcpy(&number, key, sizeof(number));
        std::shared_ptr<std::vector<uint8_t>> data;
        {
            State& s = G();
            std::lock_guard<std::mutex> lock(s.fontMutex);
            auto found = s.fontData.find(number);
            if (found != s.fontData.end()) data = found->second;
        }
        if (!data) return E_FAIL;
        *stream = new (std::nothrow) MemoryFontStream(std::move(data));
        return *stream ? S_OK : E_OUTOFMEMORY;
    }
};

MemoryFontLoader* fontLoader() {
    static MemoryFontLoader* const loader = new MemoryFontLoader();
    return loader;
}

/// The one file of a collection made of an app's font.
class OneFontEnumerator final : public IDWriteFontFileEnumerator, public Counted {
public:
    OneFontEnumerator(IDWriteFactory* factory, uint64_t key) : key_(key) {
        factory_.attach(factory);
        factory->AddRef();
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteFontFileEnumerator)) {
            *out = static_cast<IDWriteFontFileEnumerator*>(this);
            addRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return addRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return release(); }
    HRESULT STDMETHODCALLTYPE MoveNext(BOOL* hasCurrentFile) override {
        *hasCurrentFile = FALSE;
        if (moved_) return S_OK;
        moved_ = true;
        const HRESULT hr = factory_->CreateCustomFontFileReference(&key_, sizeof(key_), fontLoader(), file_.put());
        if (SUCCEEDED(hr)) *hasCurrentFile = TRUE;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentFontFile(IDWriteFontFile** file) override {
        *file = file_.get();
        if (!*file) return E_FAIL;
        (*file)->AddRef();
        return S_OK;
    }

private:
    Ref<IDWriteFactory> factory_;
    Ref<IDWriteFontFile> file_;
    uint64_t key_;
    bool moved_ = false;
};

class MemoryCollectionLoader final : public IDWriteFontCollectionLoader, public Counted {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteFontCollectionLoader)) {
            *out = static_cast<IDWriteFontCollectionLoader*>(this);
            addRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return addRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return release(); }
    HRESULT STDMETHODCALLTYPE CreateEnumeratorFromKey(IDWriteFactory* factory, const void* key, UINT32 keySize, IDWriteFontFileEnumerator** enumerator) override {
        if (!enumerator) return E_POINTER;
        *enumerator = nullptr;
        if (!factory || !key || keySize != sizeof(uint64_t)) return E_INVALIDARG;
        uint64_t number;
        memcpy(&number, key, sizeof(number));
        *enumerator = new (std::nothrow) OneFontEnumerator(factory, number);
        return *enumerator ? S_OK : E_OUTOFMEMORY;
    }
};

MemoryCollectionLoader* collectionLoader() {
    static MemoryCollectionLoader* const loader = new MemoryCollectionLoader();
    return loader;
}

// MARK: Android's own fonts

/// Android 9's families and the files of each, as its /system/etc/fonts.xml
/// has them. An app's layout is made for these: text in another font is
/// wider or narrower and its lines taller, and labels stop fitting. What
/// these fonts lack (other scripts, emoji) is the system's fallback, as for
/// any face.
struct AndroidFontFamily {
    const char* name;
    const wchar_t* files[13];
};
const AndroidFontFamily androidFontFamilies[] = {
    {"sans-serif",
     {L"Roboto-Regular.ttf", L"Roboto-Italic.ttf", L"Roboto-Bold.ttf", L"Roboto-BoldItalic.ttf", L"Roboto-Medium.ttf", L"Roboto-MediumItalic.ttf", L"Roboto-Light.ttf",
      L"Roboto-LightItalic.ttf", L"Roboto-Thin.ttf", L"Roboto-ThinItalic.ttf", L"Roboto-Black.ttf", L"Roboto-BlackItalic.ttf"}},
    {"sans-serif-condensed",
     {L"RobotoCondensed-Regular.ttf", L"RobotoCondensed-Italic.ttf", L"RobotoCondensed-Bold.ttf", L"RobotoCondensed-BoldItalic.ttf", L"RobotoCondensed-Medium.ttf",
      L"RobotoCondensed-MediumItalic.ttf", L"RobotoCondensed-Light.ttf", L"RobotoCondensed-LightItalic.ttf"}},
    {"serif", {L"NotoSerif-Regular.ttf", L"NotoSerif-Italic.ttf", L"NotoSerif-Bold.ttf", L"NotoSerif-BoldItalic.ttf"}},
    {"monospace", {L"DroidSansMono.ttf"}},
    {"serif-monospace", {L"CutiveMono.ttf"}},
    {"casual", {L"ComingSoon.ttf"}},
    {"cursive", {L"DancingScript-Regular.ttf", L"DancingScript-Bold.ttf"}},
    {"sans-serif-smallcaps", {L"CarroisGothicSC-Regular.ttf"}},
};
constexpr int androidFontFamilyCount = int(sizeof(androidFontFamilies) / sizeof(androidFontFamilies[0]));
static_assert(androidFontFamilyCount == int(sizeof(State::androidFamilies) / sizeof(State::AndroidFamily)), "a place in State for each of Android's families");

/// Which of Android's families a name asks for: fonts.xml's names and
/// aliases, and for any other name the kind the layer read out of it.
int androidFamilyIndex(const std::string& name, int generic) {
    const auto has = [&](const char* part) { return name.find(part) != std::string::npos; };
    if (has("condensed")) return 1;
    if (name == "serif-monospace" || has("courier")) return 4;
    if (has("monospace") || name == "monaco" || generic == MEGLER_GFX_MONOSPACE) return 3;
    if (name == "casual") return 5;
    if (name == "cursive") return 6;
    if (has("smallcaps")) return 7;
    if (generic == MEGLER_GFX_SERIF) return 2;
    return 0;
}

/// The files of one of Android's families that are in the folder.
class FolderFontEnumerator final : public IDWriteFontFileEnumerator, public Counted {
public:
    FolderFontEnumerator(IDWriteFactory* factory, int family) : family_(family) {
        factory_.attach(factory);
        factory->AddRef();
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteFontFileEnumerator)) {
            *out = static_cast<IDWriteFontFileEnumerator*>(this);
            addRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return addRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return release(); }
    HRESULT STDMETHODCALLTYPE MoveNext(BOOL* hasCurrentFile) override {
        *hasCurrentFile = FALSE;
        file_.reset();
        const AndroidFontFamily& family = androidFontFamilies[family_];
        while (next_ < int(sizeof(family.files) / sizeof(family.files[0])) && family.files[next_]) {
            const std::wstring path = G().fontFolder + L"\\" + family.files[next_++];
            // (A file that is not there is passed over: the family is what is left of it.)
            if (SUCCEEDED(factory_->CreateFontFileReference(path.c_str(), nullptr, file_.put())) && file_) {
                *hasCurrentFile = TRUE;
                break;
            }
            file_.reset();
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentFontFile(IDWriteFontFile** file) override {
        *file = file_.get();
        if (!*file) return E_FAIL;
        (*file)->AddRef();
        return S_OK;
    }

private:
    Ref<IDWriteFactory> factory_;
    Ref<IDWriteFontFile> file_;
    int family_;
    int next_ = 0;
};

/// A collection's key here is the number of one of Android's families.
class FolderCollectionLoader final : public IDWriteFontCollectionLoader, public Counted {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteFontCollectionLoader)) {
            *out = static_cast<IDWriteFontCollectionLoader*>(this);
            addRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return addRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return release(); }
    HRESULT STDMETHODCALLTYPE CreateEnumeratorFromKey(IDWriteFactory* factory, const void* key, UINT32 keySize, IDWriteFontFileEnumerator** enumerator) override {
        if (!enumerator) return E_POINTER;
        *enumerator = nullptr;
        if (!factory || !key || keySize != sizeof(int32_t)) return E_INVALIDARG;
        int32_t family;
        memcpy(&family, key, sizeof(family));
        if (family < 0 || family >= androidFontFamilyCount) return E_INVALIDARG;
        *enumerator = new (std::nothrow) FolderFontEnumerator(factory, family);
        return *enumerator ? S_OK : E_OUTOFMEMORY;
    }
};

FolderCollectionLoader* folderLoader() {
    static FolderCollectionLoader* const loader = new FolderCollectionLoader();
    return loader;
}

/// One of Android's families out of the folder of Android's fonts: its
/// collection, and what DirectWrite calls it there. Null where there is no
/// such folder or the family's files are not in it; the system's fonts then
/// stand in, and the log says so once for each family.
const State::AndroidFamily* androidFamily(int index) {
    State& s = G();
    if (s.fontFolder.empty() || index < 0 || index >= androidFontFamilyCount) return nullptr;
    std::lock_guard<std::mutex> lock(s.androidMutex);
    State::AndroidFamily& family = s.androidFamilies[index];
    if (family.tried) return family.collection ? &family : nullptr;
    family.tried = true;
    if (s.folderLoaderState == 0) {
        const HRESULT hr = s.dwrite->RegisterFontCollectionLoader(folderLoader());
        if (FAILED(hr)) failed("IDWriteFactory::RegisterFontCollectionLoader", hr);
        s.folderLoaderState = SUCCEEDED(hr) ? 1 : -1;
    }
    if (s.folderLoaderState < 0) return nullptr;
    const int32_t key = index;
    Ref<IDWriteFontCollection> collection;
    const HRESULT hr = s.dwrite->CreateCustomFontCollection(folderLoader(), &key, sizeof(key), collection.put());
    // DirectWrite sorts a family's files into families of its own by their names: the one with the most fonts is it.
    Ref<IDWriteFontFamily> most;
    UINT32 fonts = 0;
    for (UINT32 i = 0, count = SUCCEEDED(hr) && collection ? collection->GetFontFamilyCount() : 0; i < count; i++) {
        Ref<IDWriteFontFamily> one;
        if (SUCCEEDED(collection->GetFontFamily(i, one.put())) && one->GetFontCount() > fonts) {
            fonts = one->GetFontCount();
            most = std::move(one);
        }
    }
    Ref<IDWriteLocalizedStrings> names;
    UINT32 length = 0;
    if (most && SUCCEEDED(most->GetFamilyNames(names.put())) && names->GetCount() && SUCCEEDED(names->GetStringLength(0, &length))) {
        std::wstring name(size_t(length) + 1, L'\0');
        if (SUCCEEDED(names->GetString(0, &name[0], length + 1))) {
            name.resize(length);
            Ref<IDWriteFont> regular;
            if (SUCCEEDED(most->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, regular.put()))) {
                family.stretch = regular->GetStretch();
                family.family = std::move(name);
                family.collection = std::move(collection);
            }
        }
    }
    if (!family.collection) {
        say("Android's fonts for %s are not in the folder of Android's fonts: the system's stand in for them", androidFontFamilies[index].name);
        return nullptr;
    }
    return &family;
}

// MARK: A run of text, laid out

/// Some glyphs of one font in a row, as DirectWrite's layout placed them.
struct TextRun {
    Ref<IDWriteFontFace> face;
    float em = 0;
    std::vector<UINT16> glyphs;
    std::vector<FLOAT> advances;
    std::vector<DWRITE_GLYPH_OFFSET> offsets;
    float x = 0, y = 0;     // the run's own baseline origin, from the start of the whole run's baseline
    bool sideways = false;
    UINT32 bidi = 0;
    bool ownColour = false; // a layer of a colour glyph: drawn in `colour`, not the paint's
    D2D1_COLOR_F colour = {};
};

enum : uint8_t { unitBreakAfter = 1, unitSpace = 2, unitNewline = 4 };

/// One run of text in one face at one size and spacing, measured: what
/// drawing and all five measuring functions answer from. Nothing in it
/// changes once it is made, so several threads may read one.
struct Shaped {
    std::vector<float> widths;   // each code unit's advance; 0 for a unit with none of its own
    std::vector<uint8_t> flags;  // unitBreakAfter | unitSpace | unitNewline
    float width = 0;             // the advances' sum
    bool inked = false;
    float inkL = 0, inkT = 0, inkR = 0, inkB = 0; // the ink's box from the baseline's start, y down
    std::vector<TextRun> runs;   // with a colour glyph's layers in place of the glyph
    std::vector<TextRun> plain;  // the same without them: for outlines, and for coverage
    bool coloured = false;
    // The plain runs' outlines in the run's own coordinates (the baseline's start at 0, 0), made the first time its glyphs
    // are filled as outlines on the graphics processor (drawGlyphs) and kept: a run is drawn again frame after frame.
    mutable std::mutex outlineMutex;
    mutable Ref<ID2D1Geometry> outline;
    mutable bool outlineMade = false;
};

/// DirectWrite hands a layout's glyph runs to this, which keeps them.
class RunCollector final : public IDWriteTextRenderer, public Counted {
public:
    explicit RunCollector(std::vector<TextRun>* out) : out_(out) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWritePixelSnapping) || iid == __uuidof(IDWriteTextRenderer)) {
            *out = static_cast<IDWriteTextRenderer*>(this);
            addRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return addRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return release(); }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* disabled) override {
        *disabled = TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* transform) override {
        const DWRITE_MATRIX identity = {1, 0, 0, 1, 0, 0};
        *transform = identity;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* pixelsPerDip) override {
        *pixelsPerDip = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* run, const DWRITE_GLYPH_RUN_DESCRIPTION*,
                                           IUnknown*) override {
        if (!run || !run->fontFace || !run->glyphCount || !run->glyphIndices) return S_OK;
        GFX_TRY {
            TextRun kept;
            kept.face.attach(run->fontFace);
            run->fontFace->AddRef();
            kept.em = run->fontEmSize;
            kept.glyphs.assign(run->glyphIndices, run->glyphIndices + run->glyphCount);
            if (run->glyphAdvances) kept.advances.assign(run->glyphAdvances, run->glyphAdvances + run->glyphCount);
            if (run->glyphOffsets) kept.offsets.assign(run->glyphOffsets, run->glyphOffsets + run->glyphCount);
            kept.x = x;
            kept.y = y;
            kept.sideways = run->isSideways != FALSE;
            kept.bidi = run->bidiLevel;
            out_->push_back(std::move(kept));
        } GFX_CATCH(const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }

private:
    std::vector<TextRun>* out_;
};

DWRITE_GLYPH_RUN glyphRunOf(const TextRun& run) {
    DWRITE_GLYPH_RUN out = {};
    out.fontFace = run.face.get();
    out.fontEmSize = run.em;
    out.glyphCount = UINT32(run.glyphs.size());
    out.glyphIndices = run.glyphs.data();
    out.glyphAdvances = run.advances.empty() ? nullptr : run.advances.data();
    out.glyphOffsets = run.offsets.empty() ? nullptr : run.offsets.data();
    out.isSideways = run.sideways;
    out.bidiLevel = run.bidi;
    return out;
}

/// A run whose font has colour glyphs (an emoji's), as the layers DirectWrite
/// makes of it: one run for each colour, and what is not coloured as it was.
void appendColoured(Shaped& shaped, const TextRun& run) {
    State& s = G();
    Ref<IDWriteColorGlyphRunEnumerator> layers;
    if (s.dwrite2) {
        const DWRITE_GLYPH_RUN glyphRun = glyphRunOf(run);
        const HRESULT hr = s.dwrite2->TranslateColorGlyphRun(run.x, run.y, &glyphRun, nullptr, DWRITE_MEASURING_MODE_NATURAL, nullptr, 0, layers.put());
        if (FAILED(hr)) layers.reset(); // DWRITE_E_NOCOLOR: the usual answer
    }
    if (!layers) {
        shaped.runs.push_back(run);
        return;
    }
    for (;;) {
        BOOL more = FALSE;
        const DWRITE_COLOR_GLYPH_RUN* layer = nullptr;
        if (FAILED(layers->MoveNext(&more)) || !more || FAILED(layers->GetCurrentRun(&layer)) || !layer) break;
        const DWRITE_GLYPH_RUN& g = layer->glyphRun;
        if (!g.fontFace || !g.glyphCount) continue;
        TextRun kept;
        kept.face.attach(g.fontFace);
        g.fontFace->AddRef();
        kept.em = g.fontEmSize;
        kept.glyphs.assign(g.glyphIndices, g.glyphIndices + g.glyphCount);
        if (g.glyphAdvances) kept.advances.assign(g.glyphAdvances, g.glyphAdvances + g.glyphCount);
        if (g.glyphOffsets) kept.offsets.assign(g.glyphOffsets, g.glyphOffsets + g.glyphCount);
        kept.x = layer->baselineOriginX;
        kept.y = layer->baselineOriginY;
        kept.sideways = g.isSideways != FALSE;
        kept.bidi = g.bidiLevel;
        // Palette index 0xFFFF is "the text's own colour".
        if (layer->paletteIndex != 0xFFFF) {
            kept.ownColour = true;
            kept.colour.r = layer->runColor.r;
            kept.colour.g = layer->runColor.g;
            kept.colour.b = layer->runColor.b;
            kept.colour.a = layer->runColor.a;
            shaped.coloured = true;
        }
        shaped.runs.push_back(std::move(kept));
    }
}

/// Lays a run out. Null when DirectWrite will not.
std::shared_ptr<Shaped> shape(const Typeface& face, float size, float spacing, const uint16_t* text, int count) {
    State& s = G();
    auto shaped = std::make_shared<Shaped>();
    shaped->widths.assign(size_t(count), 0.0f);
    shaped->flags.assign(size_t(count), 0);
    // One run on one line: what would break a line or move to a tab stop is taken out before DirectWrite sees it. A line
    // feed and the other control characters become a zero width space, a tab a space.
    std::vector<wchar_t> clean(static_cast<size_t>(count));
    for (int i = 0; i < count; i++) {
        const uint16_t u = text[i];
        if (u == '\n') shaped->flags[size_t(i)] |= unitNewline;
        clean[size_t(i)] = u == '\t' ? L' ' : (u < 0x20 || (u >= 0x7F && u < 0xA0) || u == 0x2028 || u == 0x2029) ? wchar_t(0x200B) : wchar_t(u);
    }
    Ref<IDWriteTextLayout> layout;
    HRESULT hr = s.dwrite->CreateTextLayout(clean.data(), UINT32(count), face.format.get(), 0.0f, 0.0f, layout.put());
    if (FAILED(hr)) {
        failed("IDWriteFactory::CreateTextLayout", hr);
        return nullptr;
    }
    const DWRITE_TEXT_RANGE all = {0, UINT32(count)};
    layout->SetFontSize(size, all);
    if (spacing != 0) {
        // Half before each cluster and half after, as Android has it: a run starts half a spacing in.
        if (Ref<IDWriteTextLayout1> layout1 = layout.as<IDWriteTextLayout1>()) layout1->SetCharacterSpacing(spacing / 2, spacing / 2, 0.0f, all);
        else note("letter-spacing", "this DirectWrite has no IDWriteTextLayout1: letter spacing is not applied (said once)");
    }
    // Each cluster's advance goes to its first code unit; a line may break after a cluster's last.
    std::vector<DWRITE_CLUSTER_METRICS> clusters(static_cast<size_t>(count) + 1);
    UINT32 clusterCount = 0;
    hr = layout->GetClusterMetrics(clusters.data(), UINT32(clusters.size()), &clusterCount);
    if (FAILED(hr)) {
        failed("IDWriteTextLayout::GetClusterMetrics", hr);
        return nullptr;
    }
    int at = 0;
    float width = 0;
    for (UINT32 c = 0; c < clusterCount && at < count; c++) {
        const int length = std::max(1, int(clusters[c].length));
        const int last = std::min(count - 1, at + length - 1);
        shaped->widths[size_t(at)] = clusters[c].width;
        width += clusters[c].width;
        if (clusters[c].canWrapLineAfter) shaped->flags[size_t(last)] |= unitBreakAfter;
        if (clusters[c].isWhitespace)
            for (int k = at; k <= last; k++) shaped->flags[size_t(k)] |= unitSpace;
        at += length;
    }
    shaped->width = width;
    // The glyphs, by the layout's own drawing; and the ink's box, which DirectWrite gives as what hangs over the layout's (empty) box.
    Ref<RunCollector> collector;
    collector.attach(new RunCollector(&shaped->plain));
    hr = layout->Draw(nullptr, collector.get(), 0.0f, 0.0f);
    if (FAILED(hr)) {
        failed("IDWriteTextLayout::Draw", hr);
        return nullptr;
    }
    const float baseline = shaped->plain.empty() ? 0.0f : shaped->plain[0].y;
    for (TextRun& run : shaped->plain) run.y -= baseline;
    for (const TextRun& run : shaped->plain) appendColoured(*shaped, run);
    DWRITE_OVERHANG_METRICS over = {};
    if (!shaped->plain.empty() && SUCCEEDED(layout->GetOverhangMetrics(&over)) && over.right > -over.left && over.bottom > -over.top) {
        shaped->inked = true;
        shaped->inkL = -over.left;
        shaped->inkT = -over.top - baseline;
        shaped->inkR = over.right;
        shaped->inkB = over.bottom - baseline;
    }
    return shaped;
}

/// The runs laid out lately, by face, size, spacing and text. The framework
/// measures the same strings again and again (a layout pass measures every
/// piece of text it places, often several times), and a drawing follows.
/// Two generations: when the newer is full it becomes the older and the
/// older is dropped, so what is in use stays and what is not goes.
using TextCache = TextRunCache<Shaped>;

TextCache& textCache() {
    static TextCache* const cache = new TextCache();
    return *cache;
}

/// The run, laid out now or found. Null for no text, or when DirectWrite fails.
std::shared_ptr<Shaped> shapedRun(void* typeface, const megler_gfx_paint& paint, const uint16_t* text, int count) {
    if (!text || count <= 0 || !started()) return nullptr;
    const Typeface* face = faceOf(typeface);
    if (!face) return nullptr;
    const float size = paint.text_size > 0 && std::isfinite(paint.text_size) ? paint.text_size : 12.0f;
    const float spacing = std::isfinite(paint.letter_spacing) ? paint.letter_spacing * size : 0.0f;
    TextCache& cache = textCache();
    TextCache::Probe key(face, size, spacing, text, size_t(count));
    if (auto found = cache.lookup(key)) {
        ++G().runsReused;
        return found;
    }
    // (Outside the lock: two threads may lay the same run out at once, and one of the two is kept.)
    std::shared_ptr<Shaped> made = shape(*face, size, spacing, text, count);
    if (!made) return nullptr;
    ++G().runsShaped;
    cache.remember(key, made);
    return made;
}

inline float scaleOf(const megler_gfx_paint& paint) { return paint.text_scale_x > 0 && std::isfinite(paint.text_scale_x) ? paint.text_scale_x : 1.0f; }

/// A run's glyphs on a surface that is drawing, each run in the brush, or
/// (`ownColours`) a colour glyph's layers in their own colours at `alpha`.
void putShapedKey(const Shaped& shaped, std::vector<uint8_t>* key) {
    auto put = [key](const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        key->insert(key->end(), b, b + n);
    };
    for (const TextRun& run : shaped.plain) {
        const uintptr_t face = reinterpret_cast<uintptr_t>(run.face.get());
        const uint32_t n = uint32_t(run.glyphs.size()), na = uint32_t(run.advances.size()), no = uint32_t(run.offsets.size());
        put(&face, sizeof(face));
        put(&run.em, sizeof(run.em));
        put(&n, sizeof(n));
        put(&na, sizeof(na));
        put(&no, sizeof(no));
        if (n) put(run.glyphs.data(), n * sizeof(UINT16));
        if (na) put(run.advances.data(), na * sizeof(FLOAT));
        if (no) put(run.offsets.data(), no * sizeof(DWRITE_GLYPH_OFFSET));
    }
}

/*
 * On the graphics processor glyphs of 64 px or more (the run's size through the matrix) are filled as their outlines, not
 * drawn as glyph runs. Direct2D on the HP Elite x3's Adreno 530 (Windows 10 Mobile 15254) left such glyph runs out when
 * other drawings shared their batch: Sberbank Online's PIN pad (0.1.0.787) showed none of its 105 px digits but the 1,
 * and each digit was on the processor's picture as soon as its call ended in a batch of its own (the flag trace-text-gpu);
 * a pressed key, scaled down, showed its own digit, and the user saw digits come on other keys now and then. Filled as
 * outlines every digit is drawn, as Android draws text that big as paths. A run's outlines are made once
 * (Shaped::outline). The flag gfx-text-outline fills every glyph on the processor so, gfx-text-glyph-runs none.
 */
constexpr float outlineFromPx = 64.0f;

/// The run's outlines in its own coordinates, made the first time they are asked for and kept with it.
Ref<ID2D1Geometry> outlineOf(const Shaped& shaped) {
    std::lock_guard<std::mutex> lock(shaped.outlineMutex);
    if (!shaped.outlineMade) {
        shaped.outlineMade = true;
        shaped.outline = glyphOutlines(shaped, Matrix3x2F::Identity());
    }
    return shaped.outline;
}

/// Whether the run's glyphs are filled as outlines onto `s` through `m` (the run's coordinates to the canvas's pixels).
bool fillsOutline(const Surface& s, const Shaped& shaped, const Matrix3x2F& m, bool ownColours) {
    if (!s.gc || (ownColours && shaped.coloured)) return false;
    const int mode = G().textOutlines.load(std::memory_order_relaxed);
    if (mode != 0) return mode == 1;
    float em = 0;
    for (const TextRun& run : shaped.plain) em = std::max(em, run.em);
    return em * meanScale(m) >= outlineFromPx;
}

void drawGlyphs(Surface& s, const Ink& ink, const Matrix3x2F& world, ID2D1Brush* brush, bool ownColours, uint32_t alpha) {
    const Shaped& shaped = *ink.text;
    const Matrix3x2F m = ink.textMatrix * world;
    s.setMatrix(m);
    if (fillsOutline(s, shaped, m, ownColours)) {
        if (Ref<ID2D1Geometry> outline = outlineOf(shaped)) {
            s.rt->SetAntialiasMode(ink.smooth ? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE : D2D1_ANTIALIAS_MODE_ALIASED);
            s.rt->FillGeometry(outline.get(), brush);
            return;
        }
    }
    const std::vector<TextRun>& runs = ownColours ? shaped.runs : shaped.plain;
    for (const TextRun& run : runs) {
        const DWRITE_GLYPH_RUN glyphRun = glyphRunOf(run);
        ID2D1Brush* with = brush;
        if (ownColours && run.ownColour) {
            D2D1_COLOR_F colour = run.colour;
            colour.a *= float(alpha) / 255.0f;
            s.second->SetColor(colour);
            with = s.second.get();
        }
        s.rt->DrawGlyphRun(D2D1::Point2F(run.x, run.y), &glyphRun, with, DWRITE_MEASURING_MODE_NATURAL);
    }
}

/// The outlines of a run's glyphs as one geometry in the drawing's
/// coordinates: for text that is stroked, or thickened.
Ref<ID2D1Geometry> glyphOutlines(const Shaped& shaped, const Matrix3x2F& textMatrix) {
    State& s = G();
    std::vector<Ref<ID2D1Geometry>> parts;
    for (const TextRun& run : shaped.plain) {
        Ref<ID2D1PathGeometry> path;
        Ref<ID2D1GeometrySink> sink;
        if (FAILED(s.d2d->CreatePathGeometry(path.put())) || FAILED(path->Open(sink.put()))) continue;
        HRESULT hr = run.face->GetGlyphRunOutline(run.em, run.glyphs.data(), run.advances.empty() ? nullptr : run.advances.data(),
                                                  run.offsets.empty() ? nullptr : run.offsets.data(), UINT32(run.glyphs.size()), run.sideways, (run.bidi & 1) != 0,
                                                  sink.get());
        const HRESULT closed = sink->Close();
        if (FAILED(hr) || FAILED(closed)) continue;
        Ref<ID2D1Geometry> placed = transformed(path.get(), Matrix3x2F::Translation(run.x, run.y) * textMatrix);
        if (placed) parts.push_back(std::move(placed));
    }
    Ref<ID2D1Geometry> out;
    if (parts.empty()) return out;
    std::vector<ID2D1Geometry*> raw;
    for (const auto& part : parts) raw.push_back(part.get());
    Ref<ID2D1GeometryGroup> group;
    if (SUCCEEDED(s.d2d->CreateGeometryGroup(D2D1_FILL_MODE_WINDING, raw.data(), UINT32(raw.size()), group.put()))) out = Ref<ID2D1Geometry>(group);
    return out;
}

// MARK: megler_gfx_host: text

/// The flag trace-text (GfxHost::setTraceText): a short run of text (eight units at most) the first time it is drawn at a
/// size, 120 lines at most -- laid out or not, its glyphs, where its ink lands and the clip's box in the canvas's pixels,
/// whether the clip is a rounded rectangle the ink keeps off the corners of, how deep in saves and layers the canvas is.
void traceText(Canvas& cv, const uint16_t* text, int count, const megler_gfx_paint& paint, const Shaped* shaped, const Ink* ink) {
    State& s = G();
    if (!s.traceText.load(std::memory_order_relaxed) || count > 8 || s.textTraced.load(std::memory_order_relaxed) >= 120) return;
    std::string run;
    for (int i = 0; i < count; i++) {
        char unit[8];
        if (text[i] >= 0x20 && text[i] < 0x7F && text[i] != '"') snprintf(unit, sizeof(unit), "%c", char(text[i]));
        else snprintf(unit, sizeof(unit), "\\u%04x", unsigned(text[i]));
        run += unit;
    }
    {
        static std::set<std::string>* traced = new std::set<std::string>();
        char sized[32];
        snprintf(sized, sizeof(sized), "@%.1f", paint.text_size);
        std::lock_guard<std::mutex> lock(s.logMutex);
        if (!traced->insert(run + sized).second) return;
    }
    s.textTraced.fetch_add(1);
    const Clip& clip = cv.clip();
    int layers = 0;
    for (const Level& level : cv.levels)
        if (level.isLayer) layers++;
    if (!shaped || !ink) {
        say("text \"%s\" size %.1f: not laid out (%s), nothing drawn", run.c_str(), paint.text_size, shaped ? "no glyph runs" : "DirectWrite laid nothing out");
        return;
    }
    size_t glyphs = 0;
    for (const TextRun& r : shaped->plain) glyphs += r.glyphs.size();
    const Box lands = inkCover(*ink, cv.matrix);
    say("text \"%s\" size %.1f colour %08x: %zu glyph runs, %zu glyphs, %.1f wide; ink %d,%d to %d,%d; clip box %d,%d to %d,%d%s%s; %zu saves, %d of "
        "them layers; %s",
        run.c_str(), paint.text_size, paint.color, shaped->plain.size(), glyphs, shaped->width, lands.l, lands.t, lands.r, lands.b, clip.box.l, clip.box.t,
        clip.box.r, clip.box.b, clip.g ? (clip.round ? ", a rounded rectangle" : ", a shape") : "", clip.round ? (clip.offCorners(lands) ? " the ink keeps off the corners of" : " whose corners the ink reaches") : "",
        cv.levels.size() - 1, layers, drawsDirect(paint, nullptr, paint.style) ? "drawn by Direct2D" : "drawn another way (a mode or a shader)");
}

// MARK: The flag trace-text-gpu

/*
 * Sberbank Online's PIN pad (0.1.0.787 on the HP Elite x3) shows none of its big digits but the 1's while its canvases
 * are drawn on the graphics processor, and every one of them with gfx-software. With the flag trace-text-gpu each run of
 * eight units at most, 60 px or larger, drawn on the processor is said: the surface it went to, the clip and how it was
 * put on, the matrix, its ink's box, and how many pixels of that box are light (each colour above 200) on the
 * processor's picture before the call and after it. The box is then watched: an upload of the memory over it, and each
 * of the canvas's next three presents, say its light pixels again. 400 lines at most.
 */
struct TextWatch {
    std::string run;
    Box box;
    const Surface* surface = nullptr;
    uint64_t canvas = 0;
    int presentsLeft = 0;
};
std::mutex gTextWatchMutex;
std::vector<TextWatch> gTextWatches;

bool textGpuLine() { return G().textGpuLines.fetch_add(1) < 400; }

std::string runText(const uint16_t* text, int count) {
    std::string run;
    for (int i = 0; i < count; i++) {
        char unit[8];
        if (text[i] >= 0x20 && text[i] < 0x7F && text[i] != '"') snprintf(unit, sizeof(unit), "%c", char(text[i]));
        else snprintf(unit, sizeof(unit), "\\u%04x", unsigned(text[i]));
        run += unit;
    }
    return run;
}

/// How many pixels of `box` (the canvas's pixels) are light on the surface's picture on the processor, read back through
/// a bitmap of the box's size; -1 when it cannot be read. What the surface was drawing is ended first, as a read-back does.
int lightPixels(Surface& s, Box box) {
    box.intersect(s.bounds());
    if (box.empty()) return 0;
    if (!s.gc || !s.gpu || !gpuCurrent(s.gc->dev)) return -1;
    s.gc->finish(State::endReadBack);
    Ref<ID2D1Bitmap1> readable = takeBitmap(s.gc->dev, box.width(), box.height(), true);
    if (!readable) return -1;
    const D2D1_POINT_2U at = D2D1::Point2U(0, 0);
    const D2D1_RECT_U part = D2D1::RectU(UINT32(box.l - s.ox), UINT32(box.t - s.oy), UINT32(box.r - s.ox), UINT32(box.b - s.oy));
    int light = -1;
    if (SUCCEEDED(readable->CopyFromBitmap(&at, s.gpu.get(), &part))) {
        D2D1_MAPPED_RECT mapped = {};
        if (SUCCEEDED(readable->Map(D2D1_MAP_OPTIONS_READ, &mapped)) && mapped.bits) {
            light = 0;
            for (int y = 0; y < box.height(); y++) {
                const uint8_t* p = mapped.bits + size_t(y) * mapped.pitch;
                for (int x = 0; x < box.width(); x++, p += 4)
                    if (p[0] > 200 && p[1] > 200 && p[2] > 200) light++;
            }
            readable->Unmap();
        }
    }
    giveBitmap(std::move(readable), true, s.gc->dev);
    return light;
}

/// Whether this run is one the flag follows: short, big, and drawn now on the processor.
bool watchesText(Canvas& cv, int count, const megler_gfx_paint& paint) {
    State& s = G();
    if (!s.traceTextGpu.load(std::memory_order_relaxed) || count > 8 || !(paint.text_size >= 60) || s.textGpuLines.load() >= 400) return false;
    const Surface* target = cv.target();
    return target && target->gc && target->gpu;
}

void traceTextGpu(Canvas& cv, const uint16_t* text, int count, const megler_gfx_paint& paint, const Box& box, int before) {
    Surface* target = cv.target();
    if (!target) return;
    // (How the clip was put on, before the read-back takes it off.)
    const int pushed = target->pushed;
    const bool pushedLayer = target->pushedLayer;
    const int after = lightPixels(*target, box);
    const Clip& clip = cv.clip();
    int layers = 0;
    for (const Level& level : cv.levels)
        if (level.isLayer) layers++;
    const Matrix3x2F& m = cv.matrix;
    const std::string run = runText(text, count);
    char round[96] = "";
    if (clip.round)
        snprintf(round, sizeof(round), " (%.1f,%.1f to %.1f,%.1f, radii %.1f %.1f)", clip.rr.rect.left, clip.rr.rect.top, clip.rr.rect.right,
                 clip.rr.rect.bottom, clip.rr.radiusX, clip.rr.radiusY);
    if (textGpuLine())
        say("text on the processor \"%s\" size %.1f colour %08x after %llu presents: into %s of canvas %llu (%d,%d %dx%d%s), %d layers open; clip "
            "box %d,%d to %d,%d%s%s, serial %llu, pushed %d%s; matrix %.3f %.3f %.3f %.3f %.1f %.1f; ink %d,%d to %d,%d; light pixels %d before, %d after",
            run.c_str(), paint.text_size, paint.color, static_cast<unsigned long long>(G().shown.load()), target == &cv.base ? "the picture" : "a layer",
            static_cast<unsigned long long>(cv.serial), target->ox, target->oy, target->w, target->h, target->window ? ", the window's" : "", layers,
            clip.box.l, clip.box.t, clip.box.r, clip.box.b, clip.g ? (clip.round ? ", a rounded rectangle" : ", a shape") : "", round,
            static_cast<unsigned long long>(clip.serial), pushed, pushedLayer ? " with a layer" : "", m._11, m._12, m._21, m._22, m._31,
            m._32, box.l, box.t, box.r, box.b, before, after);
    std::lock_guard<std::mutex> lock(gTextWatchMutex);
    for (TextWatch& w : gTextWatches)
        if (w.run == run && w.canvas == cv.serial) {
            w.box = box;
            w.surface = target;
            w.presentsLeft = 3;
            return;
        }
    if (gTextWatches.size() >= 40) gTextWatches.erase(gTextWatches.begin());
    TextWatch w;
    w.run = run;
    w.box = box;
    w.surface = target;
    w.canvas = cv.serial;
    w.presentsLeft = 3;
    gTextWatches.push_back(std::move(w));
}

void watchedUpload(Surface& s, const Box& box) {
    std::vector<TextWatch> hit;
    {
        std::lock_guard<std::mutex> lock(gTextWatchMutex);
        for (const TextWatch& w : gTextWatches) {
            Box common = w.box;
            common.intersect(box);
            if (w.surface == &s && !common.empty()) hit.push_back(w);
        }
    }
    for (const TextWatch& w : hit)
        if (textGpuLine())
            say("text on the processor \"%s\" of canvas %llu: the memory's %d,%d to %d,%d uploaded over its box %d,%d to %d,%d, light pixels now %d", w.run.c_str(),
                static_cast<unsigned long long>(w.canvas), box.l, box.t, box.r, box.b, w.box.l, w.box.t, w.box.r, w.box.b, lightPixels(s, w.box));
}

/// The canvas is presented now (its picture as it goes to the window): its watched boxes said.
void watchedPresent(Canvas& cv) {
    std::vector<TextWatch> due;
    {
        std::lock_guard<std::mutex> lock(gTextWatchMutex);
        for (TextWatch& w : gTextWatches)
            if (w.canvas == cv.serial && w.presentsLeft > 0) {
                w.presentsLeft--;
                due.push_back(w);
            }
    }
    for (const TextWatch& w : due)
        if (textGpuLine())
            say("text on the processor \"%s\" of canvas %llu at present %llu: its box %d,%d to %d,%d has %d light pixels", w.run.c_str(),
                static_cast<unsigned long long>(w.canvas), static_cast<unsigned long long>(G().shown.load()), w.box.l, w.box.t, w.box.r, w.box.b,
                lightPixels(cv.base, w.box));
}

void drawText(void*, void* canvas, const uint16_t* text, int count, float x, float y, const megler_gfx_paint* given, void* typeface, void* shader) {
    Canvas* cv = canvasOf(canvas);
    if (!cv || !given) return;
    guarded("draw_text", [&] {
        tlProfileAmount += uint64_t(std::max(count, 0)); // (gfx-profile's: the characters)
        const megler_gfx_paint fixed = checked(*given);
        const megler_gfx_paint* paint = &fixed;
        if (!sane(x) || !sane(y)) return;
        std::shared_ptr<Shaped> shaped = shapedRun(typeface, *paint, text, count);
        if (!shaped || shaped->plain.empty()) {
            traceText(*cv, text, count, *paint, shaped.get(), nullptr);
            return;
        }
        const float sx = scaleOf(*paint), skew = std::isfinite(paint->text_skew_x) ? paint->text_skew_x : 0.0f;
        const float width = shaped->width * sx;
        if (paint->text_align == MEGLER_GFX_ALIGN_CENTER) x -= width / 2;
        else if (paint->text_align == MEGLER_GFX_ALIGN_RIGHT) x -= width;
        // A point (gx, gy) of the run, y down from the baseline's start, is drawn at (x + sx * gx + skew * gy, y + gy).
        const Matrix3x2F textMatrix(sx, 0, skew, 1, x, y);
        Ink ink;
        ink.kind = Ink::glyphs;
        ink.text = shaped.get();
        ink.textMatrix = textMatrix;
        ink.smooth = (paint->flags & MEGLER_GFX_ANTI_ALIAS) != 0;
        // The box of the ink in the drawing's coordinates; a run with no ink of its own (spaces) still has its advance.
        const float inkL = shaped->inked ? shaped->inkL : 0, inkR = shaped->inked ? shaped->inkR : shaped->width;
        const float inkT = shaped->inked ? shaped->inkT : 0, inkB = shaped->inked ? shaped->inkB : 0;
        ink.l = x + sx * inkL + std::min(skew * inkT, skew * inkB);
        ink.r = x + sx * inkR + std::max(skew * inkT, skew * inkB);
        ink.t = y + inkT;
        ink.b = y + inkB;
        const bool bold = (paint->flags & MEGLER_GFX_FAKE_BOLD) != 0;
        Shader* brush = shaderOf(shader);
        traceText(*cv, text, count, *paint, shaped.get(), &ink);
        Ref<ID2D1Geometry> outlines;
        if (paint->style != MEGLER_GFX_FILL || bold) {
            // Stroked, or thickened (by a stroke of a twenty-fourth of the size, the original's): the glyphs' outlines, as a shape like any other.
            outlines = glyphOutlines(*shaped, textMatrix);
            if (!outlines) return;
            if (shaped->coloured) note("colour-glyph-outline", "a colour glyph stroked or made bold is drawn as its outline, in the paint's colour (said once)");
            megler_gfx_paint thick = *paint;
            const float extra = bold ? paint->text_size / 24.0f : 0.0f;
            if (thick.style == MEGLER_GFX_FILL) {
                thick.style = MEGLER_GFX_FILL_AND_STROKE;
                thick.stroke_width = extra;
                thick.join = MEGLER_GFX_JOIN_ROUND;
            } else {
                thick.stroke_width = paint->stroke_width + extra;
            }
            ink.kind = Ink::geometry;
            ink.shape = outlines.get();
            inkStroke(ink, thick);
            paintInk(*cv, ink, thick, brush);
            return;
        }
        if (shaped->coloured && (brush || !drawsDirect(*paint, brush, MEGLER_GFX_FILL)))
            note("colour-glyph-mode", "a colour glyph drawn by a transfer mode other than SRC_OVER, or through a shader, is drawn in the paint's colour or the shader's (said once)");
        // The flag trace-text-gpu: the run's box on the processor's picture before and after.
        const bool watch = watchesText(*cv, count, *paint);
        Box watched;
        int before = 0;
        if (watch) {
            watched = inkCover(ink, cv->matrix);
            before = lightPixels(*cv->target(), watched);
        }
        paintInk(*cv, ink, *paint, brush);
        if (watch) traceTextGpu(*cv, text, count, *paint, watched, before);
    });
}

float textMeasure(void*, const uint16_t* text, int count, const megler_gfx_paint* paint, void* typeface) {
    float width = 0;
    if (!paint) return 0;
    guarded("text_measure", [&] {
        if (std::shared_ptr<Shaped> shaped = shapedRun(typeface, *paint, text, count)) width = shaped->width * scaleOf(*paint);
    });
    return width;
}

float textMetrics(void*, const megler_gfx_paint* paint, void* typeface, float* out) {
    float spacing = 0;
    if (out) out[0] = out[1] = out[2] = out[3] = out[4] = 0;
    if (!paint || !started()) return 0;
    const Typeface* face = faceOf(typeface);
    if (!face) return 0;
    const float size = paint->text_size > 0 && std::isfinite(paint->text_size) ? paint->text_size : 12.0f;
    if (out) {
        out[0] = face->top * size;
        out[1] = face->ascent * size;
        out[2] = face->descent * size;
        out[3] = face->bottom * size;
        out[4] = face->leading * size;
    }
    spacing = (-face->ascent + face->descent + face->leading) * size;
    return spacing;
}

/// The left and right ends of a slanted run's ink: each glyph's own box (the
/// font's design box of it) slanted, which is closer than slanting the box
/// of the whole run -- a run's lowest point is seldom under its first letter.
/// False when a font will not say (the caller then slants the whole box).
bool slantedEnds(const Shaped& shaped, float sx, float skew, float* left, float* right) {
    bool any = false;
    float least = 0, most = 0;
    std::vector<DWRITE_GLYPH_METRICS> boxes;
    for (const TextRun& run : shaped.plain) {
        DWRITE_FONT_METRICS font = {};
        run.face->GetMetrics(&font);
        if (run.sideways || !font.designUnitsPerEm) return false;
        boxes.resize(run.glyphs.size());
        if (FAILED(run.face->GetDesignGlyphMetrics(run.glyphs.data(), UINT32(run.glyphs.size()), boxes.data(), FALSE))) return false;
        const float unit = run.em / float(font.designUnitsPerEm);
        const bool leftward = (run.bidi & 1) != 0;
        float pen = run.x;
        for (size_t i = 0; i < run.glyphs.size(); i++) {
            const DWRITE_GLYPH_METRICS& g = boxes[i];
            const float advance = run.advances.empty() ? float(g.advanceWidth) * unit : run.advances[i];
            // (A run that reads leftwards is placed from its right end: each glyph's origin is its advance before the pen.)
            float x = leftward ? pen - advance : pen, y = run.y;
            if (!run.offsets.empty()) {
                x += leftward ? -run.offsets[i].advanceOffset : run.offsets[i].advanceOffset;
                y -= run.offsets[i].ascenderOffset;
            }
            pen += leftward ? -advance : advance;
            const float l = x + float(g.leftSideBearing) * unit, r = x + (float(g.advanceWidth) - float(g.rightSideBearing)) * unit;
            const float t = y - float(g.verticalOriginY - g.topSideBearing) * unit;
            const float b = y - float(g.verticalOriginY - INT32(g.advanceHeight) + g.bottomSideBearing) * unit;
            if (!(r > l) || !(b > t)) continue; // a glyph with no ink (a space)
            const float lo = sx * l + std::min(skew * t, skew * b), hi = sx * r + std::max(skew * t, skew * b);
            least = any ? std::min(least, lo) : lo;
            most = any ? std::max(most, hi) : hi;
            any = true;
        }
    }
    if (any) {
        *left = least;
        *right = most;
    }
    return any;
}

void textBounds(void*, const uint16_t* text, int count, const megler_gfx_paint* paint, void* typeface, float* out) {
    if (!out) return;
    out[0] = out[1] = out[2] = out[3] = 0;
    if (!paint) return;
    guarded("text_bounds", [&] {
        std::shared_ptr<Shaped> shaped = shapedRun(typeface, *paint, text, count);
        if (!shaped || !shaped->inked) return;
        const float sx = scaleOf(*paint), skew = std::isfinite(paint->text_skew_x) ? paint->text_skew_x : 0.0f;
        float grow = 0;
        if ((paint->flags & MEGLER_GFX_FAKE_BOLD) != 0) grow += paint->text_size / 48.0f;
        if (paint->style != MEGLER_GFX_FILL) grow += paint->stroke_width / 2;
        float left = sx * shaped->inkL + std::min(skew * shaped->inkT, skew * shaped->inkB);
        float right = sx * shaped->inkR + std::max(skew * shaped->inkT, skew * shaped->inkB);
        if (skew != 0) slantedEnds(*shaped, sx, skew, &left, &right);
        out[0] = left - grow;
        out[1] = shaped->inkT - grow;
        out[2] = right + grow;
        out[3] = shaped->inkB + grow;
    });
}

/// What DirectWrite gives of a run's glyph outlines (GetGlyphRunOutline: lines
/// and cubics, each figure closed), written as draw_path's stream through the
/// matrix that places the run, for text_path.
class OutlineWriter final : public ID2D1SimplifiedGeometrySink, public Counted {
public:
    explicit OutlineWriter(std::vector<float>* out) : out_(out) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(ID2D1SimplifiedGeometrySink)) {
            *out = static_cast<ID2D1SimplifiedGeometrySink*>(this);
            addRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return addRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return release(); }
    void STDMETHODCALLTYPE SetFillMode(D2D1_FILL_MODE) override {}
    void STDMETHODCALLTYPE SetSegmentFlags(D2D1_PATH_SEGMENT) override {}
    void STDMETHODCALLTYPE BeginFigure(D2D1_POINT_2F start, D2D1_FIGURE_BEGIN) override { put(MEGLER_GFX_PATH_MOVE, &start, 1); }
    void STDMETHODCALLTYPE AddLines(const D2D1_POINT_2F* points, UINT32 count) override {
        for (UINT32 i = 0; i < count; i++) put(MEGLER_GFX_PATH_LINE, &points[i], 1);
    }
    void STDMETHODCALLTYPE AddBeziers(const D2D1_BEZIER_SEGMENT* beziers, UINT32 count) override {
        for (UINT32 i = 0; i < count; i++) {
            const D2D1_POINT_2F points[3] = {beziers[i].point1, beziers[i].point2, beziers[i].point3};
            put(MEGLER_GFX_PATH_CUBIC, points, 3);
        }
    }
    void STDMETHODCALLTYPE EndFigure(D2D1_FIGURE_END end) override {
        if (end == D2D1_FIGURE_END_CLOSED) put(MEGLER_GFX_PATH_CLOSE, nullptr, 0);
    }
    HRESULT STDMETHODCALLTYPE Close() override { return S_OK; }
    /// Where the next run's glyphs go.
    void place(const Matrix3x2F& m) { m_ = m; }
    /// Whether memory ran out on the way (COM's calls cannot throw).
    bool short_() const { return short_of_memory_; }

private:
    void put(int verb, const D2D1_POINT_2F* points, int n) {
        if (short_of_memory_) return;
        GFX_TRY {
            out_->push_back(float(verb));
            for (int i = 0; i < n; i++) {
                const D2D1_POINT_2F p = m_.TransformPoint(points[i]);
                out_->push_back(p.x);
                out_->push_back(p.y);
            }
        } GFX_CATCH(const std::bad_alloc&) {
            short_of_memory_ = true;
        }
    }
    std::vector<float>* out_;
    Matrix3x2F m_ = Matrix3x2F::Identity();
    bool short_of_memory_ = false;
};

/// The run's glyph outlines where draw_text would draw the run (megler.h, text_path): each run of glyphs through the
/// matrix drawText places it by, the outlines being what DirectWrite's own drawing of a stroked glyph strokes.
bool textPath(void*, const uint16_t* text, int count, float x, float y, const megler_gfx_paint* given, void* typeface, megler_gfx_write write, void* sink) {
    bool given_ = false;
    if (!given || !write) return false;
    guarded("text_path", [&] {
        const megler_gfx_paint paint = checked(*given);
        if (!sane(x) || !sane(y)) return;
        std::shared_ptr<Shaped> shaped = shapedRun(typeface, paint, text, count);
        if (!shaped) return;
        const float sx = scaleOf(paint), skew = paint.text_skew_x;
        const float width = shaped->width * sx;
        if (paint.text_align == MEGLER_GFX_ALIGN_CENTER) x -= width / 2;
        else if (paint.text_align == MEGLER_GFX_ALIGN_RIGHT) x -= width;
        const Matrix3x2F textMatrix(sx, 0, skew, 1, x, y);
        std::vector<float> stream;
        Ref<OutlineWriter> writer;
        writer.attach(new OutlineWriter(&stream));
        for (const TextRun& run : shaped->plain) {
            writer->place(Matrix3x2F::Translation(run.x, run.y) * textMatrix);
            const HRESULT hr = run.face->GetGlyphRunOutline(run.em, run.glyphs.data(), run.advances.empty() ? nullptr : run.advances.data(),
                                                            run.offsets.empty() ? nullptr : run.offsets.data(), UINT32(run.glyphs.size()), run.sideways,
                                                            (run.bidi & 1) != 0, writer.get());
            if (FAILED(hr)) {
                failed("IDWriteFontFace::GetGlyphRunOutline", hr);
                return;
            }
        }
#if defined(MG_WP81) && defined(__clang__)
        if (writer->short_()) return;
#else
        if (writer->short_()) throw std::bad_alloc();
#endif
        given_ = stream.empty() || write(sink, stream.data(), stream.size() * sizeof(float));
    });
    return given_;
}

/// How many code units of the first `length` of a run fit in `maxWidth`, by
/// characters or by words (megler.h, text_break). `whole`: these units are all
/// there is of the line, so its end is a place a line may end. `more` is set
/// when the answer may be larger with more of the text laid out: everything
/// laid out fits.
int breakWithin(const Shaped& shaped, int length, float sx, float maxWidth, bool words, bool whole, bool* more) {
    *more = false;
    // By characters: as many whole ones (a unit with no advance belongs to the one before it) as fit.
    int fit = 0;
    float used = 0;
    for (int i = 0; i < length;) {
        int next = i + 1;
        while (next < length && shaped.widths[size_t(next)] == 0 && !(shaped.flags[size_t(next - 1)] & unitBreakAfter)) next++;
        float advance = 0;
        for (int k = i; k < next; k++) advance += shaped.widths[size_t(k)] * sx;
        if (used + advance > maxWidth) break;
        used += advance;
        fit = next;
        i = next;
    }
    if (fit == length) {
        *more = !whole;
        return fit;
    }
    if (!words) return fit;
    // By words: the longest start that ends where a line may break and fits, the spaces at its end not counted against the width.
    int best = -1;
    float sum = 0, kept = 0; // the width up to here, and up to the last unit that is not a space
    bool over = false;
    for (int i = 0; i < length; i++) {
        sum += shaped.widths[size_t(i)] * sx;
        if (!(shaped.flags[size_t(i)] & (unitSpace | unitNewline))) kept = sum;
        if (kept > maxWidth) {
            over = true;
            break;
        }
        // (The end of what is laid out is only a place to break when it is the line's end.)
        const bool mayEnd = i + 1 == length ? whole : (shaped.flags[size_t(i)] & unitBreakAfter) != 0;
        if (mayEnd) best = i + 1;
    }
    // Spaces at the end ran on to the end of what is laid out: there may be more of them.
    if (!over && !whole) *more = true;
    return best > 0 ? best : fit;
}

int textBreak(void*, const uint16_t* text, int count, float maxWidth, const megler_gfx_paint* paint, void* typeface, bool words) {
    int answer = 0;
    if (!paint || !text || count <= 0) return 0;
    guarded("text_break", [&] {
        // A line feed ends the line and is counted in it.
        int line = count;
        for (int i = 0; i < count; i++)
            if (text[i] == '\n') {
                line = i + 1;
                break;
            }
        // The framework asks with all that is left of a paragraph, for every line of it. Only as much is laid out as can fit
        // (few letters are narrower than a fifth of the size), and more when that guess was short.
        const float size = paint->text_size > 0 ? paint->text_size : 12.0f, sx = scaleOf(*paint);
        const float narrowest = std::max(0.5f, size * sx * 0.2f);
        int length = maxWidth > 0 && maxWidth / narrowest < 100000.0f ? int(maxWidth / narrowest) + 24 : line;
        for (;;) {
            if (length > line) length = line;
            // (Not between the two halves of a pair.)
            if (length < line && text[length - 1] >= 0xD800 && text[length - 1] < 0xDC00) length++;
            std::shared_ptr<Shaped> shaped = shapedRun(typeface, *paint, text, length);
            if (!shaped) return;
            bool more = false;
            answer = breakWithin(*shaped, length, sx, maxWidth, words, length == line, &more);
            if (!more || length == line) return;
            length = length > line / 2 ? line : length * 2;
        }
    });
    return answer;
}

void textWidths(void*, const uint16_t* text, int count, const megler_gfx_paint* paint, void* typeface, float* out) {
    if (!out || count <= 0) return;
    for (int i = 0; i < count; i++) out[i] = 0;
    if (!paint) return;
    guarded("text_widths", [&] {
        std::shared_ptr<Shaped> shaped = shapedRun(typeface, *paint, text, count);
        if (!shaped) return;
        const float sx = scaleOf(*paint);
        for (int i = 0; i < count; i++) out[i] = shaped->widths[size_t(i)] * sx;
    });
}

// MARK: megler_gfx_host: typefaces

/// A face by Android's family name: Android's own font where the folder of
/// Android's fonts has it, else the system's nearest.
Typeface* faceByName(const char* family, int generic, int weight, bool italic) {
    const std::string name = family ? family : "";
#ifdef MG_WP81
    // Use the phone collection for named families, including condensed,
    // serif and monospace. App-provided typefaces use a separate byte loader.
    if (androidFamilyIndex(name, generic) <= 1 && familyExists(G().systemFonts.get(), L"Segoe WP")) {
        const auto stretch = name.find("condensed") != std::string::npos ?
            DWRITE_FONT_STRETCH_CONDENSED : DWRITE_FONT_STRETCH_NORMAL;
        if (Typeface* made = makeFace(nullptr, L"Segoe WP", weight, italic, stretch)) return made;
    }
#else
    if (const State::AndroidFamily* own = androidFamily(androidFamilyIndex(name, generic))) {
        if (Typeface* made = makeFace(own->collection.get(), own->family, weight, italic, own->stretch)) return made;
    }
#endif
    const DWRITE_FONT_STRETCH stretch = name.find("condensed") != std::string::npos ? DWRITE_FONT_STRETCH_CONDENSED : DWRITE_FONT_STRETCH_NORMAL;
    return makeFace(nullptr, systemFamily(family, generic), weight, italic, stretch);
}

void* typefaceCreate(void*, const char* family, int generic, int weight, bool italic) {
    Typeface* made = nullptr;
    guarded("typeface_create", [&] {
        if (!started()) return;
        made = faceByName(family, generic, weight, italic);
    });
    return made;
}

void* typefaceDerive(void*, void* typeface, int weight, bool italic) {
    Typeface* made = nullptr;
    guarded("typeface_derive", [&] {
        if (!started()) return;
        const Typeface* from = faceOf(typeface);
        if (!from) return;
        made = makeFace(from->collection.get(), from->family, weight, italic, from->stretch);
    });
    return made;
}

void* typefaceFromData(void*, const void* data, size_t size) {
    Typeface* made = nullptr;
    guarded("typeface_from_data", [&] {
        if (!started() || !data || size < 12 || size > 0x7fffffffu) return;
        State& s = G();
        uint64_t key;
        {
            std::lock_guard<std::mutex> lock(s.fontMutex);
            if (!s.fontLoadersRegistered) {
                HRESULT hr = s.dwrite->RegisterFontFileLoader(fontLoader());
                if (SUCCEEDED(hr)) hr = s.dwrite->RegisterFontCollectionLoader(collectionLoader());
                if (FAILED(hr)) {
                    failed("IDWriteFactory::RegisterFontFileLoader", hr);
                    return;
                }
                s.fontLoadersRegistered = true;
            }
            key = s.nextFontKey++;
            // (The bytes are the app's: this is the copy.)
            s.fontData.emplace(key, std::make_shared<std::vector<uint8_t>>(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size));
        }
        auto forget = [&] {
            std::lock_guard<std::mutex> lock(s.fontMutex);
            s.fontData.erase(key);
        };
        // Whether it is a font at all, by DirectWrite's own reading of the file.
        Ref<IDWriteFontFile> file;
        BOOL supported = FALSE;
        DWRITE_FONT_FILE_TYPE fileType = DWRITE_FONT_FILE_TYPE_UNKNOWN;
        DWRITE_FONT_FACE_TYPE faceType = DWRITE_FONT_FACE_TYPE_UNKNOWN;
        UINT32 faces = 0;
        if (FAILED(s.dwrite->CreateCustomFontFileReference(&key, sizeof(key), fontLoader(), file.put())) ||
            FAILED(file->Analyze(&supported, &fileType, &faceType, &faces)) || !supported || !faces) {
            forget();
            return;
        }
        Ref<IDWriteFontCollection> collection;
        Ref<IDWriteFontFamily> fontFamily;
        Ref<IDWriteLocalizedStrings> names;
        Ref<IDWriteFont> font;
        UINT32 length = 0;
        if (FAILED(s.dwrite->CreateCustomFontCollection(collectionLoader(), &key, sizeof(key), collection.put())) || !collection->GetFontFamilyCount() ||
            FAILED(collection->GetFontFamily(0, fontFamily.put())) || FAILED(fontFamily->GetFamilyNames(names.put())) || !names->GetCount() ||
            FAILED(names->GetStringLength(0, &length))) {
            forget();
            return;
        }
        std::wstring name(size_t(length) + 1, L'\0');
        if (FAILED(names->GetString(0, &name[0], length + 1))) {
            forget();
            return;
        }
        name.resize(length);
        // The file's own font as it is: its weight and slant are what a face "at 400, upright" of it means.
        int weight = 400;
        bool italic = false;
        DWRITE_FONT_STRETCH stretch = DWRITE_FONT_STRETCH_NORMAL;
        if (SUCCEEDED(fontFamily->GetFont(0, font.put()))) {
            weight = int(font->GetWeight());
            italic = font->GetStyle() != DWRITE_FONT_STYLE_NORMAL;
            stretch = font->GetStretch();
        }
        made = makeFace(collection.get(), name, weight, italic, stretch);
        if (!made) forget();
    });
    return made;
}

// MARK: megler_gfx_host: image files

/// Where WIC's encoders write: memory that grows, handed to the core in one
/// piece when the file is complete (an encoder may go back to fill in what
/// it left open).
class MemoryStream final : public IStream, public Counted {
public:
    std::vector<uint8_t> bytes;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(ISequentialStream) || iid == __uuidof(IStream)) {
            *out = static_cast<IStream*>(this);
            addRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return addRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return release(); }
    HRESULT STDMETHODCALLTYPE Read(void* out, ULONG size, ULONG* read) override {
        const size_t left = at_ < bytes.size() ? bytes.size() - at_ : 0, n = std::min<size_t>(left, size);
        if (n) memcpy(out, bytes.data() + at_, n);
        at_ += n;
        if (read) *read = ULONG(n);
        return n == size ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Write(const void* data, ULONG size, ULONG* written) override {
        if (written) *written = 0;
        if (size > limit_ || at_ > limit_ - size) return STG_E_MEDIUMFULL;
        GFX_TRY {
            if (at_ + size > bytes.size()) bytes.resize(at_ + size);
        } GFX_CATCH(const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        if (size) memcpy(bytes.data() + at_, data, size);
        at_ += size;
        if (written) *written = size;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* position) override {
        const int64_t base = origin == STREAM_SEEK_SET ? 0 : origin == STREAM_SEEK_CUR ? int64_t(at_) : int64_t(bytes.size());
        const int64_t to = base + move.QuadPart;
        if (to < 0 || uint64_t(to) > limit_) return STG_E_INVALIDFUNCTION;
        at_ = size_t(to);
        if (position) position->QuadPart = uint64_t(at_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER size) override {
        if (size.QuadPart > limit_) return STG_E_MEDIUMFULL;
        GFX_TRY {
            bytes.resize(size_t(size.QuadPart));
        } GFX_CATCH(const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
    HRESULT STDMETHODCALLTYPE Stat(STATSTG* stat, DWORD) override {
        if (!stat) return E_POINTER;
        memset(stat, 0, sizeof(*stat));
        stat->type = STGTY_STREAM;
        stat->cbSize.QuadPart = bytes.size();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IStream**) override { return E_NOTIMPL; }

private:
    size_t at_ = 0;
    static constexpr size_t limit_ = 0x7fffffff;
};

/// The first frame of an image file's bytes, and what kind of file it is.
bool openImage(const void* data, size_t size, Ref<IWICBitmapFrameDecode>& frame, bool* jpeg) {
    IWICImagingFactory* factory = data && size >= 8 && size <= 0x7fffffffu ? wic() : nullptr;
    if (!factory) return false;
    Ref<IWICStream> stream;
    Ref<IWICBitmapDecoder> decoder;
    // (The stream reads the caller's bytes where they are; it does not outlive the call.)
    if (FAILED(factory->CreateStream(stream.put())) || FAILED(stream->InitializeFromMemory(static_cast<BYTE*>(const_cast<void*>(data)), DWORD(size))) ||
        FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder.put())) ||
        FAILED(decoder->GetFrame(0, frame.put())))
        return false;
    if (jpeg) {
        GUID container = {};
        *jpeg = SUCCEEDED(decoder->GetContainerFormat(&container)) && container == wicJpeg;
    }
    return true;
}

bool imageSize(void*, const void* data, size_t size, int* width, int* height) {
    bool ok = false;
    guarded("image_size", [&] {
        Ref<IWICBitmapFrameDecode> frame;
        UINT w = 0, h = 0;
        // The decoder is made and the frame's header read; no pixel is decoded.
        if (!started() || !openImage(data, size, frame, nullptr) || FAILED(frame->GetSize(&w, &h)) || !w || !h || w > 0x7fffffffu || h > 0x7fffffffu) return;
        if (width) *width = int(w);
        if (height) *height = int(h);
        ok = true;
    });
    return ok;
}

/// Pixels as files keep them (alpha beside the colour) made the core's
/// (colour multiplied by alpha), with the core's own rounding.
void premultiplyRows(uint8_t* pixels, int width, int height, int stride) {
    for (int y = 0; y < height; y++) {
        uint32_t* row = reinterpret_cast<uint32_t*>(pixels + size_t(y) * size_t(stride));
        for (int x = 0; x < width; x++)
            if ((row[x] >> 24) != 255) row[x] = premultiplied(row[x]);
    }
}

#ifdef MG_WP81
// Clip before scaling. A vertical strip of a webtoon must never require
// allocating a page-sized BGRA buffer for the other strips.
bool imageRegion(void*, const void* data, size_t size, void* pixels, int width, int height, int stride,
                 int x, int y, int w, int h) {
    bool ok = false;
    guarded("image_region", [&] {
        if (!started() || !pixels || width <= 0 || height <= 0 || stride < width * 4) return;
        IWICImagingFactory* factory = wic();
        Ref<IWICBitmapFrameDecode> frame;
        UINT fw = 0, fh = 0;
        bool jpeg = false;
        if (!factory || !openImage(data, size, frame, &jpeg) || FAILED(frame->GetSize(&fw, &fh)) ||
            x < 0 || y < 0 || w <= 0 || h <= 0 || UINT(x) + UINT(w) > fw || UINT(y) + UINT(h) > fh) return;
        Ref<IWICBitmapSource> src(frame);
        WICRect area = {x, y, w, h};
        const bool scaled = width != w || height != h;
        if (scaled && (UINT(w) != fw || UINT(h) != fh)) {
            Ref<IWICBitmapClipper> clip;
            if (FAILED(factory->CreateBitmapClipper(clip.put())) || FAILED(clip->Initialize(frame.get(), &area))) return;
            src = Ref<IWICBitmapSource>(clip);
        }
        // WIC can downsample a JPEG inside the decoder. For transparent
        // formats, premultiply first to keep transparent colours out of the filter.
        auto convert = [&]() {
            Ref<IWICFormatConverter> converter;
            if (FAILED(factory->CreateFormatConverter(converter.put())) ||
                FAILED(converter->Initialize(src.get(), jpeg ? wic32bppBGRA : wic32bppPBGRA,
                                             WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
            src = Ref<IWICBitmapSource>(converter);
            return true;
        };
        if (!jpeg && !convert()) return;
        if (scaled) {
            Ref<IWICBitmapScaler> scaler;
            if (FAILED(factory->CreateBitmapScaler(scaler.put())) ||
                FAILED(scaler->Initialize(src.get(), UINT(width), UINT(height), WICBitmapInterpolationModeFant))) return;
            src = Ref<IWICBitmapSource>(scaler);
        }
        if (jpeg && !convert()) return;
        ok = SUCCEEDED(src->CopyPixels(scaled ? nullptr : &area, UINT(stride), UINT(stride) * UINT(height), static_cast<BYTE*>(pixels)));
    });
    return ok;
}
#endif

bool imageDecode(void*, const void* data, size_t size, void* pixels, int width, int height, int stride) {
    bool ok = false;
    guarded("image_decode", [&] {
        if (!started() || !pixels || width <= 0 || height <= 0 || stride < width * 4) return;
        IWICImagingFactory* factory = wic();
        Ref<IWICBitmapFrameDecode> frame;
        bool jpeg = false;
        UINT w = 0, h = 0;
        if (!factory || !openImage(data, size, frame, &jpeg) || FAILED(frame->GetSize(&w, &h)) || !w || !h) return;
        const bool scaled = w != UINT(width) || h != UINT(height);
        const UINT bytes = UINT(stride) * UINT(height - 1) + UINT(width) * 4;
        // The larger of two sizes is a filter that averages what a pixel covers; for the (unasked-for) other way, between neighbours.
        const WICBitmapInterpolationMode filter = UINT(width) <= w && UINT(height) <= h ? WICBitmapInterpolationModeFant : WICBitmapInterpolationModeLinear;
        HRESULT hr;
        if (!scaled || jpeg) {
            // As it is, or a JPEG, which has no alpha and which its decoder can hand over smaller by itself: scaled, then converted.
            Ref<IWICBitmapSource> from(frame);
            if (scaled) {
                Ref<IWICBitmapScaler> scaler;
                hr = factory->CreateBitmapScaler(scaler.put());
                if (SUCCEEDED(hr)) hr = scaler->Initialize(frame.get(), UINT(width), UINT(height), filter);
                if (FAILED(hr)) return;
                from = Ref<IWICBitmapSource>(scaler);
            }
            Ref<IWICFormatConverter> converter;
            hr = factory->CreateFormatConverter(converter.put());
            if (SUCCEEDED(hr)) hr = converter->Initialize(from.get(), wic32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
            if (SUCCEEDED(hr)) hr = converter->CopyPixels(nullptr, UINT(stride), bytes, static_cast<BYTE*>(pixels));
            if (FAILED(hr)) return;
            premultiplyRows(static_cast<uint8_t*>(pixels), width, height, stride);
            ok = true;
            return;
        }
        // Another size and perhaps alpha: decoded whole, premultiplied, and scaled as premultiplied pixels, so that the colour
        // of pixels that do not show does not bleed into those that do.
        if (uint64_t(w) * uint64_t(h) > (uint64_t(1) << 28)) return;
        std::vector<uint32_t> whole(size_t(w) * size_t(h));
        Ref<IWICFormatConverter> converter;
        hr = factory->CreateFormatConverter(converter.put());
        if (SUCCEEDED(hr)) hr = converter->Initialize(frame.get(), wic32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
        if (SUCCEEDED(hr)) hr = converter->CopyPixels(nullptr, w * 4, UINT(whole.size() * 4), reinterpret_cast<BYTE*>(whole.data()));
        if (FAILED(hr)) return;
        premultiplyRows(reinterpret_cast<uint8_t*>(whole.data()), int(w), int(h), int(w) * 4);
        Ref<IWICBitmap> source;
        source.attach(new MemoryBitmap(reinterpret_cast<uint8_t*>(whole.data()), w, h, w * 4));
        Ref<IWICBitmapScaler> scaler;
        hr = factory->CreateBitmapScaler(scaler.put());
        if (SUCCEEDED(hr)) hr = scaler->Initialize(source.get(), UINT(width), UINT(height), filter);
        if (SUCCEEDED(hr)) hr = scaler->CopyPixels(nullptr, UINT(stride), bytes, static_cast<BYTE*>(pixels));
        ok = SUCCEEDED(hr);
    });
    return ok;
}

bool imageEncode(void*, const void* pixels, int width, int height, int stride, int format, int quality, megler_gfx_write write, void* sink) {
    bool ok = false;
    guarded("image_encode", [&] {
        if (!started() || !pixels || width <= 0 || height <= 0 || stride < width * 4 || !write) return;
        IWICImagingFactory* factory = wic();
        if (!factory) return;
        const bool jpeg = format == MEGLER_GFX_JPEG;
        // What the file is written from: for a PNG the colours as they were before they were multiplied by alpha; for a JPEG
        // blue, green and red as they are in memory, which is the picture over black.
        const size_t rowBytes = size_t(width) * (jpeg ? 3 : 4);
        std::vector<uint8_t> rows(rowBytes * size_t(height));
        for (int y = 0; y < height; y++) {
            const uint32_t* in = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(pixels) + size_t(y) * size_t(stride));
            uint8_t* out = rows.data() + size_t(y) * rowBytes;
            if (jpeg) {
                for (int x = 0; x < width; x++) {
                    out[3 * x] = uint8_t(in[x]);
                    out[3 * x + 1] = uint8_t(in[x] >> 8);
                    out[3 * x + 2] = uint8_t(in[x] >> 16);
                }
            } else {
                uint32_t* straight = reinterpret_cast<uint32_t*>(out);
                for (int x = 0; x < width; x++) straight[x] = unpremultiplied(in[x]);
            }
        }
        Ref<MemoryStream> stream;
        stream.attach(new MemoryStream());
        Ref<IWICBitmapEncoder> encoder;
        Ref<IWICBitmapFrameEncode> frame;
        Ref<IPropertyBag2> options;
        HRESULT hr = factory->CreateEncoder(jpeg ? wicJpeg : wicPng, nullptr, encoder.put());
        if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.get(), WICBitmapEncoderNoCache);
        if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(frame.put(), options.put());
        if (SUCCEEDED(hr) && jpeg && options) {
            PROPBAG2 option = {};
            wchar_t name[] = L"ImageQuality";
            option.pstrName = name;
            VARIANT value = {};
            value.vt = VT_R4;
            value.fltVal = float(quality < 0 ? 0 : quality > 100 ? 100 : quality) / 100.0f;
            options->Write(1, &option, &value);
        }
        if (SUCCEEDED(hr)) hr = frame->Initialize(options.get());
        if (SUCCEEDED(hr)) hr = frame->SetSize(UINT(width), UINT(height));
        WICPixelFormatGUID pixelFormat = jpeg ? wic24bppBGR : wic32bppBGRA;
        if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&pixelFormat);
        // (An encoder may answer with another format than the one asked for; these two take theirs.)
        if (SUCCEEDED(hr) && !(pixelFormat == (jpeg ? wic24bppBGR : wic32bppBGRA))) hr = E_FAIL;
        if (SUCCEEDED(hr)) hr = frame->WritePixels(UINT(height), UINT(rowBytes), UINT(rows.size()), rows.data());
        if (SUCCEEDED(hr)) hr = frame->Commit();
        if (SUCCEEDED(hr)) hr = encoder->Commit();
        if (FAILED(hr)) {
            failed(jpeg ? "writing a JPEG" : "writing a PNG", hr);
            return;
        }
        ok = !stream->bytes.empty() && write(sink, stream->bytes.data(), stream->bytes.size());
    });
    return ok;
}

void bitmapGone(void*, uint32_t id) {
    // In memory no copy of a bitmap is kept from one call to the next; on the graphics processor the kept one goes.
    State& s = G();
    std::lock_guard<std::mutex> lock(s.keptMutex);
    auto found = s.kept.find(id);
    if (found != s.kept.end()) {
        s.keptBytes -= found->second.bytes;
        s.kept.erase(found);
    }
    for (auto it = s.tinted.begin(); it != s.tinted.end();) {
        if (it->first.id != id) {
            ++it;
            continue;
        }
        s.keptBytes -= it->second.bytes;
        it = s.tinted.erase(it);
    }
}

// MARK: Starting, in full

/// Whether Direct2D draws into memory through a surface as this file makes
/// them now: a red square, and its pixels read back.
bool drawsIntoMemory() {
    uint32_t pixels[16 * 16] = {};
    Surface s;
    s.px = reinterpret_cast<uint8_t*>(pixels);
    s.w = s.h = 16;
    s.stride = 64;
    if (!s.begin()) return false;
    s.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    s.brush->SetColor(D2D1::ColorF(1, 0, 0, 1));
    s.rt->SetTransform(Matrix3x2F::Identity());
    s.rt->FillRectangle(D2D1::RectF(4, 4, 12, 12), s.brush.get());
    s.end();
    return s.rt && pixels[4 * 16 + 4] == 0xFFFF0000u && pixels[11 * 16 + 11] == 0xFFFF0000u && pixels[3 * 16 + 3] == 0 && pixels[12 * 16 + 12] == 0;
}

/// Whether a canvas on the graphics processor draws and reads back on the
/// device `d` (not yet the one drawn with, or just made): a red square on
/// nothing drawn by a context of its own, and its pixels read back.
bool drawsOnGpu(const GpuDevice* d) {
    GpuContext* gc = takeContext(d, true);
    if (!gc) return false;
    bool ok = false;
    Ref<ID2D1Bitmap1> target = gpuBitmap(d, 16, 16, targetOptions), readable = gpuBitmap(d, 16, 16, readableOptions);
    if (target && readable) {
        gc->dc->SetTarget(target.get());
        gc->dc->BeginDraw();
        gc->dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        gc->dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        gc->dc->SetTransform(Matrix3x2F::Identity());
        gc->brush->SetColor(D2D1::ColorF(1, 0, 0, 1));
        gc->dc->FillRectangle(D2D1::RectF(4, 4, 12, 12), gc->brush.get());
        HRESULT hr = gc->dc->EndDraw();
        gc->dc->SetTarget(nullptr);
        const D2D1_POINT_2U at = D2D1::Point2U(0, 0);
        const D2D1_RECT_U all = D2D1::RectU(0, 0, 16, 16);
        if (SUCCEEDED(hr)) hr = readable->CopyFromBitmap(&at, target.get(), &all);
        D2D1_MAPPED_RECT mapped = {};
        if (SUCCEEDED(hr)) hr = readable->Map(D2D1_MAP_OPTIONS_READ, &mapped);
        if (SUCCEEDED(hr) && mapped.bits) {
            const auto pixel = [&](int x, int y) {
                uint32_t v = 0;
                memcpy(&v, mapped.bits + size_t(y) * mapped.pitch + size_t(x) * 4, 4);
                return v;
            };
            ok = pixel(4, 4) == 0xFFFF0000u && pixel(11, 11) == 0xFFFF0000u && pixel(3, 3) == 0 && pixel(12, 12) == 0;
            readable->Unmap();
        }
        if (FAILED(hr)) failed("drawing on a new device of the graphics processor's", hr);
    }
    delete gc;
    return ok;
}

const char* levelName(D3D_FEATURE_LEVEL level) {
    switch (level) {
    case D3D_FEATURE_LEVEL_9_1: return "9_1";
    case D3D_FEATURE_LEVEL_9_2: return "9_2";
    case D3D_FEATURE_LEVEL_9_3: return "9_3";
    case D3D_FEATURE_LEVEL_10_0: return "10_0";
    case D3D_FEATURE_LEVEL_10_1: return "10_1";
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    case D3D_FEATURE_LEVEL_11_1: return "11_1";
    default: return "12 or later";
    }
}

/// A hardware Direct3D 11 device that Direct2D can draw with (BGRA support;
/// or WARP, for a test), Direct2D's device on it and a context to make what
/// canvases share; null, with why in `why`, where there is none.
/// The process's private memory mapped write-combined or uncached -- what the graphics driver maps of the processor's memory,
/// Qualcomm's in blocks of 32 MB (trimGraphicsCaches) -- in MB, and in how many allocations.
uint32_t combinedMb(uint32_t* count) {
    MEMORY_BASIC_INFORMATION info;
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    uintptr_t at = uintptr_t(si.lpMinimumApplicationAddress), end = uintptr_t(si.lpMaximumApplicationAddress);
    void* base = nullptr;
    uint64_t bytes = 0, current = 0;
    uint32_t n = 0;
    bool combined = false;
    for (;;) {
        const bool more = at < end && VirtualQuery(reinterpret_cast<LPCVOID>(at), &info, sizeof(info)) == sizeof(info) && info.RegionSize;
        if (base && (!more || info.Type != MEM_PRIVATE || info.State == MEM_FREE || info.AllocationBase != base)) {
            if (combined) {
                bytes += current;
                n++;
            }
            base = nullptr;
            current = 0;
            combined = false;
        }
        if (!more) break;
        if (info.State != MEM_FREE && info.Type == MEM_PRIVATE) {
            base = info.AllocationBase;
            current += info.RegionSize;
            if ((info.AllocationProtect | info.Protect) & (PAGE_WRITECOMBINE | PAGE_NOCACHE)) combined = true;
        }
        at = uintptr_t(info.BaseAddress) + info.RegionSize;
    }
    *count = n;
    return uint32_t(bytes >> 20);
}

GpuDevice* makeGpuDevice(std::string* why) {
    State& s = G();
    const bool warp = s.drawingAsked == GfxHost::Drawing::warp;
    // (What the device takes of the graphics driver's write-combined blocks as it is made, for the line below.)
    uint32_t combinedBefore = 0, combinedAfter = 0;
    const uint32_t combinedMbBefore = combinedMb(&combinedBefore);
    static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
                                               D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2,  D3D_FEATURE_LEVEL_9_1};
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_9_1;
    const D3D_DRIVER_TYPE type = warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
    std::unique_ptr<GpuDevice> d(new GpuDevice());
    // With the video interfaces where the driver has them: an app's MediaCodec decodes on this device (CodecHost, DXVA), and
    // its pictures are drawn from here as they are, as venetium-w10m's Chromium decodes on ANGLE's. Without, where it refuses.
    HRESULT hr = E_FAIL;
    for (const UINT flags : {UINT(D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT), UINT(D3D11_CREATE_DEVICE_BGRA_SUPPORT)}) {
        if (warp && (flags & D3D11_CREATE_DEVICE_VIDEO_SUPPORT)) continue;
        hr = D3D11CreateDevice(nullptr, type, nullptr, flags, levels, UINT(sizeof(levels) / sizeof(levels[0])), D3D11_SDK_VERSION, d->d3d.put(), &level, nullptr);
        // (A Direct3D that does not know 11_1 refuses a list with it in.)
        if (hr == E_INVALIDARG)
            hr = D3D11CreateDevice(nullptr, type, nullptr, flags, levels + 1, UINT(sizeof(levels) / sizeof(levels[0]) - 1), D3D11_SDK_VERSION, d->d3d.put(),
                                   &level, nullptr);
        d->videoSupport = SUCCEEDED(hr) && (flags & D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
        if (SUCCEEDED(hr)) break;
    }
    char text[240];
    if (FAILED(hr)) {
        snprintf(text, sizeof(text), "no Direct3D device of the graphics processor's that Direct2D can draw with (0x%08lX)", static_cast<unsigned long>(hr));
        *why = text;
        return nullptr;
    }
    Ref<IDXGIDevice> dxgi = d->d3d.as<IDXGIDevice>();
    Ref<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc = {};
    char name[96] = "a graphics processor";
    if (dxgi && SUCCEEDED(dxgi->GetAdapter(adapter.put())) && SUCCEEDED(adapter->GetDesc(&desc)))
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
    char described[160];
    snprintf(described, sizeof(described), "%s, Direct3D feature level %s%s%s", name, levelName(level), warp ? " (WARP, Direct3D's software device)" : "",
             warp || d->videoSupport ? "" : ", no video interfaces");
    d->name = described;
    hr = dxgi ? s.d2d1->CreateDevice(dxgi.get(), d->d2dDevice.put()) : E_NOINTERFACE;
    if (SUCCEEDED(hr)) hr = d->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, d->resource.put());
    if (FAILED(hr)) {
        snprintf(text, sizeof(text), "Direct2D cannot draw on %s (0x%08lX)", described, static_cast<unsigned long>(hr));
        *why = text;
        return nullptr;
    }
    d->maxSize = d->resource->GetMaximumBitmapSize();
    // Direct2D keeps the textures it drew layers, effects and bitmaps with, for use again, up to this much. On a phone the
    // graphics processor's memory is the process's own 2 GB of addresses: Yandex Maps ended in GL_OUT_OF_MEMORY with 357 MB
    // of it in use and no 16 MB stretch of addresses left (package 540). 48 MB is a screen of 1440x2560 three times over.
    const UINT64 kept = d->d2dDevice->GetMaximumTextureMemory();
    // (A device made again after a loss while the addresses run short keeps as little as the one before: trimGraphicsCaches.)
    const uint64_t textureLimit = textureBudget(s.trimmed.load());
    d->d2dDevice->SetMaximumTextureMemory(textureLimit);
    if (!s.dev.load()) {
        const uint32_t combinedMbAfter = combinedMb(&combinedAfter);
        say("Direct2D keeps at most %u MB of textures for use again (it would have kept %llu MB); the graphics driver's write-combined memory "
            "as its device was made: %u blocks, %u MB (%u, %u MB before)", unsigned(textureLimit >> 20), static_cast<unsigned long long>(kept >> 20), unsigned(combinedAfter),
            unsigned(combinedMbAfter), unsigned(combinedBefore), unsigned(combinedMbBefore));
    }
    if (!drawsOnGpu(d.get())) {
        snprintf(text, sizeof(text), "a canvas on %s does not draw or read back as it should", described);
        *why = text;
        return nullptr;
    }
    d->madeAt = ticksNow();
    return d.release();
}

/// The graphics processor, unless drawing in memory was asked for: its
/// device made (makeGpuDevice) and drawn with from now on. False, said in
/// the log, when canvases are to be drawn in memory.
bool startGpu() {
    State& s = G();
    if (s.drawingAsked == GfxHost::Drawing::memory || s.copying) return false;
    if (!s.d2d1) {
        say("Direct2D has no ID2D1Factory1 here: canvases are drawn in memory");
        return false;
    }
    std::string why;
    GpuDevice* d = makeGpuDevice(&why);
    if (!d) {
        say("%s: canvases are drawn in memory", why.c_str());
        return false;
    }
    d->generation = 1;
    {
        std::lock_guard<std::mutex> lock(s.gpuMutex);
        s.freeDev = d;
    }
    s.dev.store(d, std::memory_order_release);
    s.gpu = true;
    return true;
}

void replaceGpuCaches(GpuDevice* d) {
    State& s = G();
    // The new device is drawn with from now on; what was kept on the lost one goes, each table under its own lock, so that
    // nothing of the lost device's is put back after (each puts in only what is of the device drawn with: gpuCurrent).
    // The composition, the native window and the pictures kept for views let go of theirs as they are next used (compositionOn).
    {
        std::lock_guard<std::mutex> lock(s.gpuMutex);
        if (d) s.dev.store(d, std::memory_order_release);
        for (GpuContext* c : s.freeContexts) delete c;
        s.freeContexts.clear();
        s.freeTargets.clear();
        s.freeReadables.clear();
        s.freeBytes = 0;
        s.freeDev = d;
    }
    {
        std::lock_guard<std::mutex> lock(s.keptMutex);
        s.kept.clear();
        s.tinted.clear();
        s.keptBytes = 0;
    }
    {
        std::lock_guard<std::mutex> lock(s.shadowMutex);
        s.shadows.clear();
        s.shadowBytes = 0;
    }
    {
        std::lock_guard<std::mutex> lock(s.gradientMutex);
        s.gradients.clear();
    }
    {
        std::lock_guard<std::mutex> lock(s.windowMutex);
        s.windowBitmap.reset();
        s.windowTexture = nullptr;
        s.windowDev = nullptr;
        s.backBitmap.reset();
        s.backTexture = nullptr;
        s.backDev = nullptr;
        s.windowCanvas = 0;
    }
}

/// With recoverMutex held, the device lost and its wait over: a new device
/// made and drawn with, what was kept of the lost one let go of; or, where
/// none can be made, the next try put off as a loss in a row is (deviceLost).
void recoverGpu() {
    State& s = G();
    GpuDevice* old = s.dev.load();
    const uint64_t from = ticksNow();
    std::string why;
    GpuDevice* d = makeGpuDevice(&why);
    if (!d) {
        // (Counted as a loss in a row: the waits grow, and the tries end.)
        std::lock_guard<std::mutex> lock(s.lossMutex);
        s.lostInRow++;
        const int tries = int(sizeof(recoveryWaits) / sizeof(recoveryWaits[0]));
        if (s.lostInRow > tries) {
            s.gaveUp = true;
            say("%s, the %s try in a row: from now on everything is drawn in memory, for the rest of the app's run", why.c_str(), ordinal(s.lostInRow - 1).c_str());
            return;
        }
        const uint64_t waitMs = uint64_t(recoveryWaits[s.lostInRow - 1]) * s.recoveryUnitMs;
        s.recoverAt = ticksNow() + msToTicks(waitMs);
        say("%s: everything is still drawn in memory; a new device is tried again in %.1f s", why.c_str(), double(waitMs) / 1000.0);
        return;
    }
    d->generation = (old ? old->generation : 0) + 1;
    double afterLoss = 0;
    {
        std::lock_guard<std::mutex> lock(s.lossMutex);
        s.recoveries++;
        afterLoss = s.lostAtTicks ? ticksToMs(from - s.lostAtTicks) / 1000.0 : 0.0;
    }
    replaceGpuCaches(d);
    // The lost one is kept (a thread may be in a call with it), Direct2D's own textures of it let go of.
    if (old) {
        if (old->d2dDevice) old->d2dDevice->ClearResources(0);
        s.retired.push_back(old);
    }
    s.gpuLost.store(false, std::memory_order_release);
    say("a new device of the graphics processor's is made, its %s (%s), %.2f s after the loss: canvases, bitmaps and text are drawn there again, the "
        "window's pictures shown from there, and videos decoded there",
        ordinal(int(d->generation)).c_str(), d->name.c_str(), afterLoss);
}

void maybeRecover() {
    State& s = G();
    if (!s.gpuLost.load(std::memory_order_relaxed) || s.gaveUp.load(std::memory_order_relaxed) || !s.gpu) return;
    if (ticksNow() < s.recoverAt.load(std::memory_order_relaxed)) return;
    std::unique_lock<std::mutex> lock(s.recoverMutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    if (!s.gpuLost.load() || s.gaveUp.load() || ticksNow() < s.recoverAt.load()) return;
    GFX_TRY {
#ifdef MG_WP81
        // A replacement can cost another screenful of textures. Reclaim
        // the old cache first and don't spend a retry while commit is low.
        if (!s.releasedLostCaches) {
            replaceGpuCaches(nullptr);
            GpuDevice* old = gpuDev();
            if (old && old->d2dDevice) old->d2dDevice->ClearResources(0);
            s.releasedLostCaches = true;
        }
        if (phonePressure(s) >= 3) {
            s.recoverAt = ticksNow() + msToTicks(2000);
            return;
        }
#endif
        recoverGpu();
#ifdef MG_WP81
        if (!s.gpuLost.load()) s.releasedLostCaches = false;
#endif
    } GFX_CATCH(...) {
        note("recover-exception", "making a new device of the graphics processor's ended in an exception: everything is drawn in memory (said once)");
        s.gaveUp = true;
    }
}

bool start() {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.startMutex);
    if (s.started.load()) return s.started.load() > 0;
    bool ok = false;
    GFX_TRY {
        HRESULT hr = createDirect2D(s.d2d.put());
        if (FAILED(hr)) {
            say("Direct2D is not to be had (d2d1.dll, 0x%08lX): a Java app's views cannot be drawn", static_cast<unsigned long>(hr));
        } else if (FAILED(hr = createDirectWrite(s.dwrite.put()))) {
            say("DirectWrite is not to be had (dwrite.dll, 0x%08lX): a Java app's views cannot be drawn", static_cast<unsigned long>(hr));
        } else {
            s.d2d1 = s.d2d.as<ID2D1Factory1>();
            s.dwrite2 = s.dwrite.as<IDWriteFactory2>();
            if (FAILED(s.dwrite->GetSystemFontCollection(s.systemFonts.put(), FALSE))) s.systemFonts.reset();
            wchar_t locale[LOCALE_NAME_MAX_LENGTH] = L"";
            s.locale = GetUserDefaultLocaleName(locale, LOCALE_NAME_MAX_LENGTH) > 0 && locale[0] ? locale : L"en-us";
            // The memory itself first; a bitmap of WIC's own, copied in and out, when Direct2D refuses that (or a test asks).
            s.copying = s.copyingAsked;
#ifdef MG_WP81
            // A phone can support DXGI targets even when the WIC software
            // rasterizer is unavailable. startGpu checks actual readback.
            const bool phoneGpu = startGpu();
#else
            const bool phoneGpu = false;
#endif
            bool draws = phoneGpu || drawsIntoMemory();
            if (!draws && !s.copying) {
                s.copying = true;
                draws = drawsIntoMemory();
                if (draws) say("Direct2D does not draw into memory that is not WIC's own here: every canvas is copied to a WIC bitmap and back, which is slow");
            }
            if (!draws) {
                say("Direct2D cannot draw into memory here (see the failures above): a Java app's views cannot be drawn");
            } else {
                s.resource = new Surface();
                s.resource->px = reinterpret_cast<uint8_t*>(&s.resourcePixel);
                s.resource->w = s.resource->h = 1;
                s.resource->stride = 4;
                s.defaultFace = faceByName("sans-serif", MEGLER_GFX_SANS, 400, false);
                if ((!phoneGpu && !s.resource->make()) || !s.defaultFace) {
                    say("Direct2D and DirectWrite are there, but no brush or no text format can be made: a Java app's views cannot be drawn");
                } else {
                    char name[96] = "";
                    WideCharToMultiByte(CP_UTF8, 0, s.defaultFace->family.c_str(), -1, name, sizeof(name), nullptr, nullptr);
                    const bool gpu = phoneGpu || startGpu();
                    const std::string where = gpu ? "on the graphics processor (" + gpuDev()->name + "), read back into the app's bitmaps at each flush"
                                              : s.copying ? "into WIC bitmaps that are copied from and to the app's memory"
                                                          : "straight into the app's bitmaps";
                    say("Direct2D %s, DirectWrite %s; canvases draw %s; the default face is %s%s", s.d2d1 ? "1.1 or later" : "1.0 (no ID2D1Factory1: hairlines are approximate)",
                        s.dwrite2 ? "2 or later" : "before 2 (no IDWriteFactory2: emoji are not coloured)", where.c_str(), name,
                        s.defaultFace->collection ? ", Android's own" : s.fontFolder.empty() ? "" : ", the system's");
                    ok = true;
                }
            }
        }
    } GFX_CATCH(...) {
        say("starting Direct2D and DirectWrite ended in an exception: a Java app's views cannot be drawn");
    }
    s.started.store(ok ? 1 : -1, std::memory_order_release);
    return ok;
}

// MARK: Windows' fonts for Android's font list

/// A writing (or a use) Android's own fonts in the root have nothing for, and Windows' fonts for it (GfxHost::hostFonts).
struct FontSlot {
    const char* langs;           // as a family's `lang` in Android's fonts.xml
    UINT32 samples[3];           // characters a font for it has, every one (0 ends them)
    const wchar_t* families[6];  // Windows' families for it: the first that is there and has them (NULL ends them)
};

/// In the order the families follow Android's own in the list, which is the order a character with no language to go by
/// is looked for in: the small alphabets, then signs and emoji, then Chinese, Japanese and Korean as Android has them
/// (Simplified, Traditional, Japanese, Korean: what a Han character is drawn with when nothing says its language). The
/// phone's names follow the PC's (Windows Phone 8.1 had DengXian, Microsoft MHei, Yu Gothic and Microsoft NeoGothic).
const FontSlot fontSlots[] = {
    {"und-Arab", {0x0627, 0x0644}, {L"Segoe UI"}},
    {"und-Hebr", {0x05D0}, {L"Segoe UI"}},
    {"und-Armn", {0x0531}, {L"Segoe UI"}},
    {"und-Geor", {0x10D0}, {L"Segoe UI"}},
    {"und-Thai", {0x0E01}, {L"Leelawadee UI"}},
    {"und-Laoo", {0x0E81}, {L"Leelawadee UI"}},
    {"und-Khmr", {0x1780}, {L"Leelawadee UI"}},
    {"und-Deva", {0x0905}, {L"Nirmala UI"}},
    {"und-Beng", {0x0985}, {L"Nirmala UI"}},
    {"und-Guru", {0x0A05}, {L"Nirmala UI"}},
    {"und-Gujr", {0x0A85}, {L"Nirmala UI"}},
    {"und-Orya", {0x0B05}, {L"Nirmala UI"}},
    {"und-Taml", {0x0B85}, {L"Nirmala UI"}},
    {"und-Telu", {0x0C05}, {L"Nirmala UI"}},
    {"und-Knda", {0x0C85}, {L"Nirmala UI"}},
    {"und-Mlym", {0x0D05}, {L"Nirmala UI"}},
    {"und-Sinh", {0x0D85}, {L"Nirmala UI"}},
    {"und-Ethi", {0x1200}, {L"Ebrima"}},
    {"und-Mymr", {0x1000}, {L"Myanmar Text"}},
    {"und-Tibt", {0x0F40}, {L"Microsoft Himalaya"}},
    {"und-Mong", {0x1820}, {L"Mongolian Baiti"}},
    {"und-Cher", {0x13A0}, {L"Gadugi"}},
    {"und-Cans", {0x1401}, {L"Gadugi"}},
    {"und-Zsym", {0x2600, 0x2713}, {L"Segoe UI Symbol"}},
    {"und-Zsye", {0x1F600}, {L"Segoe UI Emoji"}},
    {"zh-Hans", {0x8FD9, 0x4E2D}, {L"Microsoft YaHei UI", L"Microsoft YaHei", L"DengXian", L"SimSun"}},
    {"zh-Hant zh-Bopo", {0x9019, 0x3105}, {L"Microsoft JhengHei UI", L"Microsoft JhengHei", L"Microsoft MHei", L"MingLiU"}},
    {"ja", {0x3042, 0x30A2, 0x65E5}, {L"Yu Gothic UI", L"Yu Gothic", L"Meiryo UI", L"Meiryo", L"MS UI Gothic"}},
    {"ko", {0xD55C, 0x3131}, {L"Malgun Gothic", L"Microsoft NeoGothic"}},
};

/// A font of the system's collection: its file and the face's number in it.
struct SystemFont {
    std::wstring path;  // empty: the collection's loader is not the one of local files, so only its bytes are to be had
    std::wstring family;
    UINT32 index = 0;
    Ref<IDWriteFontFile> file;
};

std::string fontUtf8(const std::wstring& text) {
    const int n = text.empty() ? 0 : WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), &out[0], n, nullptr, nullptr);
    return out;
}

/// The regular face of a family of the collection.
Ref<IDWriteFont> regularFont(IDWriteFontCollection* fonts, UINT32 familyIndex) {
    Ref<IDWriteFontFamily> family;
    Ref<IDWriteFont> font;
    if (FAILED(fonts->GetFontFamily(familyIndex, family.put())) ||
        FAILED(family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, font.put())))
        font.reset();
    return font;
}

std::wstring familyNameOf(IDWriteFontCollection* fonts, UINT32 familyIndex) {
    Ref<IDWriteFontFamily> family;
    Ref<IDWriteLocalizedStrings> names;
    UINT32 at = 0;
    BOOL exists = FALSE;
    wchar_t name[128] = L"";
    if (FAILED(fonts->GetFontFamily(familyIndex, family.put())) || FAILED(family->GetFamilyNames(names.put()))) return L"a font";
    if (FAILED(names->FindLocaleName(L"en-us", &at, &exists)) || !exists) at = 0;
    return SUCCEEDED(names->GetString(at, name, 128)) && name[0] ? std::wstring(name) : std::wstring(L"a font");
}

bool fontHasAll(IDWriteFont* font, const UINT32* samples) {
    for (int i = 0; i < 3 && samples[i]; i++) {
        BOOL has = FALSE;
        if (FAILED(font->HasCharacter(samples[i], &has)) || !has) return false;
    }
    return true;
}

/// Where a font is: its one file (a font in several is none for Android's list) and which face of it.
bool fontFileOf(IDWriteFont* font, SystemFont* out) {
    Ref<IDWriteFontFace> face;
    Ref<IDWriteFontFileLoader> loader;
    IDWriteFontFile* file = nullptr;
    const void* key = nullptr;
    UINT32 count = 0, keySize = 0, length = 0;
    if (FAILED(font->CreateFontFace(face.put())) || FAILED(face->GetFiles(&count, nullptr)) || count != 1) return false;
    if (FAILED(face->GetFiles(&count, &file)) || !file) return false;
    out->file.attach(file);
    out->index = face->GetIndex();
    out->path.clear();
    if (FAILED(file->GetReferenceKey(&key, &keySize)) || FAILED(file->GetLoader(loader.put()))) return false;
    Ref<IDWriteLocalFontFileLoader> local = loader.as<IDWriteLocalFontFileLoader>();
    if (local && SUCCEEDED(local->GetFilePathLengthFromKey(key, keySize, &length)) && length) {
        std::wstring path(size_t(length) + 1, L'\0');
        if (SUCCEEDED(local->GetFilePathFromKey(key, keySize, &path[0], length + 1))) {
            path.resize(length);
            out->path = path;
        }
    }
    return true;
}

/// Whether the process can open the file to read, as the core will open it.
bool fontOpens(const std::wstring& path) {
    const HANDLE h = CreateFile2(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

uint64_t fontFileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) || (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return 0;
    return (uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

/// A font's bytes, as DirectWrite's own loader reads them, in a file of the folder: `name`, which gets what the bytes
/// begin as for an extension where it has none. A file of that name and the font's size is the copy already (another
/// app's process may be reading it: it is not written again). 1: written now; 0: it was there; -1: not to be had.
int copyFont(IDWriteFontFile* file, const std::wstring& folder, std::wstring name, std::wstring* to, uint64_t* size) {
    Ref<IDWriteFontFileLoader> loader;
    Ref<IDWriteFontFileStream> stream;
    const void* key = nullptr;
    const void* bytes = nullptr;
    void* context = nullptr;
    UINT32 keySize = 0;
    UINT64 total = 0;
    if (FAILED(file->GetReferenceKey(&key, &keySize)) || FAILED(file->GetLoader(loader.put())) ||
        FAILED(loader->CreateStreamFromKey(key, keySize, stream.put())) || FAILED(stream->GetFileSize(&total)) || total < 12)
        return -1;
    if (name.find(L'.') == std::wstring::npos) {
        if (FAILED(stream->ReadFileFragment(&bytes, 0, 4, &context)) || !bytes) return -1;
        name += !memcmp(bytes, "ttcf", 4) ? L".ttc" : !memcmp(bytes, "OTTO", 4) ? L".otf" : L".ttf";
        stream->ReleaseFileFragment(context);
    }
    *to = folder + L"\\" + name;
    *size = total;
    if (fontFileSize(*to) == total) return 0;
    CreateDirectoryW(folder.c_str(), nullptr);
    // Under a name of this process's, then given its own: two apps starting at once each write theirs.
    const std::wstring part = *to + L"." + std::to_wstring(GetCurrentProcessId()) + L".part";
    const HANDLE h = CreateFile2(part.c_str(), GENERIC_WRITE, 0, CREATE_ALWAYS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return -1;
    bool ok = true;
    for (UINT64 at = 0; ok && at < total;) {
        const UINT64 n = total - at < (1u << 20) ? total - at : (1u << 20);
        DWORD wrote = 0;
        bytes = nullptr;
        context = nullptr;
        if (FAILED(stream->ReadFileFragment(&bytes, at, n, &context))) {
            ok = false;
            break;
        }
        ok = bytes && WriteFile(h, bytes, DWORD(n), &wrote, nullptr) && wrote == DWORD(n);
        stream->ReleaseFileFragment(context);
        at += n;
    }
    CloseHandle(h);
    // (Not replaced because another process put its copy there meanwhile and reads it: that one is the copy.)
    if (ok && !MoveFileExW(part.c_str(), to->c_str(), MOVEFILE_REPLACE_EXISTING)) ok = fontFileSize(*to) == total;
    DeleteFileW(part.c_str());
    return ok ? 1 : -1;
}

} // namespace

// MARK: GfxHost

GfxHost& GfxHost::shared() {
    // Never destroyed: an app's threads may still be in a call when the process ends.
    static GfxHost* const host = new GfxHost();
    return *host;
}

void GfxHost::setLog(LineFn fn, void* user) {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.logMutex);
    s.line = fn;
    s.lineUser = user;
}

void GfxHost::setCopying(bool copying) {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.startMutex);
    s.copyingAsked = copying;
}

void GfxHost::setDrawing(Drawing drawing) {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.startMutex);
    if (s.started.load()) return;
    s.drawingAsked = drawing;
}

void GfxHost::loseDevice() {
    State& s = G();
    if (!s.gpu) return;
    deviceLost(gpuDev(), "", S_OK, S_OK, true);
}

void GfxHost::setRecoveryDelays(unsigned unitMs) {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.lossMutex);
    s.recoveryUnitMs = unitMs;
    s.lostInRow = 0;
}

unsigned GfxHost::deviceGeneration() {
    const GpuDevice* d = gpuDev();
    return d ? d->generation : 0;
}

void GfxHost::deviceFailed(const char* what, long hr, ID3D11Device* on) {
    GpuDevice* d = gpuDev();
    if (!d || !on || on != d->d3d.get() || gpuGone()) return;
    const HRESULT reason = d->d3d->GetDeviceRemovedReason();
    if (FAILED(reason) || lossResult(HRESULT(hr))) deviceLost(d, what, HRESULT(hr), reason);
}

#if !MG_MOBILE_GRAPHICS
void GfxHost::reportDeviceLoss(HRESULT reason) {
    gpuFailed("presenting the window", reason);
}

#endif
void GfxHost::setWindow(const Window& window) {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.windowMutex);
    s.window = window;
    s.windowBitmap.reset();
    s.windowTexture = nullptr;
    s.windowDev = nullptr;
    s.backBitmap.reset();
    s.backTexture = nullptr;
    s.backDev = nullptr;
}

void GfxHost::releaseWindowBack() { releaseBack(); }

void GfxHost::setTraceText(bool on) {
    G().traceText.store(on);
    if (on) say("the flag trace-text: the first drawing of each short run of text at each size is said, as drawText finds it");
}

void GfxHost::setTraceTextGpu(bool on) {
    G().traceTextGpu.store(on);
    if (on)
        say("the flag trace-text-gpu: each short run of text 60 px or larger drawn on the graphics processor is said, with its box's light pixels "
            "before and after, and again at uploads over it and the next presents");
}

void GfxHost::setTextOutlines(int which) {
    G().textOutlines.store(which);
    if (which == 1) say("the flag gfx-text-outline: every glyph on the graphics processor is filled as its outline, not drawn as a glyph run");
    if (which == 2) say("the flag gfx-text-glyph-runs: glyphs on the graphics processor are drawn as glyph runs, the big ones too");
}

void GfxHost::setAddressTrim(bool on) {
    G().addressTrim.store(on);
    if (!on) say("the flag no-gpu-trim: what the graphics processor keeps for use again is kept when the addresses run short too");
}

void GfxHost::setProfiling(bool on) {
    G().profiling.store(on);
    if (on) say("the flag gfx-profile: every call is timed and what it drew flushed after it, so the drawing is slower; the calls by their time every 5 s");
}

#ifdef MG_WP81
// On an overlay or resume the UI needs a retained picture again.
bool GfxHost::phoneRestore() {
    bool restored = false;
    guarded("restore phone picture", [&] {
        Composition& c = composition();
        std::lock_guard<std::mutex> lock(c.mutex);
        if (c.dev && c.dev == gpuDev() && c.haveViews)
            restored = showComposed(boxOf(0, 0, c.width, c.height), true);
    });
    return restored;
}

// A one-time handoff to CPU composition. Read only the retained Android
// plane, never the window (which would include the previous game frame).
bool GfxHost::phoneViews(void* pixels, int w, int h) {
    bool copied = false;
    guarded("phone GL overlay", [&] {
        Composition& c = composition();
        std::lock_guard<std::mutex> lock(c.mutex);
        if (!pixels || !c.haveViews || !c.views || !c.dev || !gpuCurrent(c.dev) ||
            c.width != w || c.height != h || !c.videos.empty() ||
            c.views->GetPixelFormat().format != DXGI_FORMAT_B8G8R8A8_UNORM) return;
        auto stage = gpuBitmap(c.dev, w, h, readableOptions);
        if (!stage || FAILED(stage->CopyFromBitmap(nullptr, c.views.get(), nullptr))) return;
        D2D1_MAPPED_RECT map = {};
        if (FAILED(stage->Map(D2D1_MAP_OPTIONS_READ, &map))) return;
        const size_t stride = size_t(w) * 4;
        if (map.bits && map.pitch >= stride) {
            for (int y = 0; y < h; ++y)
                memcpy(static_cast<uint8_t*>(pixels) + y * stride, map.bits + size_t(y) * map.pitch, stride);
            copied = true;
        }
        stage->Unmap();
    });
    return copied;
}

// Non-sharing ANGLE devices provide a completed readback in GL row
// order. Reuse the texture and the shared-handle compositor, including
// its view damage, rotation, clipping and layer order.
bool GfxHost::phoneLayer(int index, const void* pixels, int w, int h, bool bgra) {
    if (index < 0 || index >= 8 || !pixels || w <= 0 || h <= 0 || !device() || glFramesTopFirst()) return false;
    bool taken = false;
    guarded("phone GL layer", [&] {
        Composition& c = composition();
        std::lock_guard<std::mutex> lock(c.mutex);
        const auto* d = gpuDev();
        if (!d || !d->resource || UINT32(w) > d->maxSize || UINT32(h) > d->maxSize || !compositionOn(c, d)) return;
        auto& l = c.layers[index];
        const auto format = bgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
        const auto alpha = l.flags & MEGLER_GL_TRANSLUCENT ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE;
        HRESULT hr;
        if (l.frame && l.width == w && l.height == h && l.frame->GetPixelFormat().format == format &&
            l.frame->GetPixelFormat().alphaMode == alpha) {
            hr = l.frame->CopyFromMemory(nullptr, pixels, UINT32(w) * 4);
        } else {
            Composition::reset(l);
            hr = d->resource->CreateBitmap(D2D1::SizeU(UINT32(w), UINT32(h)), pixels, UINT32(w) * 4,
                 D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(format, alpha), 96, 96), l.frame.put());
        }
        if (FAILED(hr)) {
            gpuFailed("uploading an OpenGL layer", hr, d);
            return;
        }
        l.width = w;
        l.height = h;
        if (alpha == D2D1_ALPHA_MODE_PREMULTIPLIED) l.translucent = l.frame;
        c.layered = true;
        ++G().glFrames;
        taken = !c.haveViews || l.rect.empty() || showComposed(l.rect, false);
    });
    return taken;
}

ID3D11Device* GfxHost::phoneDevice(ID2D1Factory** factory) {
    if (!started() || !device() || !G().d2d.as<ID2D1Multithread>()) return nullptr;
    *factory = G().d2d.get();
    (*factory)->AddRef();
    return device();
}
#endif

ID3D11Device* GfxHost::device() {
    State& s = G();
    if (s.started.load(std::memory_order_acquire) <= 0 || !s.gpu || gpuGone()) return nullptr;
    const GpuDevice* d = gpuDev();
    return d ? d->d3d.get() : nullptr;
}

void GfxHost::lockDevice() {
    State& s = G();
    if (s.started.load(std::memory_order_acquire) <= 0 || !s.gpu) return;
    if (Ref<ID2D1Multithread> lock = s.d2d.as<ID2D1Multithread>()) lock->Enter();
}

void GfxHost::unlockDevice() {
    State& s = G();
    if (s.started.load(std::memory_order_acquire) <= 0 || !s.gpu) return;
    if (Ref<ID2D1Multithread> lock = s.d2d.as<ID2D1Multithread>()) lock->Leave();
}

bool GfxHost::videoSupport() {
    const GpuDevice* d = gpuDev();
    return device() && d && d->videoSupport;
}

void GfxHost::setVideoUnder(bool under) {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.startMutex);
    s.videoUnder = under;
}

void GfxHost::setCopyFrames(bool copy) {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.startMutex);
    s.copyFrames = copy;
#if !MG_MOBILE_GRAPHICS
}

void GfxHost::setXboxSharedFrames(bool xbox) {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.startMutex);
    s.xboxSharedFrames = xbox;
#endif
}

int GfxHost::showVideoFrame(int id, ID3D11Texture2D* picture, int width, int height) {
    State& s = G();
    if (id <= 0 || !picture || width <= 0 || height <= 0 || !device()) return 0;
    KeptTextures& k = keptTextures();
    int shown = 0;
    guarded("show_video_frame", [&] {
        {
            std::lock_guard<std::mutex> lock(k.mutex);
            if (!keptOn(k, gpuDev())) return;
            const GpuDevice* const d = k.dev;
            // (A decoder's picture made on a device lost since -- the decoder not yet moved to the new one -- is not for this
            // device's context, which Direct3D does not always refuse: read back instead, as the caller does with 0.)
            if (!textureOf(picture, d)) {
                note("video-device", "a decoder's picture on a device lost since is not shown from there: it is read back until the decoder moves to the "
                                     "new device (said once)");
                return;
            }
            KeptTextures::Texture& t = k.byId[id];
            D3D11_TEXTURE2D_DESC have = {};
            if (t.copy) t.copy->GetDesc(&have);
            if (!t.topFirst || !t.copy || !t.frame || int(have.Width) != width || int(have.Height) != height) {
                t = KeptTextures::Texture{};
                D3D11_TEXTURE2D_DESC desc = {};
                desc.Width = UINT(width);
                desc.Height = UINT(height);
                desc.MipLevels = 1;
                desc.ArraySize = 1;
                desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                desc.SampleDesc.Count = 1;
                desc.Usage = D3D11_USAGE_DEFAULT;
                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                HRESULT hr = d->d3d->CreateTexture2D(&desc, nullptr, t.copy.put());
                Ref<IDXGISurface> surface;
                if (SUCCEEDED(hr)) hr = t.copy->QueryInterface(__uuidof(IDXGISurface), reinterpret_cast<void**>(surface.put()));
                if (SUCCEEDED(hr))
                    hr = d->resource->CreateBitmapFromDxgiSurface(
                        surface.get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f),
                        t.frame.put());
                if (FAILED(hr)) {
                    note("video-frame", "a video's picture of %dx%d on the graphics processor cannot be drawn here (0x%08lX): it is read back instead", width, height,
                         static_cast<unsigned long>(hr));
                    k.byId.erase(id);
                    return;
                }
                t.topFirst = true;
            }
            Ref<ID3D11DeviceContext> context;
            d->d3d->GetImmediateContext(context.put());
            const D3D11_BOX box = {0, 0, 0, UINT(width), UINT(height), 1};
            lockDevice();
            context->CopySubresourceRegion(t.copy.get(), 0, 0, 0, 0, picture, 0, &box);
            unlockDevice();
            t.have = true;
            shown = 1;
        }
        // A video under the views already (drawTexture placed it, and present showed the views with its hole): composed with
        // them as present last showed them, at the place they have its hole -- not at one a drawing of them under way took,
        // shown at that drawing's present -- and shown, nothing of the views drawn or shown again.
        Composition& c = composition();
        std::lock_guard<std::mutex> lock(c.mutex);
        for (const Composition::Video& v : c.videos) {
            if (v.id != id) continue;
            if (c.haveViews && showComposed(v.clip, false)) {
                shown = 2;
                ++s.videoCount[State::videoComposed];
                for (const Composition::Video& p : c.placing)
                    if (p.id == id && (p.rect.l != v.rect.l || p.rect.t != v.rect.t || p.rect.r != v.rect.r || p.rect.b != v.rect.b))
                        ++s.videoCount[State::videoAhead];
            }
            break;
        }
        if (shown == 1) ++s.videoCount[State::videoLeft];
    });
    if (shown == 2) noteDrawing();
    return shown;
}

void GfxHost::setFontFolder(const wchar_t* folder) {
    State& s = G();
    std::lock_guard<std::mutex> lock(s.startMutex);
    if (s.started.load()) return;
    s.fontFolder = folder ? folder : L"";
    while (!s.fontFolder.empty() && (s.fontFolder.back() == L'\\' || s.fontFolder.back() == L'/')) s.fontFolder.pop_back();
}

std::vector<GfxHost::HostFont> GfxHost::hostFonts(const std::wstring& copies, bool copyAll, std::string* said) {
    const ULONGLONG began = GetTickCount64();
    const size_t slots = sizeof(fontSlots) / sizeof(fontSlots[0]);
    std::vector<HostFont> out;
    std::vector<SystemFont> from;  // out's fonts, as DirectWrite has them
    std::vector<SystemFont> found(slots);
    std::vector<char> have(slots, 0);
    std::string text, none, lost;
    char number[96];
    size_t missing = 0;
    int copied = 0, written = 0;
    uint64_t writtenBytes = 0;
    Ref<IDWriteFactory> factory;
    Ref<IDWriteFontCollection> fonts;
    HRESULT hr = createDirectWrite(factory.put());
    if (SUCCEEDED(hr)) hr = factory->GetSystemFontCollection(fonts.put(), FALSE);
    if (FAILED(hr) || !fonts) {
        snprintf(number, sizeof(number), "(0x%08lX)", static_cast<unsigned long>(hr));
        if (said) *said = std::string("Windows' fonts for Android's font list: none, DirectWrite's collection of them is not to be had ") + number;
        return out;
    }
    // By Windows' names for them.
    for (size_t i = 0; i < slots; i++) {
        for (int k = 0; !have[i] && k < 6 && fontSlots[i].families[k]; k++) {
            UINT32 index = 0;
            BOOL exists = FALSE;
            if (FAILED(fonts->FindFamilyName(fontSlots[i].families[k], &index, &exists)) || !exists) continue;
            Ref<IDWriteFont> font = regularFont(fonts.get(), index);
            if (!font || !fontHasAll(font.get(), fontSlots[i].samples) || !fontFileOf(font.get(), &found[i])) continue;
            found[i].family = fontSlots[i].families[k];
            have[i] = 1;
        }
        if (!have[i]) missing++;
    }
    // And where no family of those names is there: by what a family has, each family looked at once.
    if (missing) {
        const UINT32 count = fonts->GetFontFamilyCount();
        for (UINT32 index = 0; index < count && missing; index++) {
            Ref<IDWriteFont> font = regularFont(fonts.get(), index);
            SystemFont where;
            int located = -1;
            if (!font || font->IsSymbolFont()) continue;
            for (size_t i = 0; i < slots && located; i++) {
                if (have[i] || !fontHasAll(font.get(), fontSlots[i].samples)) continue;
                if (located < 0) {
                    located = fontFileOf(font.get(), &where) ? 1 : 0;
                    if (located) where.family = familyNameOf(fonts.get(), index);
                }
                if (!located) break;
                found[i] = where;
                have[i] = 1;
                missing--;
            }
        }
    }
    // One font for several of them is one family of the list, for all of them (as long as its `lang` stays one the core takes).
    for (size_t i = 0; i < slots; i++) {
        if (!have[i]) {
            none += (none.empty() ? "" : ", ") + std::string(fontSlots[i].langs);
            continue;
        }
        size_t at = 0;
        for (; at < out.size(); at++)
            if (from[at].index == found[i].index && from[at].family == found[i].family && !_wcsicmp(from[at].path.c_str(), found[i].path.c_str()) &&
                out[at].langs.size() + 1 + strlen(fontSlots[i].langs) <= 120)
                break;
        if (at < out.size()) {
            out[at].langs += std::string(" ") + fontSlots[i].langs;
            continue;
        }
        HostFont font;
        font.path = found[i].path;
        font.index = int(found[i].index);
        font.langs = fontSlots[i].langs;
        font.family = found[i].family;
        out.push_back(font);
        from.push_back(found[i]);
    }
    // A file the process cannot open is copied, where there is a folder for copies.
    for (size_t i = 0; i < out.size();) {
        const bool opens = !out[i].path.empty() && fontOpens(out[i].path);
        bool usable = opens;
        if ((!opens || copyAll) && !copies.empty()) {
            std::wstring name, to;
            uint64_t size = 0;
            const size_t slash = out[i].path.find_last_of(L"\\/");
            if (!out[i].path.empty()) name = slash == std::wstring::npos ? out[i].path : out[i].path.substr(slash + 1);
            if (name.empty())
                for (wchar_t c : out[i].family) name += (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') ? c : L'-';
            const int done = copyFont(from[i].file.get(), copies, name, &to, &size);
            if (done >= 0 && fontOpens(to)) {
                out[i].path = to;
                out[i].copied = true;
                usable = true;
                copied++;
                if (done) written++, writtenBytes += size;
            }
        }
        if (usable) {
            i++;
            continue;
        }
        lost += (lost.empty() ? "" : ", ") + fontUtf8(out[i].family) + " for " + out[i].langs;
        out.erase(out.begin() + ptrdiff_t(i));
        from.erase(from.begin() + ptrdiff_t(i));
    }
    for (const HostFont& font : out) {
        const size_t slash = font.path.find_last_of(L"\\/");
        text += text.empty() ? "" : "; ";
        text += fontUtf8(font.family) + " (" + fontUtf8(slash == std::wstring::npos ? font.path : font.path.substr(slash + 1));
        if (font.index) snprintf(number, sizeof(number), ", face %d", font.index), text += number;
        text += font.copied ? ", a copy) for " : ") for ";
        text += font.langs;
    }
    snprintf(number, sizeof(number), "%u, found in %u ms", unsigned(out.size()), unsigned(GetTickCount64() - began));
    text = std::string("Windows' fonts for Android's font list: ") + number + (text.empty() ? "" : ": ") + text;
    if (!none.empty()) text += "; no font here for " + none;
    if (copied) {
        snprintf(number, sizeof(number), "; %d are copies made through DirectWrite (%d written now, %.1f MB)", copied, written, double(writtenBytes) / 1048576.0);
        text += number;
        if (!copyAll) text += ", Windows not letting the app open the files themselves";
    }
    if (!lost.empty()) text += "; left out, their files neither opened nor copied: " + lost;
    if (said) *said = text;
    return out;
}

GfxHost::Counts GfxHost::counts() {
    State& s = G();
    Counts c;
    c.canvases = s.canvases;
    c.sessions = s.sessions;
    c.direct = s.direct;
    c.composed = s.composed;
    c.layers = s.layers;
    c.runsShaped = s.runsShaped;
    c.runsReused = s.runsReused;
    c.notes = s.notes;
    c.partTargets = s.partTargets;
    c.started = s.started.load() > 0;
    c.copying = s.copying;
    c.gpu = s.gpu;
    c.gpuLost = s.gpuLost.load();
    c.uploads = s.uploads;
    c.readBacks = s.readBacks;
    c.windowReadBacks = s.windowReadBacks;
    c.shown = s.shown;
    c.byEffects = s.byEffects;
    c.throughMemory = s.throughMemory;
    c.keptMade = s.keptMade;
    c.keptReused = s.keptReused;
    c.glTurnWaited = s.glTurnWaited;
    c.bitmapsLive = s.targetsLive.load();
    c.bitmapBytesLive = s.targetBytesLive.load();
    if (const GpuDevice* d = c.started && s.gpu ? gpuDev() : nullptr) snprintf(c.device, sizeof(c.device), "%s", d->name.c_str());
    c.generation = GfxHost::shared().deviceGeneration();
    c.gaveUp = s.gaveUp.load();
    return c;
}

megler_gfx_host GfxHost::callbacks() {
    megler_gfx_host host = {};
    host.user = this;
    host.canvas_new = &canvasNew;
    host.canvas_free = &canvasFree;
    host.flush = &flush;
    host.touched = &touched;
    host.save = &save;
    host.save_layer = &saveLayer;
    host.save_layer_blur = &saveLayerBlur;
    host.restore = &restore;
    host.set_matrix = &setMatrix;
    host.clip_rect = &clipRect;
    host.clip_path = &clipPath;
    host.draw_color = &drawColor;
    host.draw_rect = &drawRect;
    host.draw_round_rect = &drawRoundRect;
    host.draw_oval = &drawOval;
    host.draw_path = &drawPath;
    host.draw_bitmap = &drawBitmap;
    host.draw_text = &drawText;
    host.text_measure = &textMeasure;
    host.text_metrics = &textMetrics;
    host.text_bounds = &textBounds;
    host.text_break = &textBreak;
    host.text_widths = &textWidths;
    host.text_path = &textPath;
    host.typeface_create = &typefaceCreate;
    host.typeface_derive = &typefaceDerive;
    host.typeface_from_data = &typefaceFromData;
    host.shader_linear = &shaderLinear;
    host.shader_radial = &shaderRadial;
    host.shader_sweep = &shaderSweep;
    host.shader_bitmap = &shaderBitmap;
    host.shader_matrix = &shaderMatrix;
    host.shader_free = &shaderFree;
    host.image_size = &imageSize;
    host.image_decode = &imageDecode;
#ifdef MG_WP81
    host.image_region = &imageRegion;
#endif
    host.image_encode = &imageEncode;
    host.bitmap_gone = &bitmapGone;
    host.present = &present;
    host.gl_frame = &glFrame;
    host.gl_place = &glPlace;
    host.gl_content = &glContent;
    host.window_frame = &windowFrame;
    host.texture_frame = &textureFrame;
    host.draw_texture = &drawTexture;
    host.draw_canvas = &drawCanvas;
    host.canvas_discard = &canvasDiscard;
    return host;
}

} // namespace megler::app
