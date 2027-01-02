#pragma once
#include <cstring>
#include <vector>
#include "megler.h"

namespace phone {
// Preserve the 360 dp viewport as the number of physical pixels changes.
inline int androidDensity(int width) { return (width * 160 + 180) / 360; }

// A phone can have contiguous address space left but very little of its
// process allowance. Leave room for a decoder and avoid cycling the caches
// every time the working set fluctuates across the high watermark.
// 0 normal, 1 trimmed, 2 low, 3 critical, 4 allocation failure.
inline unsigned trimGraphics(unsigned trimmed, uint64_t used, uint64_t limit) {
    if (!limit || !used) return 0;
    // Commit climbs in bursts when a feed starts several image decoders.
    // Use separate exit thresholds to avoid rebuilding caches on every scroll.
    const bool smallBudget = limit <= (512ull << 20);
    if (used + ((trimmed >= 3 ? 48ull : 32ull) << 20) >= limit ||
        (smallBudget && used * 100 >= limit * (trimmed >= 3 ? 82 : 88))) return 3;
    if (smallBudget && used * 100 >= limit * (trimmed >= 2 ? 76 : 81)) return 2;
    const uint64_t reserve = (trimmed ? 96ull : 64ull) << 20;
    return used + reserve >= limit || (smallBudget && used * 100 >= limit * (trimmed ? 67 : 72));
}

// Zero cached bitmaps can turn a single Discord redraw into dozens of
// uploads. Keep the hot icons and glyph pages until an allocation fails.
// Level 4 lasts only for the allocation failure cooldown.
struct GraphicsBudget {
    uint64_t bitmaps, textures;
};
inline GraphicsBudget graphicsBudget(unsigned pressure) {
    constexpr uint64_t mb = 1ull << 20;
    if (pressure >= 4) return {0, mb / 4};
    if (pressure == 3) return {2 * mb, mb};
    if (pressure == 2) return {4 * mb, 2 * mb};
    if (pressure == 1) return {6 * mb, 4 * mb};
    return {16 * mb, 16 * mb};
}

// Serials identify complete Android pictures, independent of Present
// attempts. Count replacements only when a newer picture actually flips.
struct FrameCounts {
    unsigned last = 0, submitted = 0, repeated = 0, replaced = 0, busy = 0;
    void accepted(unsigned serial) {
        ++submitted;
        const unsigned delta = serial - last;
        if (delta) replaced += delta - 1;
        else ++repeated;
        last = serial;
    }
};

// Keep retries below a refresh period while leaving the device lock free.
inline unsigned presentDelay(unsigned retries) {
    return retries < 3 ? 1 : retries < 8 ? 2 : 4;
}

// The shell stays upright. Android's rotation 1 puts the guest's top
// along the phone's right edge. Only explicit requests turn the surface.
inline int requestedTurn(int request, int current) {
    switch (request) {
    case MEGLER_ORIENTATION_LOCKED:
    case MEGLER_ORIENTATION_BEHIND: return current;
    case MEGLER_ORIENTATION_LANDSCAPE:
    case MEGLER_ORIENTATION_SENSOR_LANDSCAPE:
    case MEGLER_ORIENTATION_USER_LANDSCAPE: return 1;
    case MEGLER_ORIENTATION_REVERSE_PORTRAIT: return 2;
    case MEGLER_ORIENTATION_REVERSE_LANDSCAPE: return 3;
    default: return 0;
    }
}

inline void guestPoint(int turn, float& x, float& y) {
    float oldX = x;
    if (turn == 1) { x = y; y = 1 - oldX; }
    if (turn == 2) { x = 1 - x; y = 1 - y; }
    if (turn == 3) { x = 1 - y; y = oldX; }
}

// Map pixel edges to the retained portrait texture. ANGLE supplies rows
// bottom first, whereas Canvas and the phone screen are top first.
struct PictureMatrix {
    float xx, xy, yx, yy, x, y;
};

inline PictureMatrix pictureMatrix(int turn, float w, float h, bool bottomFirst) {
    PictureMatrix m{1, 0, 0, 1, 0, 0};
    if (turn == 1) m = {0, 1, -1, 0, h, 0};
    if (turn == 2) m = {-1, 0, 0, -1, w, h};
    if (turn == 3) m = {0, -1, 1, 0, 0, w};
    if (bottomFirst) {
        m.x += h * m.yx;
        m.y += h * m.yy;
        m.yx = -m.yx;
        m.yy = -m.yy;
    }
    return m;
}

// A CPU buffer returned by the UI is missing the changes since the last
// swap. Also handle several partial pictures arriving between two swaps.
struct Damage {
    int x=0, y=0, w=0, h=0;
    void include(Damage b) {
        if (!b.w) return;
        if (!w) { *this=b; return; }
        int right=x+w > b.x+b.w ? x+w : b.x+b.w;
        int bottom=y+h > b.y+b.h ? y+h : b.y+b.h;
        if (b.x<x) x=b.x;
        if (b.y<y) y=b.y;
        w=right-x;
        h=bottom-y;
    }
};

inline void copyArea(unsigned char* dst, const unsigned char* src, int w, int h, int stride, int turn, Damage a) {
    if (!turn) {
        if (a.w == w && stride == w*4)
            std::memcpy(dst+size_t(a.y)*stride,src+size_t(a.y)*stride,size_t(stride)*a.h);
        else for (int y=a.y;y<a.y+a.h;++y)
            std::memcpy(dst+(y*w+a.x)*4,src+size_t(y)*stride+a.x*4,a.w*4);
        return;
    }
    // Cache-sized tiles even when a small landscape control is the only change.
    for (int ty = a.y; ty < a.y+a.h; ty += 16)
        for (int tx = a.x; tx < a.x+a.w; tx += 16)
            for (int y = ty; y < a.y+a.h && y < ty + 16; ++y) {
                const auto* row = src + size_t(y) * stride;
                int at = turn == 1 ? tx*h + h-1-y : turn == 3 ? (w-1-tx)*h+y : (h-y)*w-1-tx;
                int step = turn == 1 ? h : turn == 3 ? -h : -1;
                for (int x = tx; x < a.x+a.w && x < tx + 16; ++x, at += step)
                    std::memcpy(dst + at*4, row + x*4, 4);
            }
}

inline void copyFrame(unsigned char* dst, const unsigned char* src, int w, int h, int stride, int turn) {
    copyArea(dst,src,w,h,stride,turn,{0,0,w,h});
}

// CPU display fallback. Reuse the horizontal mapping and expand each
// source row just once, including at fractional phone scale factors.
struct FrameScaler {
    std::vector<unsigned char> pixels;
    std::vector<int> columns;
    int sourceWidth = 0;
    int nativeFrames = 0;

    void release() {
        std::vector<unsigned char>().swap(pixels);
        std::vector<int>().swap(columns);
        nativeFrames = 0;
    }

    const unsigned char* scale(const unsigned char* src, int w, int h, int width, int height) {
        if (w == width && h == height) {
            if (!pixels.empty() && ++nativeFrames == 60) release();
            return src;
        }
        nativeFrames = 0;
        const size_t pitch = size_t(width) * 4;
        pixels.resize(pitch * height);
        if (sourceWidth != w || columns.size() != size_t(width)) {
            sourceWidth = w;
            columns.resize(width);
            for (int x = 0; x < width; ++x) columns[x] = (x * w / width) * 4;
        }
        int previous = -1;
        for (int y = 0; y < height; ++y) {
            int sy = y * h / height;
            auto dst = pixels.data() + y * pitch;
            auto row = src + size_t(sy) * w * 4;
            if (w == width) std::memcpy(dst, row, pitch);
            else if (sy == previous) std::memcpy(dst, dst - pitch, pitch);
            else for (int x = 0; x < width; ++x) std::memcpy(dst + x * 4, row + columns[x], 4);
            previous = sy;
        }
        return pixels.data();
    }
};

struct FrameChanges {
    int width=0, height=0, rotation=0;
    Damage stale, queued;
    void swapped() { stale=queued; queued={}; }

    // src is always the complete current picture. A dimension change
    // invalidates both buffers, as does a switch from GPU or rotated output.
    size_t copy(unsigned char* dst, const unsigned char* src, int w, int h, int stride, Damage part, int turn=0) {
        if (width!=w || height!=h || rotation!=turn || part.x<0 || part.y<0 || part.w<=0 || part.h<=0 ||
            part.w>w-part.x || part.h>h-part.y) {
            rotation=turn;
            width=w;
            height=h;
            part={0,0,w,h};
            queued=stale={};
        }
        queued.include(part);
        Damage both = part;
        both.include(stale);
        // A status update and a bottom control can be a screen apart.
        // Repair the two regions separately if merging would copy more.
        if (stale.w && both.w*both.h > part.w*part.h + stale.w*stale.h) {
            copyArea(dst,src,w,h,stride,turn,stale);
            size_t repaired = size_t(stale.w)*stale.h*4;
            stale={};
            copyArea(dst,src,w,h,stride,turn,part);
            return repaired + size_t(part.w)*part.h*4;
        }
        part=both;
        stale={};
        copyArea(dst,src,w,h,stride,turn,part);
        return size_t(part.w)*part.h*4;
    }
};
}
